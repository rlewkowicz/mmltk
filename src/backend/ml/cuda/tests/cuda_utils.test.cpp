#include "backend/ml/torch/tests/catch_support.h"
#include <catch2/matchers/catch_matchers.hpp>
#include <cuda.h>
#include <c10/core/InferenceMode.h>
#include <stdexcept>
#include <cuda_runtime_api.h>
#include <cmath>
#include <functional>
#include <cstdint>
#include <type_traits>
#include <utility>
#include <vector>
#include "test_support/gpu/cuda_test_gate.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/async/async_test_utils.hpp"
#include "backend/ml/cuda/numa_host_tensor.h"
#include "backend/ml/cuda/shared_cuda_event.h"
#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "common/system/execution_policy.h"
import mmltk.backend.ml.cuda.torch_scope;

TEST_CASE("Torch execution binds a context before pinned host work on an unbound thread",
          "[cuda][numa][torch-scope]") {
  namespace torch_cuda = mmltk::backend::ml::cuda;
  MMLTK_SKIP_IF_NO_CUDA();
  CUDA_ASSERT_OK(cudaSetDevice(0));
  CUcontext original{};
  REQUIRE(cuCtxGetCurrent(&original) == CUDA_SUCCESS);
  REQUIRE(original != nullptr);
  const mmltk::testsupport::ScopedTestCleanup restore_context{
    [&] { static_cast<void>(cuCtxSetCurrent(original)); }};
  const mmltk::common::system::ScopedExecutionPolicy policy(
      mmltk::frameworks::gpu::test_support::selected_test_execution_policy(0));
  for (const bool inference : {false, true}) {
    REQUIRE(cuCtxSetCurrent(nullptr) == CUDA_SUCCESS);
    CUresult registered = CUDA_ERROR_NOT_INITIALIZED;
    const auto work = [&] {
      torch_cuda::NumaHostTensor storage(0);
      auto view = storage.view({4}, at::kFloat);
      unsigned int flags = 0;
      registered = cuMemHostGetFlags(&flags, view.data_ptr());
    };
    if (inference) {
      REQUIRE_NOTHROW(
          torch_cuda::run_with_torch_cuda_scope({.device = 0, .inference_mode = true}, work));
    } else {
      REQUIRE_NOTHROW(torch_cuda::run_on_torch_cuda_stream(0, 0U, work));
    }
    CHECK(registered == CUDA_SUCCESS);
  }
  const auto before = torch_cuda::current_torch_cuda_stream(0);
  const auto previous_mode = c10::InferenceMode::is_enabled();
  const mmltk::testsupport::ScopedTestStream stream(0);
  const auto external = reinterpret_cast<std::uintptr_t>(stream.get());
  for (const auto handle : {std::uintptr_t{}, external}) {
    std::uintptr_t observed_stream{};
    bool observed_inference{};
    const auto fail = [&] {
      observed_stream = torch_cuda::current_torch_cuda_stream(0);
      observed_inference = c10::InferenceMode::is_enabled();
      throw std::runtime_error("callback failure");
    };
    CHECK_THROWS_WITH(torch_cuda::run_with_torch_cuda_scope(
                          {.device = 0, .stream = handle, .inference_mode = !previous_mode}, fail),
                      "callback failure");
    CHECK(observed_stream == handle);
    CHECK(observed_inference != previous_mode);
    CHECK(c10::InferenceMode::is_enabled() == previous_mode);
    CHECK(torch_cuda::current_torch_cuda_stream(0) == before);
    CHECK_THROWS_WITH(torch_cuda::run_on_torch_cuda_stream(0, handle, fail), "callback failure");
    CHECK(observed_stream == handle);
    CHECK(observed_inference == previous_mode);
    CHECK(torch_cuda::current_torch_cuda_stream(0) == before);
  }
}

TEST_CASE("NUMA tensors retain zero-copy storage and compact active shapes",
          "[cuda][numa][host-tensor]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; NUMA host tensor hardware behavior remains unverified");
  CUDA_ASSERT_OK(cudaSetDevice(0));
  const mmltk::common::system::ScopedExecutionPolicy policy(
      mmltk::frameworks::gpu::test_support::selected_test_execution_policy(0));
  at::Tensor retained;
  {
    mmltk::backend::ml::cuda::NumaHostTensor owner(0);
    retained = owner.view({1024}, at::kLong);
    retained.fill_(17);
    auto* const first = retained.data_ptr();
    auto small = owner.view({2, 4}, at::kLong);
    REQUIRE(small.is_contiguous());
    REQUIRE(small.data_ptr() == first);
    REQUIRE(small.numel() == 8);
    unsigned int registration_flags = 0U;
    REQUIRE(cuMemHostGetFlags(&registration_flags, small.data_ptr()) == CUDA_SUCCESS);
    auto larger = owner.view({8192}, at::kLong);
    REQUIRE(larger.data_ptr() != first);
    larger.fill_(29);
    REQUIRE(retained[1023].item<std::int64_t>() == 17);
    REQUIRE_THROWS(owner.view({-1}, at::kLong));
  }
  REQUIRE(retained[0].item<std::int64_t>() == 17);
  auto device = retained.to(at::Device(at::kCUDA, 0), at::kLong, true);
  REQUIRE(at::equal(mmltk::backend::ml::cuda::numa_readback(device), retained));
}

TEST_CASE("Settled NUMA handoff release avoids context waits and preserves escaped borrowers",
          "[cuda][numa][host-tensor]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; settled host release unexecuted");
  CUDA_ASSERT_OK(cudaSetDevice(0));
  const mmltk::common::system::ScopedExecutionPolicy policy(
      mmltk::frameworks::gpu::test_support::selected_test_execution_policy(0));

  struct Counts {
    unsigned waits = 0, releases = 0;
  } counts;

  mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations;
  operations.context.context = &counts;
  operations.synchronize = +[](void* state) {
    ++static_cast<Counts*>(state)->waits;
    return cuCtxSynchronize();
  };
  operations.unregister = +[](void* state, void* address) {
    ++static_cast<Counts*>(state)->releases;
    return cuMemHostUnregister(address);
  };
  {
    mmltk::backend::ml::cuda::NumaHostTensor owner(0, {}, {}, operations);
    auto source = owner.view({64}, at::kFloat);
    source.fill_(.5F);
    auto destination = source.to(at::Device(at::kCUDA, 0), at::kFloat, true);
    CUDA_ASSERT_OK(cudaDeviceSynchronize());  // The owning DMA is physically settled.
    CHECK(owner.ReleaseSettled() == CUDA_ERROR_NOT_READY);
    CHECK(counts.releases == 0);
    source = at::Tensor{};
    CHECK(owner.ReleaseSettled() == CUDA_SUCCESS);
    CHECK(counts.releases == 1);
    CHECK(counts.waits == 0);
    CHECK(destination.cpu().sum().item<float>() == 32.F);
  }
  CHECK(counts.waits == 0);
  at::Tensor escaped;
  {
    mmltk::backend::ml::cuda::NumaHostTensor owner(0, {}, {}, operations);
    escaped = owner.view({64}, at::kFloat);
    escaped.fill_(.25F);
    CHECK(owner.ReleaseSettled() == CUDA_ERROR_NOT_READY);
  }
  CHECK(escaped.sum().item<float>() == 16.F);
  CHECK(counts.waits == 0);
  escaped = at::Tensor{};
  CHECK(counts.waits == 1);
  CHECK(counts.releases == 2);
}

TEST_CASE("CUDA event pools reject invalid bounds and empty leases before device access",
          "[cpu][events]") {
  using mmltk::backend::ml::cuda::CudaEventPool;
  using Lease = CudaEventPool::Lease;
  static_assert(!std::is_copy_constructible_v<Lease> && !std::is_copy_assignable_v<Lease>);
  static_assert(std::is_nothrow_move_constructible_v<Lease> &&
                std::is_nothrow_move_assignable_v<Lease>);
  CHECK_THROWS_WITH(CudaEventPool(-1, 1), "CUDA event pool requires a valid owning device");
  CHECK_THROWS_WITH(CudaEventPool(0, 0), "CUDA event pool capacity is outside its fixed bound");
  CHECK_THROWS_WITH(CudaEventPool(0, CudaEventPool::max_capacity + 1),
                    "CUDA event pool capacity is outside its fixed bound");
  Lease empty;
  CHECK_FALSE(empty);
  CHECK_THROWS_WITH(empty.wait(0, "empty lease"), "cannot wait on a retired CUDA event lease");
  CHECK_THROWS_WITH(empty.retire(), "CUDA event lease was already retired");
}

TEST_CASE("CUDA event leases protect pending work and reject use after pool closure",
          "[cuda][events]") {
  using mmltk::backend::ml::cuda::CudaEventPool;
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; event pool ownership remains unverified");
  const mmltk::testsupport::ScopedTestStream producer(0), consumer;
  const auto destination = reinterpret_cast<std::uintptr_t>(consumer.get());
  CudaEventPool::Lease escaped;
  {
    CudaEventPool pool(0, 2);
    CHECK(pool.device() == 0);
    CHECK(pool.capacity() == 2);
    const auto record = [&] {
      return pool.record(reinterpret_cast<std::uintptr_t>(producer.get()), "record test readiness");
    };
    // Release the producer before the pool settles even on assertion failure.
    mmltk::testsupport::CudaTestGate gate;
    gate.hold(producer.get());
    auto first = record();
    auto second = record();
    REQUIRE(first);
    REQUIRE(second);
    CHECK_FALSE(record());
    CudaEventPool::Lease moved(std::move(*first));
    CHECK_FALSE(*first);
    CHECK_THROWS_WITH(first->wait(destination, "moved lease"),
                      "cannot wait on a retired CUDA event lease");
    moved.wait(destination, "wait for test readiness");
    CHECK(cudaStreamQuery(consumer.get()) == cudaErrorNotReady);
    moved = std::move(*second);
    CHECK_FALSE(*second);
    moved.retire();
    CHECK_FALSE(moved);
    CHECK_THROWS_WITH(moved.retire(), "CUDA event lease was already retired");
    CHECK_FALSE(record());
    gate.release();
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(producer.get()));
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(consumer.get()));
    auto reused = record();
    REQUIRE(reused);
    escaped = std::move(*reused);
    {
      auto abandoned = record();
      REQUIRE(abandoned);
    }
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(producer.get()));
    auto reclaimed = record();
    REQUIRE(reclaimed);
    CHECK_FALSE(record());
  }
  REQUIRE(escaped);
  CHECK_THROWS_WITH(escaped.wait(destination, "closed pool"), "CUDA event pool is closed");
  CHECK_THROWS_WITH(escaped.retire(), "CUDA event pool is closed");
}
