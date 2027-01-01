#include "backend/ml/torch/tests/catch_support.h"
#include "inference_lanes.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <cuda_runtime_api.h>
#include <ATen/cuda/CUDAGraph.h>
#include <ATen/ops/argsort.h>
#include <c10/cuda/CUDAGuard.h>
#include "postprocess.h"
#include "backend/ml/runtime/analysis_storage.h"
#include <array>
#include <semaphore>
#include <set>

namespace {
namespace rf = mmltk::backend::models::rfdetr;

struct DelayedForward final {
  std::binary_semaphore release{0}, finished{0};
  bool enqueued = false;

  static void CUDART_CB Run(void* value) {
    auto& gate = *static_cast<DelayedForward*>(value);
    gate.release.acquire();
    gate.finished.release();
  }

  void Open() {
    if (!enqueued)
      return;
    release.release();
    finished.acquire();
    enqueued = false;
  }

  ~DelayedForward() { Open(); }
};

TEST_CASE("Two captured RF-DETR selectors retain independent replay scratch across lane teardown",
          "[rfdetr][inference][gpu][custody]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const c10::cuda::CUDAGuard device(0);
  const std::array streams{c10::cuda::getStreamFromPool(false, 0),
                           c10::cuda::getStreamFromPool(false, 0)};
  const auto options = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kFloat32);
  std::array<at::cuda::CUDAGraph, 2> graphs;
  std::array<torch::Tensor, 2> inputs, selected;
  {
    rf::PostprocessLane lane(
        std::make_shared<const rf::ResolvedClassLayout>(rf::unresolved_class_layout(17)),
        rf::PostprocessSelectionMethod::Bounded);
    for (unsigned i = 0; i < streams.size(); ++i) {
      c10::cuda::CUDAStreamGuard stream(streams[i]);
      inputs[i] = torch::arange(8201, options).reshape({1, 8201}).div_(8201);
      auto warm = lane.Rank(inputs[i], 11, nullptr);
      streams[i].synchronize();
      mmltk::backend::ml::runtime::AnalysisRankingWork work;
      graphs[i].capture_begin();
      selected[i] = lane.Rank(inputs[i], 11, &work);
      graphs[i].capture_end();
      CHECK(work.operation ==
            mmltk::frameworks::reflection::enum_name(rf::PostprocessSelectionMethod::Bounded));
      CHECK(work.key_storage_bytes == inputs[i].numel() * sizeof(std::int64_t));
      CHECK(work.eager_key_bytes == work.key_storage_bytes);
      CHECK(work.captured_key_bytes == work.key_storage_bytes);
      CHECK(torch::equal(warm, at::argsort(inputs[i], true, 1, true).narrow(1, 0, 11)));
    }
  }
  REQUIRE(selected[0].data_ptr() != selected[1].data_ptr());
  for (unsigned round = 0; round < 3; ++round) {
    for (unsigned i = 0; i < streams.size(); ++i) {
      c10::cuda::CUDAStreamGuard stream(streams[i]);
      inputs[i].fill_(0.5);
      inputs[i][0][8190 + i - round] = 1;
      graphs[i].replay();
    }
    for (unsigned i = 0; i < streams.size(); ++i) {
      c10::cuda::CUDAStreamGuard stream(streams[i]);
      CHECK(torch::equal(selected[i], at::argsort(inputs[i], true, 1, true).narrow(1, 0, 11)));
    }
  }
}

TEST_CASE("Inference lanes retain stable distinct streams and bounded ordered slots",
          "[rfdetr][inference][gpu]") {
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  for (const std::size_t capacity : {1U, 4U}) {
    rf::InferenceLanes lanes(0, capacity);
    std::set<std::uintptr_t> streams;
    for (std::size_t index = 0; index < capacity; ++index)
      streams.insert(lanes.stream(index).native_handle);
    REQUIRE(streams.size() == capacity);
    for (int round = 0; round < 3; ++round) {
      for (std::size_t index = 0; index < capacity; ++index) {
        CHECK(lanes.Admit() == index);
        lanes.Submitted(index);
      }
      CHECK(lanes.pending() == capacity);
      CHECK_THROWS_AS(lanes.Admit(), std::logic_error);
      for (std::size_t index = 0; index < capacity; ++index) {
        CHECK(lanes.WaitOldest() == index);
        lanes.ReleaseOldest();
        CHECK(lanes.capacity() == capacity);
      }
    }
    CHECK(lanes.Drain() == 0);
    CHECK(lanes.Close() == 0);
    CHECK(lanes.Close() == 0);
  }
  CHECK_THROWS_AS(rf::InferenceLanes(0, 0), std::invalid_argument);
  CHECK_THROWS_AS(rf::InferenceLanes(-1, 2), std::invalid_argument);
}

TEST_CASE("Inference source copies retire before delayed forward and next frame mutation",
          "[rfdetr][inference][gpu][custody]") {
  const mmltk::testsupport::ScopedTestStream producer(0);
  const auto device = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kInt32);
  auto source = torch::empty({1}, device);
  auto copies = torch::empty({2}, device);
  MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
  rf::InferenceLanes lanes(0, 2);
  DelayedForward delayed;  // Opens before stream retirement, even on assertion failure.
  const mmltk::backend::ml::runtime::BorrowedCommandStream decode{
    reinterpret_cast<std::uintptr_t>(producer.get()), true};
  for (std::size_t index = 0; index < 2; ++index) {
    REQUIRE(lanes.Admit() == index);
    MMLTK_REQUIRE_CUDA(cudaMemsetAsync(source.data_ptr(), static_cast<int>(index + 1), sizeof(int),
                                       producer.get()));
    lanes.WaitSource(index, decode);
    const auto stream = reinterpret_cast<cudaStream_t>(lanes.stream(index).native_handle);
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(copies.data_ptr<int>() + index, source.data_ptr(),
                                       sizeof(int), cudaMemcpyDeviceToDevice, stream));
    lanes.ReleaseSource(index, decode);
    if (index == 0) {
      MMLTK_REQUIRE_CUDA(cudaLaunchHostFunc(stream, &DelayedForward::Run, &delayed));
      delayed.enqueued = true;
    }
    lanes.Submitted(index);
  }
  // The second physical stream completes while the oldest forward is blocked.
  MMLTK_REQUIRE_CUDA(
      cudaStreamSynchronize(reinterpret_cast<cudaStream_t>(lanes.stream(1).native_handle)));
  CHECK(cudaStreamQuery(reinterpret_cast<cudaStream_t>(lanes.stream(0).native_handle)) ==
        cudaErrorNotReady);
  delayed.Open();
  const auto values = copies.to(torch::kCPU);
  CHECK(values[0].item<int>() == 0x01010101);
  CHECK(values[1].item<int>() == 0x02020202);
  for (std::size_t index = 0; index < 2; ++index) {
    CHECK(lanes.WaitOldest() == index);
    lanes.ReleaseOldest();
  }
  // Partial admission has physical work but no forward-completion record.
  const auto partial = lanes.Admit();
  MMLTK_REQUIRE_CUDA(
      cudaMemsetAsync(source.data_ptr(), 0, sizeof(int),
                      reinterpret_cast<cudaStream_t>(lanes.stream(partial).native_handle)));
  CHECK(lanes.Drain() == 0);
  CHECK(lanes.pending() == 0);
}
}  // namespace
