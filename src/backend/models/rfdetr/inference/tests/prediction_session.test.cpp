#include "backend/data/catalog/class_catalog.h"
#include "test_support/link_wrap.h"
#include <cuda.h>
#include "backend/data/catalog/keypoint_schema.h"
#include "backend/data/catalog/keypoint_visibility.h"
#include "backend/data/loading/compiled_slice.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/loading/compiled_transfer.h"
#include "backend/data/loading/data_loading_options.h"
#include "backend/data/loading/dataset_loader.h"
#include "common/io/file_memory.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include <cstddef>
#include "frameworks/gpu/memory/device_dma_session.h"
#include "backend/ml/torch/tests/catch_support.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/execution_precision.h"
#include "backend/models/rfdetr/inference/analysis/analysis_delivery.h"
#include "backend/models/rfdetr/inference/analysis/analysis_input.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "backend/models/rfdetr/inference/runtime/native_inference_lane.h"
#include "backend/models/rfdetr/core/postprocess.h"
#include "backend/ml/runtime/analysis_activity.h"
#include "backend/ml/runtime/analysis_capture.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/detector_execution.h"
#include "backend/ml/runtime/tensorrt/tensorrt_engine_access.h"
#include "backend/ml/runtime/tensorrt_context.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_cuda.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "frameworks/gpu/tests/terminal_retirement_fixture.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "backend/models/rfdetr/training/checkpoint/detail/training_artifact.h"
#include "frameworks/gpu/tests/pinned_host_fault.h"
#include "backend/ml/torch/tests/tensor_fixture.h"
#include "backend/models/rfdetr/core/tests/class_artifact_fixture.h"
#include "backend/models/rfdetr/core/tests/model_config_fixture.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/profile/profile_runner_common.h"
#include "inference_profile_options.h"
#include "test_support/gpu/cuda_test_gate.h"
#include "test_support/process/environment_test_utils.hpp"
#include "backend/media/live/gpu/live_gpu_pipeline.h"
#include "backend/media/live/gpu/live_gpu_publication.h"
#include "backend/media/live/live_session_controller.h"
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <c10/cuda/CUDAException.h>
#include <c10/cuda/CUDAGuard.h>
#include <ATen/cuda/CUDAContext.h>
#include <ATen/CPUGeneratorImpl.h>
#include <ATen/ops/upsample_bilinear2d.h>
#include "backend/models/rfdetr/inference/prediction_delivery.h"
#include "common/io/file_digest.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <iterator>
#include "common/math/checked_arithmetic.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/image/image_failure.h"
#include "backend/models/rfdetr/inference/validate.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/core/keypoint_layout.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/layers/detail/modules_technical.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/training/checkpoint.h"
#include "backend/models/rfdetr/training/tests/encoder_training_fixture.h"
#include "backend/models/rfdetr/training/train.h"
#include "backend/models/rfdetr/training/checkpoint/detail/model_merging.h"
#include "backend/models/rfdetr/training/checkpoint/detail/training_snapshot.h"
#include "backend/models/rfdetr/training/checkpoint/detail/training_session_checkpoint.h"
#include "backend/ml/runtime/onnx_environment.h"
#include "backend/models/rfdetr/inference/evaluation.h"
#include <onnx/onnx_pb.h>
#include <onnxruntime_cxx_api.h>
#include <cuda_runtime_api.h>
#include <nlohmann/json.hpp>
#include "test_support/async/async_test_utils.hpp"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/process/subprocess_test_utils.hpp"
#include "entrypoints/cli/tests/support/cli_path.h"
#include "backend/data/tests/test_fixture.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "common/system/cpu_affinity.h"
#include "common/system/execution_policy.h"
#include "backend/models/rfdetr/core/dataset_batch_lease.h"
#include <spdlog/sinks/callback_sink.h>
#include <array>
#include <tuple>
#include <limits>
#include <numeric>
#include <optional>
#include <atomic>
#include <cmath>
#include <algorithm>
#include <span>
#include <set>
#include <memory>
#include <meta>
#include <cstdint>
#include <stop_token>
#include <stdexcept>
#include <utility>
#include <vector>
#include <exception>
#include <filesystem>
#include <source_location>
#include <functional>
#include <future>
#include <chrono>
#include <fstream>
#include <string>
#include <string_view>
#include <unistd.h>
#include "backend/models/rfdetr/core/gpu_batch_preprocessor.h"
#include "backend/models/rfdetr/inference/prediction/prediction_capacity.h"
#include "backend/models/rfdetr/core/detection/detail/mask_pack_cuda.h"
#include <torch/utils.h>
#include "backend/ml/cuda/numa_host_tensor.h"
#include "backend/models/rfdetr/inference/prediction/prediction_count.h"
#include "backend/models/rfdetr/inference/prediction/prediction_raw_preparation.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/imaging/raster/image_operations.h"
import mmltk.backend.ml.cuda.torch_scope;
import mmltk.backend.models.rfdetr.inference.prediction;
import mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
import mmltk.backend.models.rfdetr.inference.loader;
import mmltk.backend.models.rfdetr.model_export;
import mmltk.common.logging.mmltk_logging;

namespace {
namespace test = mmltk::testsupport;
namespace gpu = mmltk::frameworks::gpu;
namespace io = mmltk::common::io;
namespace runtime = mmltk::backend::ml::runtime;
namespace data = mmltk::backend::data;
namespace class_data = mmltk::backend::data::catalog;
namespace data_test = mmltk::backend::data::testsupport;
namespace tensor_fixture = mmltk::backend::ml::testsupport;
using std::chrono_literals::operator""s;
constexpr char kPredictionTags[] = "[model][rfdetr][prediction][gpu]";

struct NativeInstallationFault {
  cudaStream_t stream{};
  cudaError_t create{};
  cudaError_t settle{};
  bool injected{};
  unsigned synchronizations{};
  std::promise<void>* first_sync{};
  cudaEvent_t event{};
  cudaError_t record{};
  cudaError_t observe{};
  unsigned observations{};
  test::TestGate* at_record{};
  inline static thread_local NativeInstallationFault* active{};
};

template <class T>
class ScopedObservation final {
public:
  ScopedObservation() = default;

  explicit ScopedObservation(T& value) noexcept { install(value); }

  ~ScopedObservation() { reset(); }

  ScopedObservation(const ScopedObservation&) = delete;
  ScopedObservation& operator=(const ScopedObservation&) = delete;

  void install(T& value) noexcept {
    slot_ = &T::active;
    *slot_ = &value;
  }

  void reset() noexcept {
    if (slot_) {
      *slot_ = nullptr;
      slot_ = nullptr;
    }
  }

private:
  T** slot_{};
};

struct TensorRtGraphObservation {
  TensorRtGraphObservation() : previous(std::exchange(active, this)) {}

  ~TensorRtGraphObservation() { active = previous; }

  void CheckSingleRetirement() const {
    CHECK(begins == 1);
    CHECK(launches == 1);
    CHECK(destroys == 1);
  }

  static thread_local TensorRtGraphObservation* active;
  TensorRtGraphObservation* previous;
  unsigned begins{}, ends{}, instantiations{}, launches{}, destroys{};
  int device{-1};
  cudaStream_t stream{};
  cudaStreamCaptureMode mode{};
  bool invalidate{};
  cudaError_t next_peek{};
  bool report_after_clear{};
  cudaError_t invalidation{}, end_status{}, begin_failure{}, end_failure{}, instantiate_failure{},
      launch_failure{}, destroy_failure{};
};

thread_local TensorRtGraphObservation* TensorRtGraphObservation::active{};

// Observe the actual session and arena, with optional refusals at specific admission steps.
struct OrtAllocatorObservation {
  const OrtSession* session{};
  OrtAllocator* allocator{};
  unsigned allocator_attempts{}, refuse_allocations{};
  bool refuse_placement{};
  std::size_t pinned_bytes{};
  void* pinned{};
  bool session_released{};
  bool allocator_released{};
  unsigned waits_at_allocator_release{};
  std::function<void()> after_session{};
  std::exception_ptr callback_failure{};
  inline static thread_local OrtAllocatorObservation* active{};
};

// A fresh lane pool creates its first lane's source fence before its completion
// fence. Observe real waits on that source fence on the submitting thread.
struct FirstLaneSourceFence {
  cudaEvent_t event{};
  unsigned waits{};
  std::stop_source* stop_on_wait{};
  static thread_local FirstLaneSourceFence* active;

  ~FirstLaneSourceFence() {
    if (active == this)
      active = nullptr;
  }
};

thread_local FirstLaneSourceFence* FirstLaneSourceFence::active{};
thread_local std::optional<cudaStream_t> rejected_batch_handoff;

struct CloseContextFault {
  bool capture{};
  unsigned restore_call{}, restores{};
  bool injected{};
  static thread_local CloseContextFault* active;
};

thread_local CloseContextFault* CloseContextFault::active{};
}  // namespace

MMLTK_DECLARE_TEST_WRAP(cuCtxGetCurrent, decltype(cuCtxGetCurrent));
MMLTK_DECLARE_TEST_WRAP(cuCtxSetCurrent, decltype(cuCtxSetCurrent));

extern "C" CUresult __wrap_cuCtxGetCurrent(CUcontext* context) {
  auto* fault = CloseContextFault::active;
  if (fault && fault->capture && !std::exchange(fault->injected, true))
    return CUDA_ERROR_DEINITIALIZED;
  return __real_cuCtxGetCurrent(context);
}

extern "C" CUresult __wrap_cuCtxSetCurrent(CUcontext context) {
  auto* fault = CloseContextFault::active;
  if (fault && ++fault->restores == fault->restore_call && !std::exchange(fault->injected, true))
    return CUDA_ERROR_DEINITIALIZED;
  return __real_cuCtxSetCurrent(context);
}

MMLTK_DECLARE_TEST_WRAP(OrtGetApiBase, decltype(OrtGetApiBase));

static const OrtApi& real_ort_api() noexcept {
  return *__real_OrtGetApiBase()->GetApi(ORT_API_VERSION);
}

extern "C" const OrtApiBase* __wrap_OrtGetApiBase() noexcept {
  static const OrtApiBase base = [] {
    auto value = *__real_OrtGetApiBase();
    value.GetApi = [](std::uint32_t version) noexcept -> const OrtApi* {
      const auto* real = __real_OrtGetApiBase()->GetApi(version);
      if (!real || version != ORT_API_VERSION)
        return real;
      static const OrtApi observed = [real] {
        auto api = *real;
        api.CreateAllocator = [](const OrtSession* session, const OrtMemoryInfo* info,
                                 OrtAllocator** out) noexcept {
          auto* watch = OrtAllocatorObservation::active;
          if (watch) {
            watch->session = session;
            if (++watch->allocator_attempts <= watch->refuse_allocations)
              return real_ort_api().CreateStatus(ORT_FAIL, "refused session allocator");
          }
          const auto status = real_ort_api().CreateAllocator(session, info, out);
          if (watch && !status) {
            watch->allocator = *out;
            if (watch->pinned_bytes) {
              try {
                Ort::ThrowOnError(
                    real_ort_api().AllocatorAlloc(*out, watch->pinned_bytes, &watch->pinned));
              } catch (...) {
                watch->callback_failure = std::current_exception();
              }
            }
          }
          return status;
        };
        api.SessionGetMemoryInfoForInputs = [](const OrtSession* session,
                                               const OrtMemoryInfo** placements,
                                               std::size_t count) noexcept {
          if (auto* watch = OrtAllocatorObservation::active;
              watch && watch->refuse_placement && watch->session == session)
            return real_ort_api().CreateStatus(ORT_FAIL, "refused input placement");
          return real_ort_api().SessionGetMemoryInfoForInputs(session, placements, count);
        };
        api.ReleaseSession = [](OrtSession* session) noexcept {
          real_ort_api().ReleaseSession(session);
          if (auto* watch = OrtAllocatorObservation::active;
              session && watch && watch->session == session) {
            watch->session_released = true;
            if (watch->after_session) {
              try {
                watch->after_session();
              } catch (...) {
                watch->callback_failure = std::current_exception();
              }
            }
          }
        };
        api.ReleaseAllocator = [](OrtAllocator* allocator) noexcept {
          if (auto* watch = OrtAllocatorObservation::active;
              allocator && watch && watch->allocator == allocator) {
            watch->allocator_released = true;
            if (auto* wait = NativeInstallationFault::active)
              watch->waits_at_allocator_release = wait->synchronizations;
          }
          real_ort_api().ReleaseAllocator(allocator);
        };
        return api;
      }();
      return &observed;
    };
    return value;
  }();
  return &base;
}

MMLTK_DECLARE_TEST_WRAP(cudaPeekAtLastError, decltype(cudaPeekAtLastError));

extern "C" cudaError_t __wrap_cudaPeekAtLastError() {
  auto* watch = TensorRtGraphObservation::active;
  if (watch && watch->next_peek != cudaSuccess)
    return std::exchange(watch->next_peek, cudaSuccess);
  return __real_cudaPeekAtLastError();
}

using mmltk::backend::ml::runtime::detail::EngineErrors;
extern "C" void real_recorder_clear(EngineErrors*) noexcept
    asm("__real__ZN5mmltk7backend2ml7runtime6detail12EngineErrors5clearEv");
extern "C" void wrap_recorder_clear(EngineErrors*) noexcept
    asm("__wrap__ZN5mmltk7backend2ml7runtime6detail12EngineErrors5clearEv");

extern "C" void wrap_recorder_clear(EngineErrors* recorder) noexcept {
  real_recorder_clear(recorder);
  auto* watch = TensorRtGraphObservation::active;
  if (watch && std::exchange(watch->report_after_clear, false))
    static_cast<void>(recorder->reportError(nvinfer1::ErrorCode::kFAILED_ALLOCATION,
                                            "test ordinary enqueue allocation refusal"));
}

MMLTK_DECLARE_TEST_WRAP(cudaEventRecord, decltype(cudaEventRecord));

extern "C" cudaError_t __wrap_cudaEventRecord(cudaEvent_t event, cudaStream_t stream) {
  if (auto* fault = NativeInstallationFault::active; fault && fault->event == event) {
    if (fault->at_record)
      fault->at_record->ArriveAndWait();
    if (fault->record != cudaSuccess)
      return fault->record;
  }
  return __real_cudaEventRecord(event, stream);
}

MMLTK_DECLARE_TEST_WRAP(cudaEventCreateWithFlags, decltype(cudaEventCreateWithFlags));
MMLTK_DECLARE_TEST_WRAP(cudaEventSynchronize, decltype(cudaEventSynchronize));
MMLTK_DECLARE_TEST_WRAP(cudaStreamSynchronize, decltype(cudaStreamSynchronize));
MMLTK_DECLARE_TEST_WRAP(cudaStreamBeginCapture, cudaError_t(cudaStream_t, cudaStreamCaptureMode));
MMLTK_DECLARE_TEST_WRAP(cudaStreamEndCapture, decltype(cudaStreamEndCapture));
MMLTK_DECLARE_TEST_WRAP(cudaGraphInstantiate,
                        cudaError_t(cudaGraphExec_t*, cudaGraph_t, unsigned long long));
MMLTK_DECLARE_TEST_WRAP(cudaGraphLaunch, decltype(cudaGraphLaunch));
MMLTK_DECLARE_TEST_WRAP(cudaGraphExecDestroy, decltype(cudaGraphExecDestroy));

extern "C" cudaError_t __wrap_cudaStreamBeginCapture(cudaStream_t stream,
                                                     cudaStreamCaptureMode mode) {
  if (auto* watch = TensorRtGraphObservation::active) {
    ++watch->begins;
    watch->stream = stream;
    watch->mode = mode;
    if (const auto status = cudaGetDevice(&watch->device); status != cudaSuccess)
      return status;
    if (watch->begin_failure != cudaSuccess)
      return watch->begin_failure;
  }
  return __real_cudaStreamBeginCapture(stream, mode);
}

extern "C" cudaError_t __wrap_cudaStreamEndCapture(cudaStream_t stream, cudaGraph_t* graph) {
  auto* watch = TensorRtGraphObservation::active;
  if (watch && watch->invalidate)
    watch->invalidation = __real_cudaStreamSynchronize(stream);
  const auto status = __real_cudaStreamEndCapture(stream, graph);
  if (watch) {
    ++watch->ends;
    watch->end_status = status;
    if (status == cudaSuccess && watch->end_failure != cudaSuccess)
      return watch->end_failure;
  }
  return status;
}

extern "C" cudaError_t __wrap_cudaGraphInstantiate(cudaGraphExec_t* executable, cudaGraph_t graph,
                                                   unsigned long long flags) {
  if (auto* watch = TensorRtGraphObservation::active) {
    ++watch->instantiations;
    if (watch->instantiate_failure != cudaSuccess)
      return watch->instantiate_failure;
  }
  return __real_cudaGraphInstantiate(executable, graph, flags);
}

extern "C" cudaError_t __wrap_cudaGraphLaunch(cudaGraphExec_t executable, cudaStream_t stream) {
  if (auto* watch = TensorRtGraphObservation::active) {
    ++watch->launches;
    if (watch->launch_failure != cudaSuccess)
      return watch->launch_failure;
  }
  return __real_cudaGraphLaunch(executable, stream);
}

extern "C" cudaError_t __wrap_cudaGraphExecDestroy(cudaGraphExec_t executable) {
  if (auto* watch = TensorRtGraphObservation::active) {
    ++watch->destroys;
    if (watch->destroy_failure != cudaSuccess)
      return watch->destroy_failure;
  }
  return __real_cudaGraphExecDestroy(executable);
}

MMLTK_DECLARE_TEST_WRAP(cudaStreamWaitEvent, decltype(cudaStreamWaitEvent));

extern "C" cudaError_t __wrap_cudaStreamWaitEvent(cudaStream_t stream, cudaEvent_t event,
                                                  unsigned flags) {
  if (rejected_batch_handoff == stream) {
    rejected_batch_handoff.reset();
    return cudaErrorInvalidResourceHandle;
  }
  return __real_cudaStreamWaitEvent(stream, event, flags);
}

extern "C" cudaError_t __wrap_cudaEventCreateWithFlags(cudaEvent_t* event, unsigned flags) {
  auto* fault = NativeInstallationFault::active;
  if (fault && !fault->injected && flags == cudaEventDisableTiming) {
    fault->injected = true;
    return fault->create;
  }
  const auto status = __real_cudaEventCreateWithFlags(event, flags);
  auto* fence = FirstLaneSourceFence::active;
  if (fence && !fence->event && flags == cudaEventDisableTiming && status == cudaSuccess)
    fence->event = *event;
  return status;
}

extern "C" cudaError_t __wrap_cudaEventSynchronize(cudaEvent_t event) {
  if (auto* fault = NativeInstallationFault::active;
      fault && fault->event == event && fault->observe != cudaSuccess) {
    ++fault->observations;
    return fault->observe;
  }
  const auto status = __real_cudaEventSynchronize(event);
  auto* fence = FirstLaneSourceFence::active;
  if (fence && fence->event == event && status == cudaSuccess) {
    ++fence->waits;
    if (fence->stop_on_wait)
      fence->stop_on_wait->request_stop();
  }
  return status;
}

extern "C" cudaError_t __wrap_cudaStreamSynchronize(cudaStream_t stream) {
  auto* fault = NativeInstallationFault::active;
  if (fault && fault->injected && fault->stream == stream) {
    if (++fault->synchronizations == 1 && fault->first_sync)
      test::release_test_promise(*fault->first_sync);
    if (fault->settle != cudaSuccess)
      return fault->settle;
  }
  return __real_cudaStreamSynchronize(stream);
}
namespace rfdetr = mmltk::backend::models::rfdetr;
using rfdetr::test_support::write_prediction_model;

namespace {
using rfdetr::PredictionMaskChunk;
using Product = rfdetr::ReflectedTensorPacket<runtime::AnalysisKeypoint>;

template <class Observe>
auto observe_prediction_log(Observe observe) {
  namespace logging = mmltk::common::logging;
  const auto sink = std::make_shared<spdlog::sinks::callback_sink_mt>(
      [observe = std::move(observe)](const spdlog::details::log_msg& message) {
        observe(std::string_view(message.payload.data(), message.payload.size()));
      });
  const auto previous_level = logging::level();
  logging::set_level(spdlog::level::debug);
  logging::debug([&](auto& logger) { logger.sinks().push_back(sink); });
  return test::ScopedTestCleanup([previous_level, sink] {
    logging::debug([&](auto& logger) { std::erase(logger.sinks(), sink); });
    logging::set_level(previous_level);
  });
}

void check_compiled_prediction_pixels(const rfdetr::PredictionPixels& pixels,
                                      const data::CompiledDataset& source, std::uint32_t slot) {
  REQUIRE(pixels.chw);
  REQUIRE(pixels.custody);
  REQUIRE(pixels.width == source.header().image_width);
  REQUIRE(pixels.height == source.header().image_height);
  const auto bytes = source.header().image_stride;
  std::vector<float> actual(bytes / sizeof(float));
  const auto lane = reinterpret_cast<cudaStream_t>(pixels.stream);
  MMLTK_REQUIRE_CUDA(
      cudaMemcpyAsync(actual.data(), pixels.chw, bytes, cudaMemcpyDeviceToHost, lane));
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(lane));
  CHECK(std::ranges::equal(actual, std::span(source.image_pixels(slot), actual.size())));
}

template <class Run>
void check_cuda_operation(Run&& run, cudaError_t status, std::string_view operation,
                          std::string_view expression = {},
                          std::source_location site = std::source_location::current()) {
  INFO(site.file_name() << ':' << site.line() << ' ' << expression);
  try {
    run();
    FAIL("failed CUDA operation returned successfully");
  } catch (const runtime::CudaOperationError& error) {
    CHECK(error.status() == status);
    CHECK(std::string_view(error.what()) == runtime::CudaOperationError(status, operation).what());
  }
}

#define CHECK_CUDA_FAILURE(status, operation, ...) \
  check_cuda_operation([&] { static_cast<void>(__VA_ARGS__); }, status, operation, #__VA_ARGS__)

template <class Session, class Run>
void check_delivery_retirement(Run&& run, std::string_view refused_operation) {
  auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(16);
  Session session;
  const auto deliver = [&](auto completed) {
    run(session, authority, completed);
  };
  CHECK_THROWS_AS(
      deliver([](rfdetr::PredictionPixels) { throw std::domain_error("delivery failed"); }),
      std::domain_error);
  CHECK(session.Close() == runtime::kRuntimeSuccess);
  REQUIRE(authority->admission_open());
  auto lease = gpu::ReserveTerminalCudaLease(*authority);
  std::weak_ptr<void> retained;
  constexpr auto status = cudaErrorInvalidResourceHandle;
  constexpr auto operation = "source consumer completion";
  check_cuda_operation(
      [&] {
        deliver([&](rfdetr::PredictionPixels pixels) {
          REQUIRE(pixels.custody);
          retained = pixels.custody;
          std::move(lease).Install(gpu::TerminalCudaCustody::Share(std::move(pixels.custody)),
                                   status);
          throw runtime::CudaOperationError{status, operation};
        });
      },
      status, operation);
  REQUIRE_FALSE(retained.expired());
  CHECK(authority->fact().first_failure == status);
  for (unsigned attempt = 0; attempt < 2; ++attempt) {
    check_cuda_operation(
        [&] {
          deliver(
              [](rfdetr::PredictionPixels) { FAIL("terminal session delivered another image"); });
        },
        status, refused_operation);
    CHECK(session.Close() == status);
  }
  CHECK_FALSE(retained.expired());
  // Measure the final restoration of this exact Close path; nested resource scopes
  // finish first. Arm only during Close, and fail only that final driver call.
  unsigned final_restore = 0;
  for (const unsigned mode : {0U, 1U, 2U}) {
    Session closing;
    auto close_authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(16);
    run(closing, close_authority, [](auto) {});
    CUcontext caller{};
    REQUIRE(cuCtxGetCurrent(&caller) == CUDA_SUCCESS);
    MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
    CloseContextFault fault{.capture = mode == 1U, .restore_call = mode == 2U ? final_restore : 0U};
    const test::ScopedTestCleanup restore{[&] {
      CloseContextFault::active = nullptr;
      static_cast<void>(cuCtxSetCurrent(caller));
    }};
    CloseContextFault::active = &fault;
    const auto closed = closing.Close();
    CloseContextFault::active = nullptr;
    REQUIRE(cuCtxSetCurrent(caller) == CUDA_SUCCESS);
    if (mode == 0U) {
      REQUIRE(closed == runtime::kRuntimeSuccess);
      REQUIRE(fault.restores > 0U);
      final_restore = fault.restores;
    } else {
      REQUIRE(fault.injected);
      if (mode == 2U)
        CHECK(fault.restores == final_restore);
      const auto driver_status = static_cast<cudaError_t>(CUDA_ERROR_DEINITIALIZED);
      CHECK(closed == driver_status);
      CHECK(close_authority->fact().first_failure == driver_status);
      for (unsigned attempt = 0; attempt < 2; ++attempt) {
        CHECK(closing.Close() == driver_status);
        check_cuda_operation(
            [&] {
              run(closing, close_authority,
                  [](auto) { FAIL("terminal session delivered another image"); });
            },
            driver_status, refused_operation);
      }
    }
  }
  for (const bool recorded : {false, true})
    for (const auto drain_status : {status, cudaErrorInvalidValue}) {
      auto drain_authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(16);
      auto source_lease = gpu::ReserveTerminalCudaLease(*drain_authority);
      Session draining;
      std::weak_ptr<void> source;
      NativeInstallationFault fault{};
      ScopedObservation<NativeInstallationFault> binding;
      check_cuda_operation(
          [&] {
            run(draining, drain_authority, [&](rfdetr::PredictionPixels pixels) {
              REQUIRE(pixels.custody);
              if (recorded) {
                source = pixels.custody;
                std::move(source_lease)
                    .Install(gpu::TerminalCudaCustody::Share(std::move(pixels.custody)), status);
              }
              fault.stream = reinterpret_cast<cudaStream_t>(pixels.stream);
              MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(fault.stream));
              fault.settle = drain_status;
              fault.injected = true;
              binding.install(fault);
              throw runtime::CudaOperationError{status, operation};
            });
          },
          drain_status, "prediction exceptional retirement");
      binding.reset();
      CHECK(fault.synchronizations > 0U);
      const auto first = recorded ? status : drain_status;
      CHECK(drain_authority->fact().first_failure == first);
      for (unsigned attempt = 0; attempt < 2; ++attempt) {
        check_cuda_operation(
            [&] {
              run(draining, drain_authority,
                  [](auto) { FAIL("terminal session delivered another image"); });
            },
            first, refused_operation);
        CHECK(draining.Close() == first);
      }
      if (recorded)
        CHECK_FALSE(source.expired());
    }
}

rfdetr::DecodedNativeModelState native_checkpoint(
    std::vector<rfdetr::NormalizedModelStateEntry> entries,
    const rfdetr::NativeRfDetrConfig& config, const rfdetr::ModelClassLayout& layout) {
  rfdetr::DecodedNativeModelState checkpoint(std::move(entries));
  rfdetr::ResolvedModelArtifacts artifacts;
  artifacts.config = config;
  artifacts.class_layout = layout;
  checkpoint.metadata = rfdetr::make_native_checkpoint_metadata(artifacts, config.num_classes);
  return checkpoint;
}

rfdetr::ModelClassDescriptor simplify_with_companion(
    const std::filesystem::path& path, const std::filesystem::path& companion,
    const rfdetr::ModelClassLayout& layout,
    const std::vector<rfdetr::RfdetrNamedOutputRole>& roles) {
  rfdetr::test_support::write_class_descriptor_fixture(
      companion, {1, io::sha256_hex(io::sha256_file(path)), layout, roles});
  rfdetr::simplify_onnx_model_file(path);
  return rfdetr::test_support::checked_class_descriptor_fixture(path, companion, layout);
}

mmltk_onnx::ModelProto read_fixture_graph(
    const std::filesystem::path& path,
    std::source_location site = std::source_location::current()) {
  INFO(site.line() << " reading " << path);
  std::ifstream input(path, std::ios::binary);
  mmltk_onnx::ModelProto model;
  REQUIRE(model.ParseFromIstream(&input));
  return model;
}

void write_fixture_graph(const std::filesystem::path& path, const mmltk_onnx::ModelProto& model,
                         std::source_location site = std::source_location::current()) {
  INFO(site.line() << " writing " << path);
  std::ofstream output(path, std::ios::binary | std::ios::trunc);
  REQUIRE(model.SerializeToOstream(&output));
  output.close();
  REQUIRE(output);
}

// One cropped BGR source and caller-owned planes, all submitted on the guarded test stream.
struct AnalysisTestFrame {
  explicit AnalysisTestFrame(cudaStream_t submitted_stream)
      : stream(submitted_stream),
        pixels(torch::zeros({32, 32, 3},
                            torch::TensorOptions().device(torch::kCUDA).dtype(at::kByte))) {}

  void Reserve(runtime::AnalysisRegion region, runtime::AnalysisOutputCapacity capacity) {
    output = {.source_region = region,
              .value_capacity = capacity.candidates,
              .keypoint_capacity = capacity.joints};
    planes.clear();
    runtime::visit_analysis_planes(output, [&]<std::meta::info>(auto rule, auto& buffer) {
      if (rule.head == runtime::AnalysisPlaneHead::Keypoints && !capacity.joints)
        return;
      if (rule.head == runtime::AnalysisPlaneHead::Masks && !capacity.mask_width)
        return;
      buffer = rule.describe(capacity);
      // Each byte starts out of band for the fixture's colors, masks, scores and class references.
      auto& tensor = planes.emplace_back(
          torch::full({static_cast<std::int64_t>(buffer.capacity_bytes)}, 255, pixels.options()));
      buffer.address = reinterpret_cast<std::uintptr_t>(tensor.data_ptr());
    });
  }

  runtime::AnalysisResult Submit(runtime::AnalysisProvider& provider) {
    return Submit(provider, {&output.source_region, 1}, {&output, 1});
  }

  runtime::AnalysisResult Submit(runtime::AnalysisProvider& provider,
                                 std::span<const runtime::AnalysisRegion> regions,
                                 std::span<runtime::AnalysisAnnotationStorage> annotations,
                                 const void* prepared = nullptr) {
    MMLTK_REQUIRE_CUDA(cudaEventRecord(ready.get(), stream));
    return provider.Analyze(
        {.identity = {++frame, 1},
         .source = {runtime::AnalysisDeviceBuffer::describe(
                        {3, {32, 32, 3}}, runtime::AnalysisElementType::Uint8,
                        reinterpret_cast<std::uintptr_t>(pixels.data_ptr())),
                    96, 32, 32, 3, pixels.get_device(), stored, requested},
         .source_ready = {pixels.get_device(), reinterpret_cast<std::uintptr_t>(ready.get()),
                          reinterpret_cast<std::uintptr_t>(stream)},
         .regions = regions,
         .annotations = annotations,
         .prepared_input = prepared});
  }

  torch::Tensor Read(const runtime::AnalysisDeviceBuffer& plane, at::ScalarType scalar) const {
    std::array<std::int64_t, runtime::kMaximumAnalysisRank> shape{};
    std::copy_n(plane.shape.extents, plane.shape.rank, shape.begin());
    return torch::from_blob(reinterpret_cast<void*>(plane.address),
                            at::IntArrayRef(shape.data(), plane.shape.rank),
                            pixels.options().dtype(scalar))
        .cpu();
  }

  cudaStream_t stream;
  torch::Tensor pixels;
  gpu::SourceChannels stored = gpu::SourceChannels::Bgr, requested = gpu::SourceChannels::Bgr;
  std::uint64_t frame{};
  runtime::AnalysisAnnotationStorage output;
  std::vector<torch::Tensor> planes;
  test::ScopedTestEvent ready;
};
}  // namespace

TEST_CASE("Image prediction applies selected RGB methods while retaining original preview custody",
          "[model][rfdetr][prediction][gpu][torch_resize]") {
  using namespace mmltk::backend::imaging::resample;
  const test::ScopedTempDir root("prediction-rgb-resampling");
  auto request = rfdetr::test_support::prediction_image_fixture(root.path());
  request.include_masks = false;
  std::vector<std::uint8_t> rgb(17 * 13 * 3);
  for (std::size_t i = 0; i < rgb.size(); ++i)
    rgb[i] = static_cast<std::uint8_t>((i * 31 + i / 7) % 256);
  {
    std::ofstream output(request.image_inputs.front().image_path,
                         std::ios::binary | std::ios::trunc);
    output << "P6\n17 13\n255\n";
    output.write(reinterpret_cast<const char*>(rgb.data()),
                 static_cast<std::streamsize>(rgb.size()));
  }
  // The existing fixture keeps its output shapes and postprocessing, but here
  // the logits expose the admitted normalized pixels through the model input.
  auto model = read_fixture_graph(request.onnx_path);
  for (auto& value : *model.mutable_graph()->mutable_initializer()) {
    if (value.name() == "zero")
      value.set_float_data(0, .1F);
    if (value.name() == "pred_logits_values")
      for (int i = 0; i < value.float_data_size(); ++i)
        value.set_float_data(i, 0.F);
  }
  write_fixture_graph(request.onnx_path, model);
  const test::ScopedTestStream stream;
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.get()),
                                               true};
  rfdetr::PredictionSession session;
  std::vector<rfdetr::PredictionPixels> retained;
  for (const auto method : {RgbResizeMethod::Native, RgbResizeMethod::TorchBilinear,
                            RgbResizeMethod::TorchBilinearAntialias, RgbResizeMethod::Native}) {
    request.resize_method = method;
    std::vector<float> expected(3 * 8 * 8);
    RgbImageResizer resize(1, false, method);
    resize.resize_to_planar({rgb.data(), {17, 13, 51, 0, rgb.size(), RgbPixelFormat::RGB8}},
                            {expected.data(),
                             {8, 8, 8 * sizeof(float), 64 * sizeof(float),
                              expected.size() * sizeof(float), RgbPixelFormat::PlanarUnitSrgbF32}},
                            ImageResizeMode::Stretch);
    constexpr std::array means{.485F, .456F, .406F}, deviations{.229F, .224F, .225F};
    double total = 0;
    for (std::size_t i = 0; i < expected.size(); ++i)
      total += (expected[i] - means[i / 64]) / deviations[i / 64];
    const auto score = 1. / (1. + std::exp(-.1 * total / static_cast<double>(expected.size())));
    const auto result = session.Run(
        request, command,
        {.source_pixels = true, .completed = [&](const auto& record, auto pixels, const auto&) {
           REQUIRE(record.detections.size() == 2);
           for (const auto& detection : record.detections)
             CHECK(std::abs(detection.score - score) < 1e-5);
           CHECK(pixels.width == 17);
           CHECK(pixels.height == 13);
           REQUIRE(pixels.rgb8);
           REQUIRE(pixels.custody);
           CHECK(std::ranges::equal(std::span(pixels.rgb8, rgb.size()), rgb));
           retained.push_back(std::move(pixels));
         }});
    REQUIRE(result.processed_images == 1);
  }
  for (const auto& pixels : retained)
    CHECK(std::ranges::equal(std::span(pixels.rgb8, rgb.size()), rgb));
}

TEST_CASE("A retained ONNX prediction session rebinds replaced external logits", kPredictionTags) {
  const test::ScopedTempDir root("prediction-sidecars");
  const auto sidecar = root / "logits.bin";
  auto request = rfdetr::test_support::prediction_image_fixture(root.path(), 1, sidecar);
  request.include_masks = false;
  std::vector<float> logits(std::filesystem::file_size(sidecar) / sizeof(float));
  REQUIRE_FALSE(logits.empty());
  test::ScopedTestStream stream, second_stream;
  const auto command =
      runtime::BorrowedCommandStream{reinterpret_cast<std::uintptr_t>(stream.get()), true};
  const auto second =
      runtime::BorrowedCommandStream{reinterpret_cast<std::uintptr_t>(second_stream.get()), true};
  const bool compile = GENERATE(false, true);
  rfdetr::RfdetrRuntimeBackendOptions options{
    .artifacts = request,
    .backend =
        compile ? rfdetr::InferenceArtifactKind::TensorRt : rfdetr::InferenceArtifactKind::Onnx,
    .lane = {
      .device = 0, .command_stream = command, .static_resolution = 8, .maximum_detections = 2}};
  if (compile)
    options.deployment = rfdetr::DeploymentBuild{.precision = rfdetr::DeploymentPrecision::Float32};
  const auto alias = root / "selected-directory";
  std::filesystem::create_directory_symlink(request.onnx_path.parent_path(), alias);
  options.artifacts.onnx_path = alias / request.onnx_path.filename();
  options.selection = rfdetr::inspect_onnx_artifact(
                          std::make_shared<const rfdetr::ClassArtifactAdmission>(request.onnx_path))
                          .evidence;
  std::stop_source withdraw_clone;
  unsigned clone_checks = 0;
  options.selection.verify_sources = [&](std::stop_token stop) {
    if (stop == withdraw_clone.get_token() && ++clone_checks == 2)
      withdraw_clone.request_stop();
  };
  auto admitted = rfdetr::make_rfdetr_runtime_backend(options);
  CHECK_THROWS_AS(admitted->MakeLane(second, {}, withdraw_clone.get_token()),
                  rfdetr::ArtifactPublicationCancelled);
  CHECK(clone_checks == 2);
  CHECK_THROWS_AS(admitted->sources_match(withdraw_clone.get_token()),
                  rfdetr::ArtifactPublicationCancelled);
  CHECK(admitted->sources_match({}));
  auto healthy = admitted->MakeLane(second);
  CHECK(admitted->model_info().model_path == options.artifacts.onnx_path);
  CHECK(healthy->model_info().model_path == options.artifacts.onnx_path);
  CHECK(healthy->deployment() == admitted->deployment());
  CHECK(healthy->logits_shape() == admitted->logits_shape());
  CHECK(healthy->output_contract() == admitted->output_contract());
  CHECK(std::ranges::equal(healthy->output_roles(), admitted->output_roles()));
  CHECK(healthy->class_layout()->record() == admitted->class_layout()->record());
  if (compile) {
    REQUIRE(healthy->deployment());
    CHECK(healthy->deployment()->precision == rfdetr::DeploymentPrecision::Float32);
  }
  REQUIRE(healthy->Close() == runtime::kRuntimeSuccess);
  const auto diverted = root / "diverted";
  std::filesystem::create_directory(diverted);
  std::filesystem::remove(alias);
  std::filesystem::create_directory_symlink(diverted, alias);
  options.selection.RequireNamedSourcesUnchanged({});
  CHECK_THROWS(admitted->MakeLane(second));
  std::filesystem::remove(alias);
  std::filesystem::create_directory_symlink(request.onnx_path.parent_path(), alias);
  if (!compile) {
    auto deployment = options;
    deployment.deployment =
        rfdetr::DeploymentBuild{.precision = rfdetr::DeploymentPrecision::Float32};
    auto first = rfdetr::make_rfdetr_runtime_backend(deployment);
    auto clone = first->MakeLane(second);
    const auto path = clone->class_artifact()->artifact_path();
    CHECK(path != request.onnx_path);
    CHECK(first->class_artifact() == clone->class_artifact());
    REQUIRE(first->Close() == runtime::kRuntimeSuccess);
    first.reset();
    clone->RequireSourcesUnchanged({});
    const auto inspected = rfdetr::load_onnx_model_info(path);
    CHECK(inspected.deployment == clone->deployment());
    CHECK(clone->artifact_sha256() == io::sha256_hex(io::sha256_file(path)));
    auto predict = request;
    predict.backend = rfdetr::InferenceArtifactKind::Onnx;
    predict.deployment = deployment.deployment;
    rfdetr::PredictionSession session;
    const auto result = session.Run(predict, command);
    CHECK(result.artifacts.input_path == request.onnx_path);
    CHECK(result.artifacts.input_kind == "onnx");
    CHECK(result.artifacts.class_layout == clone->class_layout()->record());
    CHECK(result.artifacts.deployment == clone->deployment());
    CHECK(result.artifacts.artifact_sha256 == clone->artifact_sha256());
    CHECK(result.artifacts.config.resolution == 8);
    CHECK(result.artifacts.config.num_queries == inspected.num_queries);
    CHECK(result.artifacts.source_num_queries == inspected.num_queries);
    CHECK(result.artifacts.config.num_classes == inspected.num_classes);
    CHECK(result.artifacts.config.task == inspected.output_contract.value().task);
    const auto* preset = rfdetr::find_preset_catalog_entry(result.artifacts.preset_name);
    REQUIRE(preset);
    CHECK(result.artifacts.automatic_num_queries_cap ==
          rfdetr::native_config_from_preset(*preset).num_queries);
    CHECK(result.backend_name == "onnx");
    REQUIRE(clone->Close() == runtime::kRuntimeSuccess);
    clone.reset();
    CHECK_FALSE(std::filesystem::exists(path));
  }
  rfdetr::PredictionSession session;
  float previous = 0;
  for (const float value : {2.F, 5.F}) {
    std::ranges::fill(logits, value);
    auto stage = sidecar;
    stage += ".new";
    {
      std::ofstream out(stage, std::ios::binary);
      out.write(reinterpret_cast<const char*>(logits.data()), logits.size() * sizeof(float));
    }
    std::filesystem::rename(stage, sidecar);
    CHECK_FALSE(admitted->sources_match({}));
    CHECK_THROWS(admitted->MakeLane(second));
    float observed = 0;
    const auto result = session.Run(request, {reinterpret_cast<std::uintptr_t>(stream.get()), true},
                                    {.completed = [&](const auto& record, auto, auto const&) {
                                      REQUIRE_FALSE(record.detections.empty());
                                      observed = record.detections.front().score;
                                    }});
    REQUIRE(result.processed_images == 1);
    CHECK(observed > previous);
    previous = observed;
  }
  REQUIRE(admitted->Close() == runtime::kRuntimeSuccess);
}

TEST_CASE("RF-DETR builders merge a shared timing cache through its canonical lock",
          "[model][rfdetr][deployment][gpu]") {
  const test::ScopedTempDir root("rfdetr-timing-cache");
  const auto request = rfdetr::test_support::prediction_image_fixture(root.path(), 1);
  const auto cache = root / "timings" / "timing.cache", alias = root / "timing-alias";
  std::filesystem::create_directory(cache.parent_path());
  {
    std::ofstream empty(cache, std::ios::binary);
    REQUIRE(empty);
  }
  std::filesystem::create_symlink(cache, alias);
  rfdetr::BuildEngineRequest build;
  build.onnx_path = request.onnx_path;
  build.as_supplied = true;
  const auto compile = [&](const std::filesystem::path& timing,
                           const std::filesystem::path& output) {
    auto worker = build;
    worker.output_path = output;
    worker.timing_cache = timing;
    rfdetr::build_tensorrt_engine(worker);
  };
  auto second = test::launch_async([&] { compile(alias, root / "second.engine"); });
  compile(cache, root / "first.engine");
  second.get();
  REQUIRE(std::filesystem::file_size(cache) > 0);
  REQUIRE(std::filesystem::is_regular_file(cache.string() + ".lock"));
  CHECK_FALSE(std::filesystem::exists(alias.string() + ".lock"));
  CHECK(std::distance(std::filesystem::directory_iterator(cache.parent_path()),
                      std::filesystem::directory_iterator{}) == 2);
  // A contended load must acknowledge withdrawal while the other writer
  // still holds its lease, preserving the prior generation and source.
  const auto output = root / "withdraw.engine",
             lock_path = std::filesystem::path(cache.string() + ".lock");
  test::write_text_file(output, "previous engine");
  const auto source = rfdetr::ClassArtifactSnapshot::Read(request.onnx_path);
  const auto prior = io::FileSnapshot::Read(cache);
  auto owner = test::probe_file_lock(lock_path);
  REQUIRE(owner.available);
  const test::FileOpenWatch opened(lock_path);
  std::stop_source cancel, finished;
  auto waiting = test::launch_async([&] {
    const test::ScopedTestCleanup notify([&] { finished.request_stop(); });
    const test::ScopedTestStream stream(-1, gpu::ensure_cuda_ok);
    auto worker = build;
    worker.output_path = output;
    worker.timing_cache = alias;
    rfdetr::build_tensorrt_engine(worker, {reinterpret_cast<std::uintptr_t>(stream.get()), true},
                                  {}, cancel.get_token());
  });
  const test::ScopedTestCleanup settle([&] {
    cancel.request_stop();
    owner.descriptor = {};
  });
  // Surface a worker exception even when setup failed before opening the lock.
  const bool contended = opened.Await(finished.get_token());
  cancel.request_stop();
  REQUIRE(waiting.wait_for(15s) == std::future_status::ready);
  waiting.get();
  REQUIRE(contended);
  CHECK(rfdetr::ClassArtifactSnapshot::Read(request.onnx_path) == source);
  CHECK(test::read_text_file(output) == "previous engine");
  prior.RequireUnchanged(cache);
  for (const auto name : {"first.engine", "second.engine"}) {
    const rfdetr::ClassArtifactAdmission proof(root / name);
    CHECK_FALSE(proof.deployment());
    CHECK(proof.companion_descriptor() != nullptr);
  }
  // Both engines have identical RF bindings and class-only companions. The
  // actual deserializer must consume bytes belonging to the selected proof.
  namespace fs = std::filesystem;
  const auto selected = root / "selected.engine";
  fs::create_symlink(root / "first.engine", selected);
  const rfdetr::ClassArtifactAdmission original(root / "first.engine");
  const test::ScopedTestStream stream;
  runtime::RuntimeBackendOptions load{
    .kind = runtime::RuntimeBackendKind::TensorRt,
    .model_path = selected,
    .command_stream = {reinterpret_cast<std::uintptr_t>(stream.get()), true},
    .serialized_engine_file = original.file()};
  const auto accepted = runtime::make_runtime_backend(load);
  REQUIRE(accepted->model_info().output_count > 0);
  CHECK(accepted->model_info().model_path == selected);
  REQUIRE(accepted->Close() == runtime::kRuntimeSuccess);
  auto wrong_digest = std::make_shared<io::FileDigests>(*original.file());
  wrong_digest->sha256[0] ^= 1;
  load.serialized_engine_file = wrong_digest;
  CHECK_THROWS_WITH(runtime::make_runtime_backend(load),
                    Catch::Matchers::ContainsSubstring(
                        "serialized engine bytes differ from the admitted SHA-256"));
  rfdetr::ModelArtifactRequest supplied;
  supplied.tensorrt_path = selected;
  const rfdetr::RfdetrRuntimeBackendOptions inconsistent{
    .artifacts = supplied,
    .selection = {std::make_shared<const rfdetr::ClassArtifactAdmission>(selected, fs::path{},
                                                                         wrong_digest)},
    .lane = {
      .command_stream = load.command_stream, .static_resolution = 8, .maximum_detections = 2}};
  CHECK_THROWS_WITH(rfdetr::make_rfdetr_runtime_backend(inconsistent),
                    Catch::Matchers::ContainsSubstring(
                        "serialized engine bytes differ from the admitted SHA-256"));
  load.serialized_engine_file = original.file();
  fs::remove(selected);
  fs::create_symlink(root / "second.engine", selected);
  CHECK_THROWS_WITH(runtime::make_runtime_backend(load),
                    Catch::Matchers::ContainsSubstring("differs from its admitted snapshot"));
  fs::remove(selected);
  REQUIRE(::mkfifo(selected.c_str(), 0600) == 0);
  auto refused = test::launch_async([&] {
    auto lane = runtime::make_runtime_backend(load);
    return lane->Close();
  });
  const auto completed = refused.wait_for(10s);
  if (completed != std::future_status::ready) {
    // Release a defective blocking reader before the future's destructor waits.
    const io::ScopedFd release(::open(selected.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
    fs::remove(selected);
  }
  CHECK(completed == std::future_status::ready);
  CHECK_THROWS_WITH(refused.get(),
                    Catch::Matchers::ContainsSubstring("cannot inspect digest input file"));
}

TEST_CASE("Fixed artifact batches preserve tails ordered lane reuse and callback retirement",
          kPredictionTags) {
  const test::ScopedTempDir root("artifact-inference-lanes");
  auto request = rfdetr::test_support::prediction_image_fixture(root.path(), 3);
  rfdetr::BuildEngineRequest engine;
  engine.onnx_path = request.onnx_path;
  engine.output_path = root / "batch3.engine";
  engine.deployment.batch_size = 3;
  engine.deployment.precision = rfdetr::DeploymentPrecision::Float32;
  rfdetr::build_tensorrt_engine(engine);
  request.lanes = 4;
  request.preset_name = "rf-detr-nano";
  const auto source = request.image_inputs.front();
  request.image_inputs.clear();
  for (int index = 0; index < 7; ++index)
    request.image_inputs.push_back({source.image_path, "image", index + 10});
  const test::ScopedTestStream stream;
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.get()),
                                               true};
  for (const bool tensorrt : {false, true}) {
    request.onnx_path = tensorrt ? std::filesystem::path{} : engine.onnx_path;
    request.tensorrt_path = tensorrt ? engine.output_path : std::filesystem::path{};
    rfdetr::PredictionSession session;
    std::set<std::uintptr_t> first_streams;
    for (int pass = 0; pass < 2; ++pass) {
      std::vector<std::int64_t> delivered;
      std::set<std::uintptr_t> streams;
      unsigned admissions = 0;
      const auto result =
          session.Run(request, command,
                      {
                        .source_pixels = true,
                        .completed =
                            [&](const auto& record, auto pixels, const auto& annotations) {
                              delivered.push_back(record.image_id);
                              streams.insert(pixels.stream);
                              REQUIRE(pixels.rgb8);
                              CHECK(annotations.masks_available);
                            },
                        .admitted =
                            [&](const auto& facts) {
                              ++admissions;
                              CHECK(facts.admitted_capacity == 3);
                              CHECK(facts.effective_batch_per_model == 9);
                            },
                      });
      CHECK(admissions == 1);
      CHECK(result.processed_images == 7);
      CHECK(delivered == std::vector<std::int64_t>{10, 11, 12, 13, 14, 15, 16});
      CHECK(streams.size() == 3);
      if (pass == 0)
        first_streams = streams;
      else
        CHECK(streams == first_streams);
    }
    unsigned callbacks = 0;
    CHECK_THROWS_WITH(session.Run(request, command,
                                  {.completed =
                                       [&](const auto&, auto, const auto&) {
                                         if (++callbacks == 2)
                                           throw std::runtime_error("callback failure");
                                       }}),
                      "callback failure");
    CHECK_FALSE(session.HasUnsafeCustody());
    CHECK(session.Run(request, command).processed_images == 7);
    request.limit_images = 1;
    const auto single = session.Run(request, command);
    CHECK(single.processed_images == 1);
    CHECK(single.execution.admitted_capacity == 1);
    CHECK(single.execution.limitation == rfdetr::ExecutionLimitation::SourceCapacity);
    request.limit_images = 0;
  }
}

static void check_prediction_tail(std::optional<bool> backend) {
  const test::ScopedTempDir root("prediction-compiled-large-batch");
  const data_test::FixtureSpec fixture{.root_dir = root.path().string(),
                                       .width = 8,
                                       .height = 8,
                                       .num_images = 109,
                                       .background_images = 109,
                                       .pixel_evidence = true};
  data_test::create_compiled_fixture(fixture, false);
  rfdetr::PredictRequest request;
  request.compiled_path = data_test::compiled_bin_path(fixture);
  request.onnx_path = root / "rf-detr-nano.onnx";
  write_prediction_model(request.onnx_path, 2, false, {}, 100);
  request.resolution = 8;
  request.precision = rfdetr::ComputePrecision::Float32;
  request.max_dets_per_image = 2;
  request.batch_size = 100;
  request.limit_images = 103;
  request.lanes = 2;
  const auto source = data::CompiledDataset::open(request.compiled_path);
  std::optional<data_test::PhysicalTargets> targets;
  if (backend) {
    targets.emplace(*backend, root.path());
    request.compiled_path = targets->publish(request.compiled_path, root / "physical");
    request.source_transfer = data::SourceTransfer::DmaRequired;
    request.device_id =
        data_test::qualified_dma_pool(data::CompiledDataset::open(request.compiled_path))
            .context()
            .device();
  }
  const test::ScopedTestStream stream(request.device_id);
  rfdetr::PredictionSession session;
  unsigned full = 0, tail = 0, observed_slots = 0;
  const auto observe = observe_prediction_log([&](std::string_view line) {
    if (!line.starts_with("event=compiled.stream.read "))
      return;
    full += line.contains(" images=100 ");
    tail += line.contains(" images=3 ");
    if (line.contains(" slot=0 "))
      observed_slots |= 1;
    if (line.contains(" slot=1 "))
      observed_slots |= 2;
  });
  std::size_t delivered = 0;
  FirstLaneSourceFence source_fence;
  FirstLaneSourceFence::active = &source_fence;
  const auto result =
      session.Run(request, {reinterpret_cast<std::uintptr_t>(stream.get()), true},
                  {
                    .demand =
                        [](std::int64_t index) {
                          return rfdetr::PredictionDemand{.native_pixels = index == 102};
                        },
                    .begin =
                        [&](const auto&) {
                          REQUIRE(source_fence.waits == 1);
                        },  // Initial model binding has settled.
                    .completed =
                        [&](const auto& record, auto pixels, const auto&) {
                          CHECK(record.dataset_index == static_cast<std::int64_t>(delivered++));
                          if (record.dataset_index != 102)
                            return;
                          check_compiled_prediction_pixels(pixels, source, 102);
                        },
                  });
  CHECK(result.processed_images == request.limit_images);
  CHECK(result.source_images == 109);
  CHECK(result.execution.admitted_capacity == 2);
  CHECK(delivered == request.limit_images);
  CHECK(source_fence.waits ==
        1);  // Compiled batches submit forward with stream-scoped source leases.
  CHECK(full == 1);
  CHECK(tail == 1);
  CHECK(observed_slots == 3);
  if (backend) {
    std::stop_source stop;
    delivered = 0;
    const auto cancelled =
        session.Run(request, {reinterpret_cast<std::uintptr_t>(stream.get()), true},
                    {.stop = stop.get_token(),
                     .demand =
                         [&](std::int64_t index) {
                           if (index == 100)
                             stop.request_stop();
                           return rfdetr::PredictionDemand{.native_pixels = true};
                         },
                     .completed =
                         [&](const auto& record, auto, const auto&) {
                           CHECK(record.dataset_index == static_cast<std::int64_t>(delivered++));
                         }});
    CHECK(cancelled.cancelled);
    CHECK(cancelled.processed_images == 100);
    CHECK(delivered == 100);
  }
}

TEST_CASE("Compiled prediction reads a full 100-image batch and the limited tail",
          "[model][rfdetr][prediction][gpu][loader]") {
  check_prediction_tail(std::nullopt);
}

TEST_CASE("Compiled prediction reads a full batch and limited tail on physical storage",
          "[rfdetr][prediction][dma_inputs]") {
  SECTION("authorized file") {
    check_prediction_tail(false);
  }
  SECTION("enrolled raw") {
    check_prediction_tail(true);
  }
}

TEST_CASE(
    "Prediction partial pool construction retires streams when source custody allocation is "
    "refused",
    "[model][rfdetr][prediction][gpu][custody]") {
  const test::ScopedTempDir root("inference-partial-pool");
  auto request = rfdetr::test_support::prediction_image_fixture(root.path());
  request.lanes = 4;
  request.image_inputs.resize(7, request.image_inputs.front());
  const test::ScopedTestStream stream;
  auto retirement = std::make_shared<gpu::TerminalCudaRetirementOwner>(1U);
  {
    rfdetr::PredictionSession session;
    CHECK_THROWS_WITH(session.Run(request, {reinterpret_cast<std::uintptr_t>(stream.get()), true},
                                  {.retirement = retirement}),
                      "terminal CUDA custody reservation refused before resource allocation");
    CHECK_FALSE(session.HasUnsafeCustody());
    CHECK(session.Close() == runtime::kRuntimeSuccess);
    CHECK(retirement->fact().occupancy == 0);
  }
  CHECK(retirement->fact().reservations == 0);
  CHECK(retirement->admission_open());
}

TEST_CASE("Video inference retains copied frames timing and the stopped ordered prefix",
          "[model][rfdetr][prediction][video][gpu]") {
  const test::ScopedTempDir root("video-inference-lanes");
  auto request = rfdetr::test_support::prediction_image_fixture(root.path());
  request.source_kind = rfdetr::PredictSourceKind::VideoFile;
  request.image_inputs.clear();
  request.video_path = root / "frames.y4m";
  request.lanes = 4;
  request.include_masks = false;
  const std::array<unsigned char, 7> luminance{16, 50, 80, 110, 140, 180, 235};
  {
    std::ofstream output(request.video_path, std::ios::binary);
    output << "YUV4MPEG2 W2 H2 F4:1 Ip A1:1 C444\n";
    for (auto value : luminance) {
      output << "FRAME\n";
      for (int pixel = 0; pixel < 4; ++pixel)
        output.put(static_cast<char>(value));
      for (int pixel = 0; pixel < 8; ++pixel)
        output.put(static_cast<char>(128));
    }
  }
  const test::ScopedTestStream stream;
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.get()),
                                               true};
  rfdetr::PredictionSession session;
  std::vector<rfdetr::PredictionPixels> retained;
  std::vector<double> timestamps;
  const auto result =
      session.Run(request, command,
                  {
                    .source_pixels = true,
                    .before_frame =
                        [&](auto timestamp, double fps) {
                          REQUIRE(timestamp);
                          CHECK(fps == 4);
                          timestamps.push_back(*timestamp);
                          return true;
                        },
                    .completed =
                        [&](const auto& record, auto pixels, const auto&) {
                          CHECK(record.dataset_index == static_cast<std::int64_t>(retained.size()));
                          retained.push_back(std::move(pixels));
                        },
                  });
  REQUIRE(result.processed_images == luminance.size());
  REQUIRE(retained.size() == luminance.size());
  for (std::size_t index = 0; index < retained.size(); ++index) {
    REQUIRE(retained[index].custody);
    float pixel = -1;
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(&pixel, retained[index].chw, sizeof(pixel), cudaMemcpyDeviceToHost));
    CHECK(std::abs(pixel - (static_cast<float>(luminance[index]) - 16.F) / 219.F) < .03F);
    CHECK(std::abs(timestamps[index] - .25 * static_cast<double>(index)) < 1e-6);
  }
  std::stop_source stop;
  unsigned attempts = 0, decoded = 0;
  std::vector<std::int64_t> settled;
  const auto stopped =
      session.Run(request, command,
                  {
                    .stop = stop.get_token(),
                    .before_source =
                        [&] {
                          if (++attempts == 3) {
                            stop.request_stop();
                            return false;
                          }
                          return true;
                        },
                    .completed = [&](const auto& record, auto,
                                     const auto&) { settled.push_back(record.dataset_index); },
                    .decoded = [&](auto, auto) { ++decoded; },
                  });
  CHECK(decoded == 2);
  CHECK(stopped.cancelled);
  CHECK(stopped.processed_images == 2);
  CHECK(settled == std::vector<std::int64_t>{0, 1});
  CHECK_FALSE(session.HasUnsafeCustody());
}

TEST_CASE("shared preprocessing normalizes every RGB channel without mutating borrowed pixels",
          kPredictionTags) {
  const auto original = torch::tensor({0.0F, 0.25F, 0.5F, 0.75F, 1.0F, 0.125F});
  const auto source = original.to(torch::kCUDA);
  const auto expected =
      (original.view({3, 2}) - torch::tensor({.485F, .456F, .406F}).view({3, 1})) /
      torch::tensor({.229F, .224F, .225F}).view({3, 1});
  const data::Batch batch{.num_images = 1U, .device_images = source.data_ptr<float>()};
  for (const auto type : {at::kFloat, at::kHalf, at::kBFloat16}) {
    rfdetr::GpuBatchPreprocessor preprocessor(2, 1, 2, 0, type);
    const auto output = preprocessor.run(batch, 2);
    const auto result = output[0].reshape({3, 2}).to(torch::kCPU).to(at::kFloat);
    CHECK(torch::allclose(result, expected, .01, .01));
    CHECK(output[1].to(torch::kCPU).eq(0).all().item<bool>());
    const auto address = output.data_ptr();
    CHECK(address != source.data_ptr());
    CHECK(preprocessor.run(batch).data_ptr() == address);
    CHECK(torch::equal(source.to(torch::kCPU), original));
    auto invalid = batch;
    invalid.num_images = 3;
    CHECK_THROWS_AS(preprocessor.run(invalid), std::invalid_argument);
    invalid.num_images = 0;
    CHECK_THROWS_AS(preprocessor.run(invalid), std::invalid_argument);
    invalid.num_images = 1;
    invalid.device_images = nullptr;
    CHECK_THROWS_AS(preprocessor.run(invalid), std::invalid_argument);
  }
}

TEST_CASE("Compiled profiling preserves half-pixel bilinear BGR samples",
          "[model][rfdetr][prediction][gpu][loader]") {
  const tensor_fixture::GuardedTestStream stream(0);
  const auto rgb = (torch::arange(3 * 7 * 11, torch::kFloat).remainder(97) / 96)
                       .reshape({1, 3, 7, 11})
                       .to(torch::kCUDA);
  const data::CompiledSlice slice{
    .fragments = {reinterpret_cast<const std::uint8_t*>(rgb.data_ptr())},
    .bytes = 3 * 7 * 11 * sizeof(float),
    .row_stride = 11 * sizeof(float),
    .plane_stride = 7 * 11 * sizeof(float)};
  for (const int width : {5, 11, 27}) {
    const int height = width + 2;
    auto output = torch::empty({height, width, 3}, rgb.options().dtype(torch::kUInt8));
    rfdetr::resize_compiled_bgr(slice, output.data_ptr<std::uint8_t>(), width, height,
                                stream.get());
    const auto expected = at::upsample_bilinear2d(rgb, {height, width}, false)
                              .squeeze(0)
                              .flip({0})
                              .permute({1, 2, 0})
                              .mul(255)
                              .round()
                              .clamp(0, 255)
                              .to(torch::kUInt8);
    CHECK(torch::equal(expected, output));
    // The profile reuses one BGR allocation for acquisition and measured frames.
    const auto next = torch::zeros_like(rgb);
    next[0][0].fill_(1.F);
    auto second = slice;
    second.fragments[0] = reinterpret_cast<const std::uint8_t*>(next.data_ptr());
    rfdetr::resize_compiled_bgr(second, output.data_ptr<std::uint8_t>(), width, height,
                                stream.get());
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    const auto red = torch::tensor({0, 0, 255}, output.options()).expand_as(output);
    CHECK(torch::equal(output, red));
  }
}

TEST_CASE("Live preprocessing matches prediction RGB tensors for pitched cropped images",
          kPredictionTags) {
  namespace raster = mmltk::backend::imaging::raster;
  const tensor_fixture::GuardedTestStream stream(0);
  const auto command = reinterpret_cast<std::uintptr_t>(stream.get());
  const std::array<std::array<int, 3>, 8> shapes{{{312, 312, 312},
                                                  {640, 640, 312},
                                                  {853, 479, 312},
                                                  {479, 853, 312},
                                                  {17, 9, 32},
                                                  {1, 7, 32},
                                                  {7, 1, 32},
                                                  {5, 3, 1}}};
  const auto check_format = [](at::ScalarType execution, at::ScalarType storage,
                               raster::PlanarRgbType writer, std::size_t channel_bytes) {
    CAPTURE(execution);
    const auto format = rfdetr::analysis_input_format(execution);
    REQUIRE(format.storage == storage);
    REQUIRE(format.writer == writer);
    REQUIRE(c10::elementSize(format.storage) == channel_bytes);
    return std::tuple{execution, format, channel_bytes};
  };
  const std::array formats{
    check_format(at::kFloat, at::kFloat, raster::PlanarRgbType::Float32, 4),
    check_format(at::kHalf, at::kHalf, raster::PlanarRgbType::Float16, 2),
    check_format(at::kBFloat16, at::kFloat, raster::PlanarRgbType::Float32, 4)};
  for (const auto [width, height, resolution] : shapes) {
    CAPTURE(width, height, resolution);
    const auto pitch = (width + 6) * 3 + 11;
    const auto offset = 2 * pitch + 3 * 3;
    const auto indices = torch::arange((height + 4) * pitch, torch::kInt64);
    const auto host = (indices * 31 + indices.div(7, "floor")).remainder(256).to(at::kByte);
    const auto source = host.to(torch::kCUDA);
    // An independent ATen reference uses the same stretch convention as video prediction.
    // Keep a nonzero crop origin and row padding outside the source image.
    const auto rgb_bytes = host.as_strided({height, width, 3}, {pitch, 3, 1}, offset)
                               .flip({2})
                               .permute({2, 0, 1})
                               .unsqueeze(0);
    const auto rgb = rgb_bytes.to(at::kFloat) / 255.F;
    const auto expected = at::upsample_bilinear2d(rgb, {resolution, resolution}, false);
    auto planar = torch::empty({2, 3, resolution, resolution}, source.options().dtype(at::kFloat));
    REQUIRE(raster::launch_bgr_split_to_planar_float(
                source.data_ptr<std::uint8_t>() + offset, pitch, width, height,
                planar.data_ptr<float>(), resolution, resolution, command) == cudaSuccess);
    REQUIRE(raster::launch_bgr_split_to_planar_float(
                source.data_ptr<std::uint8_t>() + offset + pitch - 3, pitch, width, height,
                planar[1].data_ptr<float>(), resolution, resolution, command) == cudaSuccess);
    const auto actual = planar.narrow(0, 0, 1).cpu();
    CHECK((actual - expected).abs().max().item<float>() < 8.e-5F);
    if (width == resolution && height == resolution)
      CHECK(torch::equal(actual.mul(255.F).round().to(at::kByte), rgb_bytes));
    const auto normalized = (expected - torch::tensor({.485F, .456F, .406F}).view({1, 3, 1, 1})) /
                            torch::tensor({.229F, .224F, .225F}).view({1, 3, 1, 1});
    for (const auto& [execution, format, channel_bytes] : formats) {
      CAPTURE(execution);
      const auto row_bytes = 3U * channel_bytes * resolution * resolution;
      rfdetr::GpuBatchPreprocessor preprocessor(2, resolution, resolution, 0, format.storage);
      auto fused = preprocessor.acquire_output(2, stream.get());
      REQUIRE(fused.nbytes() == 2 * row_bytes);
      const auto sample = [&](std::int64_t origin, const torch::Tensor& destination) {
        REQUIRE(destination.is_contiguous());
        REQUIRE(destination.scalar_type() == format.storage);
        REQUIRE(destination.nbytes() == row_bytes);
        REQUIRE(raster::launch_bgr_to_normalized_planar_rgb(
                    source.data_ptr<std::uint8_t>() + origin, pitch, width, height,
                    destination.data_ptr(), resolution, resolution, format.writer,
                    {rfdetr::kModelRgbMean, rfdetr::kModelRgbStd}, command) == cudaSuccess);
      };
      fused[1].fill_(-8.F);
      sample(offset, fused[0]);
      CHECK(fused[1].eq(-8.F).all().item<bool>());
      sample(offset + pitch - 3, fused[1]);
      const auto captured = fused.cpu();
      CHECK((captured[0].to(at::kFloat) - normalized[0]).abs().max().item<float>() <
            (format.storage == at::kFloat ? 4.e-4F : 3.e-3F));
      preprocessor.record_consumer(stream.get());
      // The preceding two-kernel path is the exact divide/normalize/rounding oracle for both ROIs.
      const auto reference =
          preprocessor.run({.num_images = 2, .device_images = planar.data_ptr<float>()});
      CHECK(reference.data_ptr() == fused.data_ptr());
      CHECK(torch::equal(reference.cpu(), captured));
      preprocessor.record_consumer(stream.get());
      const auto single = preprocessor.acquire_output(1, stream.get());
      CHECK(single.data_ptr() == fused.data_ptr());
      sample(offset + pitch - 3, single);
      CHECK(torch::equal(single[0].cpu(), captured[1]));
      CHECK(torch::equal(fused[1].cpu(), captured[1]));
      preprocessor.record_consumer(stream.get());
      CHECK(preprocessor.batch_capacity() == 2);
      CHECK_THROWS_AS(preprocessor.acquire_output(3, stream.get()), std::invalid_argument);
      // Separate model lanes hold their own input even as subsequent crops are prepared.
      const auto lane =
          torch::empty({1, 3, resolution, resolution}, source.options().dtype(format.storage));
      const auto sibling = torch::empty_like(lane);
      sample(offset, lane);
      sample(offset + pitch - 3, sibling);
      CHECK(torch::equal(lane[0].cpu(), captured[0]));
      CHECK(torch::equal(sibling[0].cpu(), captured[1]));
      if (execution == at::kBFloat16 && resolution == 1 &&
          rfdetr::precision_supported(rfdetr::ComputePrecision::BFloat16,
                                      at::cuda::getDeviceProperties(0)->major)) {
        const auto admitted = rfdetr::resolve_cuda_precision(rfdetr::ComputePrecision::BFloat16, 0);
        REQUIRE(admitted == execution);
        mmltk::backend::ml::cuda::run_with_torch_cuda_scope(
            {.device = 0,
             .stream = command,
             .inference_mode = true,
             .autocast = true,
             .precision = admitted},
            [&] {
              const auto channels = lane.view({1, 3});
              CHECK(torch::mm(channels, channels.t()).scalar_type() == at::kBFloat16);
            });
      }
    }
    CHECK(torch::equal(source.cpu(), host));
  }
}

TEST_CASE("unfinished prediction output preserves the completed file",
          "[model][rfdetr][prediction_json]") {
  const auto output = std::filesystem::temp_directory_path() /
                      ("prediction-cancel-" + std::to_string(::getpid()) + ".json");
  {
    std::ofstream original(output);
    original << "previous";
  }
  rfdetr::PredictRequest request;
  request.output_path = output;
  {
    rfdetr::PredictionJsonWriter writer(request);
    writer.Begin({.artifacts = {.class_layout = rfdetr::unresolved_class_layout(2)}});
    writer.Append({.image_id = 7});
  }
  std::ifstream preserved(output);
  std::string content;
  preserved >> content;
  REQUIRE(content == "previous");
  const auto prefix = output.filename().string() + ".tmp.";
  for (const auto& entry : std::filesystem::directory_iterator(output.parent_path()))
    REQUIRE_FALSE(entry.path().filename().string().starts_with(prefix));
  std::filesystem::remove(output);
}

TEST_CASE("cancelled prediction does not bind an artifact or deliver records",
          "[model][rfdetr][prediction]") {
  rfdetr::PredictRequest request;
  request.source_kind =
      GENERATE(rfdetr::PredictSourceKind::ImageFiles, rfdetr::PredictSourceKind::VideoFile);
  if (request.source_kind == rfdetr::PredictSourceKind::VideoFile)
    request.video_path = "/not-opened.mkv";
  else
    request.image_inputs.push_back({"/not-opened.png", "frame", 9});
  request.weights_path = "/not-opened.pt";
  request.compilation_mode =
      GENERATE(rfdetr::CompilationMode::kNone, rfdetr::CompilationMode::kSelective);
  request.output_path.clear();
  std::stop_source stop;
  stop.request_stop();
  rfdetr::PredictionSession session;
  bool delivered = false;
  const auto result = session.RunResolved(
      request, {}, {.native_handle = 1U, .valid = true},
      {
        .stop = stop.get_token(),
        .media_begin = [](const auto&) { FAIL("stopped prediction exposed media"); },
        .audio = [](const auto&) { FAIL("stopped prediction delivered audio"); },
        .begin = [](const auto&) { FAIL("stopped prediction began execution"); },
        .completed = [&](const auto&, auto, const auto&) { delivered = true; },
      });
  CHECK(result.cancelled);
  CHECK(result.processed_images == 0U);
  CHECK_FALSE(delivered);
}

namespace {
void rename_and_reverse_prediction_outputs(mmltk_onnx::ModelProto& model) {
  auto* graph = model.mutable_graph();
  for (auto& output : *graph->mutable_output()) {
    const auto previous = output.name();
    const auto renamed = "producer_" + previous;
    output.set_name(renamed);
    for (auto& node : *graph->mutable_node()) {
      for (auto& input : *node.mutable_input())
        if (input == previous)
          input = renamed;
      for (auto& result : *node.mutable_output())
        if (result == previous)
          result = renamed;
    }
    for (auto& value : *graph->mutable_value_info())
      if (value.name() == previous)
        value.set_name(renamed);
  }
  auto* outputs = graph->mutable_output();
  for (int index = 0; index < outputs->size() / 2; ++index)
    outputs->SwapElements(index, outputs->size() - index - 1);
}
}  // namespace

TEST_CASE("prediction delivers bounded ordered images masks and receiver-owned pixels",
          kPredictionTags) {
  const test::ScopedTempDir files{"prediction-delivery"};
  const auto& root = files.path();
  write_prediction_model(root / "rf-detr-nano.onnx");
  const auto image = root / "red.ppm";
  {
    std::ofstream file(image, std::ios::binary);
    file << "P6\n2 2\n255\n";
    for (int pixel = 0; pixel < 4; ++pixel) {
      file.put(static_cast<char>(255));
      file.put(0);
      file.put(0);
    }
  }
  const auto unicode_image = root / "帧 café.ppm";
  std::filesystem::copy_file(image, unicode_image);
  const auto cli_output = root / "cli.json";
  const auto cli = test::run_subprocess_capture_output({
    test::mmltk_cli_path(),
    "--log-level=off",
    "rfdetr",
    "predict",
    "--onnx",
    (root / "rf-detr-nano.onnx").string(),
    "--output",
    cli_output.string(),
    "--resolution",
    "8",
    "--precision",
    "Float32",
    "--max-dets-per-image",
    "2",
    "--image",
    image.string(),
    "--image=" + unicode_image.string(),
    "--image",
    (root / "." / "red.ppm").string(),
  });
  INFO(cli.output_text);
  REQUIRE(cli.exit_code == 0);
  std::ifstream cli_file{cli_output};
  const auto cli_json = nlohmann::json::parse(cli_file);
  REQUIRE(cli_json.at("records").size() == 3U);
  const std::array expected_names{image.filename().string(), unicode_image.filename().string(),
                                  image.filename().string()};
  // CLI ordinals are zero-based; prediction retains its established zero-ID fallback.
  const std::array<std::int64_t, 3> expected_ids{1, 1, 2};
  for (std::size_t index = 0U; index < expected_names.size(); ++index) {
    const auto& record = cli_json.at("records").at(index);
    CHECK(record.at("image_id") == expected_ids[index]);
    CHECK(record.at("dataset_index") == index);
    CHECK(record.at("source_name") == expected_names[index]);
  }
  // CLEANUP-IGNORE: The CUDA stream and prediction request are independent owners with scenario-specific lifetimes; the match spans their unrelated setup.
  const test::ScopedTestStream stream_owner(0);
  const auto stream = stream_owner.get();
  rfdetr::PredictRequest request;
  request.source_kind = rfdetr::PredictSourceKind::ImageFiles;
  request.onnx_path = root / "rf-detr-nano.onnx";
  request.output_path = root / "completed.json";
  request.resolution = 8;
  request.precision = rfdetr::ComputePrecision::Float32;
  request.include_masks = true;
  request.max_dets_per_image = 2;
  request.limit_images = 2;
  for (int identity : {21, 22, 23})
    request.image_inputs.push_back({image, "red", identity});
  rfdetr::PredictionSession session;
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream), true};
  std::vector<std::int64_t> identities;
  std::shared_ptr<void> retained_owner;
  const std::uint8_t* retained = nullptr;
  auto observe = [&](const rfdetr::PredictionRecord& record, rfdetr::PredictionPixels pixels,
                     const auto& annotations) {
    identities.push_back(record.image_id);
    REQUIRE(record.detections.size() == 2U);
    CHECK(record.detections[0].class_reference == 0);
    CHECK(record.detections[1].class_reference == 1);
    CHECK(record.detections[0].has_mask);
    CHECK(record.detections[0].mask.area == 4U);
    CHECK(record.detections[1].mask.area == 0U);
    CHECK(annotations.masks.address != 0U);
    CHECK(annotations.masks_available);
    CHECK(annotations.boxes_xyxy.capacity_bytes == 2U * 4 * sizeof(float));
    CHECK(annotations.confidences.capacity_bytes == 2U * sizeof(float));
    CHECK(annotations.class_references.capacity_bytes == 2U * sizeof(std::int32_t));
    CHECK(annotations.class_references.element_type == runtime::AnalysisElementType::Int32);
    CHECK(annotations.keypoints.address == 0U);
    CHECK_FALSE(annotations.keypoints_available);
    CHECK(pixels.width == 2U);
    CHECK(pixels.height == 2U);
    CHECK(pixels.chw == nullptr);
    REQUIRE(pixels.rgb8 != nullptr);
    REQUIRE(pixels.custody);
    if (!retained) {
      retained_owner = pixels.custody;
      retained = pixels.rgb8;
    }
  };
  REQUIRE(session.RunAndWrite(request, command, {.source_pixels = true, .completed = observe})
              .processed_images == 2U);
  REQUIRE(identities == std::vector<std::int64_t>{21, 22});
  REQUIRE(retained != nullptr);
  CHECK(retained[0] == 255U);
  CHECK(retained[1] == 0U);
  std::ifstream completed(request.output_path);
  const auto original = nlohmann::json::parse(completed);
  REQUIRE(original.at("records").size() == 2U);
  CHECK(original.at("records").at(0).at("detections").at(0).at("label") == "0");
  const auto staged = [&] {
    return std::ranges::any_of(std::filesystem::directory_iterator(root), [&](const auto& entry) {
      return entry.path().filename().string().starts_with("completed.json.tmp.");
    });
  };
  bool began = false;
  const auto refuse = [&] {
    static_cast<void>(session.RunAndWrite(request, command,
                                          {.begin =
                                               [&](const auto&) {
                                                 CHECK(staged());
                                                 began = true;
                                               },
                                           .completed =
                                               [&](const auto& record, auto, const auto&) {
                                                 REQUIRE(began);
                                                 REQUIRE(record.image_id == 21);
                                                 CHECK(staged());
                                                 throw std::runtime_error(
                                                     "receiver declined delivery");
                                               }}));
  };
  CHECK_THROWS_WITH(refuse(), "receiver declined delivery");
  CHECK_FALSE(staged());
  std::ifstream after_refusal(request.output_path);
  CHECK(nlohmann::json::parse(after_refusal) == original);
  identities.clear();
  std::stop_source stop;
  CHECK(session
            .RunAndWrite(request, command,
                         {.stop = stop.get_token(),
                          .source_pixels = true,
                          .completed =
                              [&](const auto& record, auto source, const auto& annotations) {
                                observe(record, source, annotations);
                                stop.request_stop();
                              }})
            .processed_images == 1U);
  CHECK(identities == std::vector<std::int64_t>{21});
  std::ifstream preserved(request.output_path);
  CHECK(nlohmann::json::parse(preserved) == original);
  const auto already_stopped = session.RunAndWrite(
      request, command,
      {.stop = stop.get_token(),
       .begin = [](const auto&) { FAIL("cancelled prediction began execution"); },
       .completed = [](const auto&, auto,
                       const auto&) { FAIL("cancelled prediction delivered a record"); },
       .progress = [](auto, auto) { FAIL("cancelled prediction advanced progress"); }});
  CHECK(already_stopped.cancelled);
  CHECK(already_stopped.processed_images == 0U);
  std::ifstream still_preserved(request.output_path);
  CHECK(nlohmann::json::parse(still_preserved) == original);
  request.include_masks = false;
  request.limit_images = 1;
  const auto without_masks = session.Run(
      request, command, {.completed = [](const auto& record, auto source, const auto& annotations) {
        REQUIRE_FALSE(record.detections.empty());
        CHECK_FALSE(record.detections.front().has_mask);
        CHECK(annotations.count.value() == 0U);
        CHECK(annotations.boxes_xyxy.address == 0U);
        CHECK(annotations.class_references.address == 0U);
        CHECK(annotations.confidences.address == 0U);
        CHECK(annotations.masks.address == 0U);
        CHECK(source.chw == nullptr);
      }});
  CHECK(without_masks.processed_images == 1U);
  CHECK_FALSE(without_masks.cancelled);
  const auto report_path = request.output_path;
  request.output_path.clear();  // Direct delivery has no JSON destination.
  request.limit_images = 3U;
  std::size_t selected_count = 0U;
  const auto selective =
      session.Run(request, command,
                  {
                    .demand =
                        [](std::int64_t index) {
                          return rfdetr::PredictionDemand{.source_pixels = index == 1,
                                                          .encoded_masks = index == 1,
                                                          .preview_masks = index == 1};
                        },
                    .completed =
                        [&](const auto& record, auto pixels, const auto& annotations) {
                          const bool selected = record.dataset_index == 1;
                          CHECK(record.detections.front().has_mask == selected);
                          CHECK((pixels.rgb8 != nullptr) == selected);
                          CHECK(annotations.masks_available == selected);
                          selected_count += selected ? 1U : 0U;
                        },
                  });
  CHECK(selective.processed_images == 3U);
  CHECK(selected_count == 1U);
  for (const bool encoded : {false, true})
    for (const bool gpu_masks : {false, true}) {
      request.limit_images = 1U;
      const auto mode = session.Run(
          request, command,
          {
            .demand =
                [=](auto) {
                  return rfdetr::PredictionDemand{
                    .source_pixels = true, .encoded_masks = encoded, .preview_masks = gpu_masks};
                },
            .completed =
                [&](const auto& record, auto pixels, const auto& annotations) {
                  REQUIRE(pixels.rgb8);
                  REQUIRE_FALSE(record.detections.empty());
                  CHECK(record.detections.front().has_mask == encoded);
                  CHECK(record.detections.front().mask.runs.empty() == !encoded);
                  CHECK(annotations.masks_available == gpu_masks);
                  CHECK((annotations.masks.address != 0U) == gpu_masks);
                },
          });
      CHECK(mode.processed_images == 1U);
    }
  request.limit_images = 1U;
  std::size_t preview_refusals = 0U;
  request.output_path = report_path;
  const auto preview_limited =
      session.RunAndWrite(request, command,
                          {
                            .source_pixels = true,
                            .maximum_pixel_width = 1U,
                            .maximum_pixel_height = 1U,
                            .completed =
                                [&](const auto& record, auto source, const auto&) {
                                  CHECK(source.chw == nullptr);
                                  CHECK(record.detections.size() == 2U);
                                  ++preview_refusals;
                                },
                          });
  CHECK(preview_refusals == 1U);
  CHECK(preview_limited.processed_images == 1U);
  CHECK_FALSE(preview_limited.cancelled);
  std::ifstream semantic_output(request.output_path);
  CHECK(nlohmann::json::parse(semantic_output).at("records").size() == 1U);
  const auto oversized = root / "oversized.ppm";
  {
    std::ofstream file(oversized, std::ios::binary);
    file << "P6\n3 2\n255\n";
    for (int byte = 0; byte < 18; ++byte)
      file.put(0);
  }
  request.limit_images = 0U;
  for (bool reverse : {false, true}) {
    request.image_inputs = {{image, "small", 11}, {oversized, "large", 12}};
    if (reverse)
      std::reverse(request.image_inputs.begin(), request.image_inputs.end());
    std::vector<std::int64_t> delivered;
    const auto mixed =
        session.RunAndWrite(request, command,
                            {.source_pixels = true,
                             .maximum_pixel_width = 2U,
                             .maximum_pixel_height = 2U,
                             .completed = [&](const auto& record, auto current, const auto&) {
                               delivered.push_back(record.image_id);
                               if (record.image_id == 11) {
                                 REQUIRE(current.rgb8);
                                 CHECK(current.rgb8[0] == 255U);
                                 CHECK(current.width == 2U);
                               } else {
                                 CHECK(current.chw == nullptr);
                                 CHECK(current.rgb8 == nullptr);
                                 CHECK(current.width == 0U);
                                 CHECK_FALSE(current.preview_failure.empty());
                               }
                             }});
    CHECK(mixed.processed_images == 2U);
    CHECK(delivered ==
          (reverse ? std::vector<std::int64_t>{12, 11} : std::vector<std::int64_t>{11, 12}));
  }
  request.include_masks = true;
  request.threshold = 0.9999F;
  const auto mask_only_images =
      session
          .Run(request, command,
               {.completed =
                    [](const auto& record, auto, const auto& annotations) {
                      CHECK(record.detections.size() == 1U);
                      CHECK(annotations.count.value() == 0U);
                      CHECK(annotations.boxes_xyxy.address == 0U);
                      CHECK(record.detections.front().class_reference == 0);
                      CHECK(record.detections.front().has_mask);
                      CHECK(record.detections.front().mask.area > 0U);
                    }})
          .processed_images;
  CHECK(mask_only_images == 2U);
  const auto preview_images =
      session
          .Run(request, command,
               {.source_pixels = true,
                .completed =
                    [&](const auto& record, auto pixels, const auto& annotations) {
                      REQUIRE(record.detections.size() == 1U);
                      CHECK(annotations.count.value() == 1U);
                      REQUIRE(annotations.class_references.address != 0U);
                      REQUIRE(pixels.custody);
                      std::int32_t category = -1;
                      MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(
                          &category,
                          reinterpret_cast<const void*>(annotations.class_references.address),
                          sizeof(category), cudaMemcpyDeviceToHost, stream));
                      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
                      CHECK(category == record.detections.front().class_reference);
                    }})
          .processed_images;
  CHECK(preview_images == 2U);
  CHECK_FALSE(session.HasUnsafeCustody());
  // CLEANUP-IGNORE: An empty two-slot layout is an explicit shared input to distinct delivery and mask-demand cases, which retain separate artifact lifetimes.
  auto empty_layout = rfdetr::native_training_class_layout(class_data::ClassCatalog{});
  empty_layout.slots.resize(2, {rfdetr::ClassSlotRole::Unused, {}});
  auto empty_request = request;
  empty_request.onnx_path = root / "empty.onnx";
  empty_request.preset_name = "rf-detr-nano";
  write_prediction_model(empty_request.onnx_path, 2, true, empty_layout);
  std::size_t empty_deliveries = 0;
  const auto empty_result =
      session.Run(empty_request, command,
                  {.source_pixels = true,
                   .completed = [&](const auto& record, auto pixels, const auto& annotations) {
                     ++empty_deliveries;
                     CHECK(record.detections.empty());
                     REQUIRE(pixels.rgb8);
                     REQUIRE(pixels.custody);
                     CHECK(annotations.value_capacity == 0);
                     CHECK(annotations.count.value() == 0);
                     CHECK(annotations.count.device_view() == nullptr);
                     CHECK(annotations.count.empty());
                     CHECK(annotations.boxes_xyxy.capacity_bytes == 0);
                     CHECK(annotations.class_references.capacity_bytes == 0);
                     CHECK(annotations.confidences.capacity_bytes == 0);
                     CHECK(annotations.masks.address == 0);
                     CHECK_FALSE(annotations.masks_available);
                     REQUIRE(annotations.class_catalog);
                     CHECK(annotations.class_catalog->empty());
                   }});
  CHECK(empty_result.processed_images == 2);
  CHECK(empty_deliveries == 2);
  CHECK_FALSE(empty_result.cancelled);
  // Every source gets one demand decision and one semantic delivery. Only the
  // selected oversized record bypasses the small preview extent, independently
  // of encoded semantic masks and GPU planes, including an empty model output.
  for (const bool empty : {false, true})
    for (const bool reverse : {false, true})
      for (const bool encoded : {false, true})
        for (const bool gpu_masks : {false, true}) {
          auto mixed_request = empty ? empty_request : request;
          mixed_request.include_masks = false;
          mixed_request.threshold = 0.0F;
          mixed_request.output_path.clear();
          mixed_request.image_inputs = {
            {image, "bounded", 11}, {oversized, "refused", 12}, {oversized, "saved", 13}};
          if (reverse)
            std::reverse(mixed_request.image_inputs.begin(), mixed_request.image_inputs.end());
          std::vector<std::int64_t> decisions, records;
          const auto mixed = session.Run(
              mixed_request, command,
              {.source_pixels = true,
               .encoded_masks = false,
               .demand =
                   [&](std::int64_t index) {
                     decisions.push_back(index);
                     return rfdetr::PredictionDemand{
                       .native_pixels = mixed_request.image_inputs[index].image_id == 13,
                       .encoded_masks = encoded,
                       .preview_masks = gpu_masks};
                   },
               .maximum_pixel_width = 2U,
               .maximum_pixel_height = 2U,
               .completed =
                   [&](const auto& record, auto pixels, const auto& annotations) {
                     records.push_back(record.image_id);
                     const bool admitted = record.image_id != 12;
                     CHECK((pixels.rgb8 != nullptr) == admitted);
                     CHECK(pixels.preview_failure.empty() == admitted);
                     CHECK(annotations.masks_available == (admitted && gpu_masks && !empty));
                     CHECK((annotations.masks.address != 0U) == (admitted && gpu_masks && !empty));
                     CHECK(record.detections.empty() == empty);
                     for (const auto& detection : record.detections)
                       CHECK(detection.has_mask == encoded);
                     if (admitted) {
                       CHECK(pixels.width == (record.image_id == 11 ? 2U : 3U));
                       CHECK(pixels.height == 2U);
                       REQUIRE(pixels.custody);
                     } else {
                       CHECK_FALSE(pixels.custody);
                       CHECK(annotations.boxes_xyxy.address == 0U);
                     }
                   }});
          CHECK(mixed.processed_images == 3U);
          CHECK_FALSE(mixed.cancelled);
          CHECK(decisions == std::vector<std::int64_t>{0, 1, 2});
          CHECK(records == (reverse ? std::vector<std::int64_t>{13, 12, 11}
                                    : std::vector<std::int64_t>{11, 12, 13}));
        }
  rfdetr::PredictionSession context_poisoned;
  CHECK_THROWS_AS(
      context_poisoned.Run(request, command,
                           {.completed = [](const auto&, auto,
                                            const auto&) { throw gpu::CudaContextFailure(true); }}),
      runtime::CudaOperationError);
  CHECK(context_poisoned.HasUnsafeCustody());
  const auto check_rebind_refused = [&](auto& refused_session) {
    bool rebound = false;
    CHECK_THROWS_AS(
        refused_session.Run(request, command, {.begin = [&](const auto&) { rebound = true; }}),
        runtime::CudaOperationError);
    CHECK_FALSE(rebound);
  };
  check_rebind_refused(context_poisoned);
  rfdetr::PredictionSession poisoned;
  CHECK_FALSE(poisoned.HasUnsafeCustody());
  std::ifstream prior_file(request.output_path);
  const auto prior = nlohmann::json::parse(prior_file);
  CHECK_THROWS_AS(poisoned.RunAndWrite(request, command,
                                       {.completed =
                                            [](const auto&, auto, const auto&) {
                                              throw runtime::CudaOperationError{
                                                cudaErrorUnknown,
                                                "unobservable source transaction"};
                                            }}),
                  runtime::CudaOperationError);
  std::ifstream after_failure(request.output_path);
  CHECK(nlohmann::json::parse(after_failure) == prior);
  check_rebind_refused(poisoned);
  CHECK(poisoned.HasUnsafeCustody());
  CHECK(poisoned.Close() != runtime::kRuntimeSuccess);
  CHECK(poisoned.HasUnsafeCustody());
  check_delivery_retirement<rfdetr::PredictionSession>(
      [&](auto& active, const auto& authority, auto on_completed) {
        active.Run(request, command,
                   {.source_pixels = true,
                    .completed = [&](const auto&, auto pixels,
                                     const auto&) { on_completed(std::move(pixels)); },
                    .retirement = authority});
      },
      "prediction session has unobservable CUDA custody");
}

TEST_CASE("prediction output commit reports a destination failure and removes temporary data",
          "[model][rfdetr][prediction_json]") {
  const auto root = std::filesystem::temp_directory_path() /
                    ("prediction-output-failure-" + std::to_string(::getpid()));
  std::filesystem::create_directories(root / "destination");
  const test::ScopedTestCleanup files{[&] { std::filesystem::remove_all(root); }};
  rfdetr::PredictRequest request;
  request.output_path = root / "destination";
  {
    rfdetr::PredictionJsonWriter writer(request);
    writer.Begin({.artifacts = {.class_layout = rfdetr::unresolved_class_layout(2)}});
    CHECK_THROWS_AS(writer.Complete(), std::filesystem::filesystem_error);
  }
  CHECK(std::filesystem::is_directory(request.output_path));
  for (const auto& entry : std::filesystem::directory_iterator(root))
    CHECK(entry.path() == request.output_path);
}

TEST_CASE("prediction candidate and mask capacities are checked before allocation",
          "[model][rfdetr][prediction]") {
  using rfdetr::PredictionCapacity;
  CHECK_THROWS_AS(PredictionCapacity::Resolve(0, 1, 2, 3, 2, 2, false), std::invalid_argument);
  CHECK(PredictionCapacity::Resolve(rfdetr::kMaximumPredictionCandidates, 1, 2, 3, 2, 2, true)
            .candidates == 6U);
  CHECK(PredictionCapacity::Resolve(9, 2, 2, 3, 2, 2, true, 1).candidates == 6U);
  const auto empty = PredictionCapacity::Resolve(0, 2, 2, 3, 2, 2, true, 0);
  CHECK(empty.candidates == 0U);
  CHECK(empty.mask_bytes == 0U);
  auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog{});
  layout.slots.assign(4096, {rfdetr::ClassSlotRole::Unused, std::nullopt});
  const rfdetr::ResolvedClassLayout unused(std::move(layout));
  const auto unranked = PredictionCapacity::Analysis(70'000'000, 17'000, unused.output_width(), 64,
                                                     unused.eligible_count(), {});
  CHECK(unranked.candidates == 0);
  CHECK_THROWS_AS(
      PredictionCapacity::Analysis(70'000'000, 17'000, unused.output_width(), 64, 1, {}),
      std::invalid_argument);
  CHECK_THROWS_AS(PredictionCapacity::Resolve(9, 2, 2, 3, 2, 2, true, 4), std::invalid_argument);
  CHECK_THROWS_AS(
      PredictionCapacity::Resolve(rfdetr::kMaximumPredictionCandidates + 1U, 1, 2, 3, 2, 2, false),
      std::invalid_argument);
  CHECK_THROWS_AS(PredictionCapacity::Resolve(1, 1, 2, 3, 65536, 65536, true),
                  std::invalid_argument);
  CHECK(PredictionCapacity::Resolve(1000, 1, 1000, 3, 4096, 4096, true).mask_bytes ==
        4096U * 4096U);
  const auto full_hd = PredictionCapacity::Resolve(500, 1, 300, 80, 1920, 1080, true);
  CHECK(full_hd.candidates == 500U);
  CHECK(full_hd.mask_bytes == 1920U * 1080U * sizeof(std::uint8_t));
  CHECK(rfdetr::checked_prediction_extent(500U, full_hd.mask_bytes,
                                          rfdetr::kMaximumPredictionTensorBytes) == 1036800000U);
  CHECK(rfdetr::checked_prediction_extent(1U, rfdetr::kMaximumPredictionTensorBytes,
                                          rfdetr::kMaximumPredictionTensorBytes) ==
        rfdetr::kMaximumPredictionTensorBytes);
  CHECK_THROWS_AS(rfdetr::checked_prediction_extent(1U, rfdetr::kMaximumPredictionTensorBytes + 1U,
                                                    rfdetr::kMaximumPredictionTensorBytes),
                  std::invalid_argument);
  rfdetr::EncodedMask encoded;
  rfdetr::encode_mask_values_into(1U, 4U, encoded, [](auto pixel) { return pixel % 2U == 0U; }, 2U);
  CHECK(encoded.runs.size() == 2U);
  CHECK_THROWS_AS(rfdetr::encode_mask_values_into(
                      1U, 6U, encoded, [](auto pixel) { return pixel % 2U == 0U; }, 2U),
                  std::invalid_argument);
  CHECK_THROWS_AS(
      PredictionCapacity::Resolve(1, std::numeric_limits<std::size_t>::max(), 2, 3, 2, 2, false),
      std::invalid_argument);
  rfdetr::EncodedMask mask;
  CHECK_THROWS_AS(rfdetr::encode_mask_values_into(65536, 65536, mask, [](auto) { return false; }),
                  std::invalid_argument);
}

TEST_CASE("validation timing counts accepted executions independently of planned images",
          "[inference]") {
  using mmltk::testsupport::parse_profile_options;
  using rfdetr::test_support::kInferenceProfileOptions;
  const auto defaults = parse_profile_options(
      std::array{"--compiled-path", "images.bin", "--checkpoint-path", "base.pt"},
      kInferenceProfileOptions);
  REQUIRE(defaults);
  CHECK(defaults->workers == 0);
  CHECK(defaults->warmup_runs == 0);
  CHECK(defaults->repetitions == 1);
  CHECK(defaults->batch_size == 1);
  CHECK(defaults->transfer == "Auto");
  CHECK(defaults->native_precision == "Float16");
  CHECK(defaults->source_width == 640);
  CHECK(defaults->source_height == 640);
  const auto matched = parse_profile_options(
      std::array{"--compiled-path", "images.bin", "--checkpoint-path", "base.pt",
                 "--native-precision", "BFloat16", "--model-frames", "3", "--analysis-crops", "3",
                 "--batch-size", "3"},
      kInferenceProfileOptions);
  REQUIRE(matched);
  CHECK(matched->analysis_crops == 3);
  CHECK(matched->batch_size == 3);
  CHECK(matched->native_precision == "BFloat16");
  const auto selected = parse_profile_options(
      std::array{"--compiled-path",  "images.bin", "--onnx-path",        "model.onnx",
                 "--save-engine",    "out.engine", "--source-transfer",  "H2d",
                 "--preset",         "nano",       "--selection-method", "Bounded",
                 "--model-frames",   "3",          "--analysis-crops",   "3",
                 "--model-inflight", "2",          "--source-size",      "420",
                 "--source-height",  "240",        "--report-path",      "--"},
      kInferenceProfileOptions);
  REQUIRE(selected);
  CHECK(selected->save_engine_path == "out.engine");
  CHECK(selected->transfer == "H2d");
  CHECK(selected->preset_name == "nano");
  CHECK(selected->method == rfdetr::PostprocessSelectionMethod::Bounded);
  CHECK(selected->model_frames == 3);
  CHECK(selected->model_inflight == 2);
  CHECK(selected->source_width == 420);
  CHECK(selected->source_height == 240);
  CHECK(selected->report_path == "--");
  CHECK_FALSE(parse_profile_options(std::array{"--help"}, kInferenceProfileOptions));
  CHECK_FALSE(
      parse_profile_options(std::array{"--save-engine-path", "file"}, kInferenceProfileOptions));
  CHECK_THROWS_WITH(
      parse_profile_options(std::array{"--workers", "999999999999"}, kInferenceProfileOptions),
      "invalid integer for --workers: 999999999999");
  CHECK_THROWS_WITH(
      parse_profile_options(
          std::array{"--compiled-path", "images.bin", "--engine-path", "a", "--onnx-path", "b"},
          kInferenceProfileOptions),
      "RF-DETR profile runner requires a compiled dataset and exactly one model artifact");
  CHECK_THROWS_WITH(
      parse_profile_options(std::array{"--compiled-path", "images.bin", "--engine-path", "a",
                                       "--model-frames", "1", "--analysis-frames", "1"},
                            kInferenceProfileOptions),
      "select one latency scope");
  using namespace mmltk::backend::models::rfdetr;
  ValidationRunResult result;
  result.images = 100U;
  result.FinalizeTiming();
  CHECK(result.processed_images == 0U);
  CHECK(result.total_timing->img_per_s == 0.0);
  result.backends["onnx"].timing = {.seconds = 2.0, .images = 7U};
  result.cancelled = true;
  result.FinalizeTiming();
  CHECK(result.images == 100U);
  CHECK(result.processed_images == 7U);
  CHECK(result.total_timing->img_per_s == 3.5);
  result.backends["tensorrt"].timing = {.seconds = 1.0, .images = 5U};
  result.FinalizeTiming();
  CHECK(result.total_timing->images == 12U);
  CHECK(result.total_timing->img_per_s == 4.0);
  CHECK(result.backends.at("onnx").timing.images == 7U);
}

TEST_CASE("full HD prediction materializes masks only for threshold survivors", kPredictionTags) {
  const test::ScopedTempDir files{"prediction-hd"};
  const auto& root = files.path();
  const auto image = root / "frame.ppm";
  {
    std::ofstream file(image, std::ios::binary);
    file << "P6\n1920 1080\n255\n";
    const std::vector<char> rgb(1920U * 1080U * 3U);
    file.write(rgb.data(), rgb.size());
  }
  write_prediction_model(root / "model.onnx", 300);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const tensor_fixture::GuardedTestStream stream_scope{-1, GENERATE(false, true)};
  const auto stream = stream_scope.get();
  rfdetr::PredictRequest request;
  request.source_kind = rfdetr::PredictSourceKind::ImageFiles;
  request.image_inputs = {{image, "full HD", 42}};
  request.onnx_path = root / "model.onnx";
  request.preset_name = "rf-detr-nano";
  request.output_path = root / "result.json";
  request.resolution = 8;
  request.precision = rfdetr::ComputePrecision::Float32;
  request.max_dets_per_image = 500;
  request.threshold = .5F;
  rfdetr::PredictionSession session;
  const auto result = session.RunAndWrite(
      request, {reinterpret_cast<std::uintptr_t>(stream), true},
      {.completed = [](const auto& record, auto pixels, const auto& annotations) {
        REQUIRE(record.detections.size() == 2U);
        CHECK(record.detections[0].class_reference == 0);
        CHECK(record.detections[1].class_reference == 1);
        CHECK(record.detections[0].mask.area == 1920U * 1080U);
        CHECK(record.detections[1].mask.area == 0U);
        CHECK(record.detections[0].mask.runs ==
              std::vector<std::pair<std::uint32_t, std::uint32_t>>{{0U, 1920U * 1080U}});
        CHECK(record.detections[1].mask.runs.empty());
        CHECK(annotations.count.value() == 0U);
        CHECK(annotations.boxes_xyxy.address == 0U);
        CHECK(annotations.class_references.address == 0U);
        CHECK(annotations.confidences.address == 0U);
        CHECK(annotations.masks.address == 0U);
        CHECK(pixels.rgb8 == nullptr);
      }});
  CHECK(result.processed_images == 1U);
  std::ifstream output(request.output_path);
  const auto original = nlohmann::json::parse(output);
  CHECK(original.at("records").at(0).at("detections").at(0).at("mask_rle") == "0:2073600");
  CHECK(original.at("records").at(0).at("detections").at(1).at("mask_rle") == "");
  request.include_masks = false;
  for (const bool encoded : {false, true}) {
    std::shared_ptr<void> custody;
    const auto mode = session.Run(
        request, {reinterpret_cast<std::uintptr_t>(stream), true},
        {.demand =
             [=](auto) {
               return rfdetr::PredictionDemand{
                 .source_pixels = true, .encoded_masks = encoded, .preview_masks = true};
             },
         .completed =
             [&](const auto& record, auto pixels, const auto& annotations) {
               REQUIRE(record.detections.size() == 2U);
               CHECK(record.detections[0].has_mask == encoded);
               CHECK(record.detections[1].has_mask == encoded);
               REQUIRE(pixels.rgb8);
               REQUIRE(pixels.custody);
               custody = pixels.custody;
               REQUIRE(annotations.masks_available);
               REQUIRE(annotations.masks.address != 0U);
               std::array<std::uint8_t, 2U> samples{};
               const auto* masks = reinterpret_cast<const std::uint8_t*>(annotations.masks.address);
               const auto delivery_stream = reinterpret_cast<cudaStream_t>(pixels.stream);
               MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(samples.data(), masks, 1U, cudaMemcpyDeviceToHost,
                                                  delivery_stream));
               MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(samples.data() + 1U, masks + 1920U * 1080U, 1U,
                                                  cudaMemcpyDeviceToHost, delivery_stream));
               MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(delivery_stream));
               CHECK(samples == std::array<std::uint8_t, 2U>{1U, 0U});
             }});
    CHECK(mode.processed_images == 1U);
    REQUIRE(custody);
  }
  request.include_masks = true;
  request.image_inputs.push_back({image, "second", 43});
  std::stop_source stop;
  const auto cancelled = session.RunAndWrite(
      request, {reinterpret_cast<std::uintptr_t>(stream), true},
      {.stop = stop.get_token(), .completed = [&](const auto& record, auto, const auto&) {
         CHECK(record.image_id == 42);
         REQUIRE(record.detections.size() == 2U);
         CHECK(record.detections[0].mask.area == 1920U * 1080U);
         stop.request_stop();
       }});
  CHECK(cancelled.cancelled);
  CHECK(cancelled.processed_images == 1U);
  std::ifstream preserved(request.output_path);
  CHECK(nlohmann::json::parse(preserved) == original);
  request.threshold = 1.0F;
  const auto empty = session.Run(request, {reinterpret_cast<std::uintptr_t>(stream), true},
                                 {.completed = [](const auto& record, auto, const auto&) {
                                   CHECK(record.detections.empty());
                                 }});
  CHECK(empty.processed_images == 2U);
  CHECK_FALSE(session.HasUnsafeCustody());
  CHECK(session.Close() == runtime::kRuntimeSuccess);
}

TEST_CASE(
    "prediction close releases batch counts and readbacks while borrowed tensor views retain late "
    "custody",
    kPredictionTags) {
  const int failure = GENERATE(0, 1, 2, 3, 4);
  const test::ScopedTempDir root("prediction-complete-close");
  auto request = rfdetr::test_support::prediction_image_fixture(root.path());
  request.lanes = GENERATE(1, 4);
  if (request.lanes > 1)
    request.image_inputs.resize(7, request.image_inputs.front());
  const tensor_fixture::GuardedTestStream stream_scope;
  gpu::test_support::PinnedHostFault fault(
      {.unregister_call =
           failure ? std::optional<unsigned>{failure == 4 ? 0U : static_cast<unsigned>(failure)}
                   : std::nullopt,
       .restore = failure == 3});
  auto retirement = std::make_shared<gpu::TerminalCudaRetirementOwner>(20U);
  const auto operations = fault.operations();
  rfdetr::PredictionSession session;
  std::shared_ptr<void> borrowed;
  const rfdetr::PredictionDelivery delivery{
    .source_pixels = true,
    .completed =
        [&](const auto&, auto pixels, const auto&) {
          if (failure == 4)
            borrowed = pixels.custody;
        },
    .retirement = retirement,
    .registered_host_operations = operations,
  };
  const runtime::BorrowedCommandStream stream{reinterpret_cast<std::uintptr_t>(stream_scope.get()),
                                              true};
  CHECK(session.Run(request, stream, delivery).processed_images == request.image_inputs.size());
  if (failure != 4) {
    // Ordinary same-artifact reuse retains all active high-water buffers.
    const auto reservations = retirement->fact().reservations;
    CHECK(session.Run(request, stream, delivery).processed_images == request.image_inputs.size());
    CHECK(retirement->fact().reservations == reservations);
  }
  fault.Arm(failure != 4);
  const auto status = session.Close();
  if (failure == 0 || failure == 4) {
    CHECK(status == runtime::kRuntimeSuccess);
    CHECK_FALSE(session.HasUnsafeCustody());
    CHECK(session.Close() == runtime::kRuntimeSuccess);
    if (failure == 4) {
      REQUIRE(borrowed);
      fault.Arm();
      borrowed.reset();
      CHECK(session.HasUnsafeCustody());
    }
  } else {
    CHECK(status != runtime::kRuntimeSuccess);
    CHECK(session.HasUnsafeCustody());
    const auto calls = fault.unregisters();
    CHECK(session.Close() != runtime::kRuntimeSuccess);
    CHECK(fault.unregisters() == calls);
  }
  CHECK(retirement->admission_open() == (failure == 0));
  if (failure != 0)
    CHECK_THROWS(session.Run(request, stream, delivery));
}

TEST_CASE("prediction exceptional close reports failed lane settlement",
          "[model][rfdetr][prediction][gpu][custody]") {
  const test::ScopedTempDir root("prediction-exceptional-close");
  const auto request = rfdetr::test_support::prediction_image_fixture(root.path());
  const tensor_fixture::GuardedTestStream stream;
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.get()),
                                               true};
  static thread_local bool reject_unregister = false;
  const test::ScopedTestCleanup clear{[] { reject_unregister = false; }};
  gpu::PinnedHostBuffer::Operations operations;
  operations.unregister = [](void*, void* address) {
    return reject_unregister ? CUDA_ERROR_INVALID_HANDLE : cuMemHostUnregister(address);
  };
  auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(16);
  rfdetr::PredictionSession session;
  constexpr auto status = cudaErrorInvalidResourceHandle;
  check_cuda_operation(
      [&] {
        session.Run(request, command,
                    {.source_pixels = true,
                     .completed =
                         [&](const auto&, auto, const auto&) {
                           reject_unregister = true;
                           // Even an identical status is a different cause when unregister fails for the first time in Close.
                           throw runtime::CudaOperationError{status, "delivery callback"};
                         },
                     .retirement = authority,
                     .registered_host_operations = operations});
      },
      status, "prediction exceptional retirement");
  CHECK(authority->fact().first_failure == status);
  CHECK(session.HasUnsafeCustody());
  CHECK(session.Close() == status);
  CHECK(session.Close() == status);
}

TEST_CASE("Prediction reuse distinguishes stale named inputs, cancellation and contract errors",
          "[model][rfdetr][prediction]") {
  using Evidence = rfdetr::ArtifactEvidence;
  const auto check = GENERATE(Evidence::Verification::Locked, Evidence::Verification::NamedSources);
  Evidence evidence;
  CHECK(evidence.SourcesMatch({}, check));
  evidence.verify_sources = [](std::stop_token) {
    throw std::runtime_error("stale sidecar");
  };
  CHECK_FALSE(evidence.SourcesMatch({}, check));
  evidence.verify_sources = [](std::stop_token) {
    throw rfdetr::ArtifactPublicationCancelled{};
  };
  CHECK_THROWS_AS(evidence.SourcesMatch({}, check), rfdetr::ArtifactPublicationCancelled);
  evidence.verify_sources = [](std::stop_token) {
    throw std::invalid_argument("unexpected layout");
  };
  CHECK_THROWS_AS(evidence.SourcesMatch({}, check), std::invalid_argument);
}

TEST_CASE(
    "RF artifact startup cancellation keeps its pre-runtime stage and existing cancellation "
    "contract",
    "[model][rfdetr][runtime][cancellation]") {
  std::stop_source stop;
  stop.request_stop();
  rfdetr::RfdetrRuntimeBackendOptions options;
  options.lane.stop = stop.get_token();
  // The first check runs before artifact IO, lane creation or CUDA allocation.
  CHECK_THROWS_AS(rfdetr::make_rfdetr_runtime_backend(options),
                  rfdetr::RfdetrArtifactAdmissionCancelled);
  CHECK_THROWS_AS(rfdetr::make_rfdetr_runtime_backend(options),
                  rfdetr::ArtifactPublicationCancelled);
}

TEST_CASE("RF cancellation after admitted runtime construction is not a pre-runtime refusal",
          "[model][rfdetr][runtime][cancellation][gpu]") {
  const test::ScopedTempDir root{"runtime-cancel-stage"};
  const auto model = root / "rf-detr-nano.onnx";
  write_prediction_model(model);
  const test::ScopedTestStream stream(0);
  std::stop_source stop;
  bool published = false, cancelled = false;
  rfdetr::RfdetrRuntimeBackendOptions options;
  options.artifacts.onnx_path = model;
  options.backend = rfdetr::InferenceArtifactKind::TensorRt;
  options.lane.command_stream = {reinterpret_cast<std::uintptr_t>(stream.get()), true};
  options.lane.static_resolution = 8;
  options.lane.maximum_detections = 2;
  options.lane.native_precision = rfdetr::ComputePrecision::Float32;
  options.lane.save_compiled_model_path = root / "compiled.engine";
  options.lane.stop = stop.get_token();
  options.lane.artifact_published = [&](const auto&) {
    published = true;
    stop.request_stop();
    // This existing callback runs only after the real lane, RF postprocessing
    // and artifact publication have completed. Its cancellation retains the
    // general cancellation contract, never the pre-runtime recovery marker.
    throw rfdetr::ArtifactPublicationCancelled{};
  };
  try {
    static_cast<void>(rfdetr::make_rfdetr_runtime_backend(options));
  } catch (const rfdetr::RfdetrArtifactAdmissionCancelled&) {
    FAIL("post-runtime cancellation was classified as recoverable artifact admission");
  } catch (const rfdetr::ArtifactPublicationCancelled&) {
    cancelled = true;
  }
  CHECK(published);
  CHECK(cancelled);
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
}

TEST_CASE("Runtime tensor element widths and resolved shape bounds", "[model][rfdetr][runtime]") {
  using Type = runtime::RuntimeElementType;
  std::array<std::byte, 48> storage{};
  const auto actual = runtime::RuntimeShape::From(std::array<std::int64_t, 2>{2, 3});
  const auto dynamic = runtime::RuntimeShape::From(std::array<std::int64_t, 2>{-1, 3});
  for (const auto& [type, name, bytes] :
       {std::tuple{Type::Float16, "float16", 12U}, std::tuple{Type::Float32, "float32", 24U},
        std::tuple{Type::Int32, "int32", 24U}, std::tuple{Type::Int64, "int64", 48U},
        std::tuple{Type::Bool, "bool", 6U}}) {
    CAPTURE(name);
    const runtime::RuntimeTensorDescriptor descriptor{"input", dynamic, type};
    runtime::RuntimeTensorBuffer buffer{storage.data(), bytes, {2, {1, 3}}, type};
    CHECK(runtime::runtime_element(type).name == name);
    CHECK(runtime::validate_runtime_tensor_buffer(descriptor, buffer, &actual) == bytes);
    --buffer.capacity_bytes;
    CHECK_THROWS_WITH(runtime::validate_runtime_tensor_buffer(descriptor, buffer, &actual),
                      "runtime tensor capacity is too small");
  }
  const auto invalid = static_cast<Type>(255);
  CHECK_THROWS_WITH(
      runtime::validate_runtime_tensor_buffer({"input", actual, invalid},
                                              {storage.data(), storage.size(), actual, invalid}),
      "runtime tensor byte count overflow");
  CHECK_THROWS_AS(runtime::RuntimeShape::From(std::array<std::int64_t, 9>{}), std::runtime_error);
  CHECK_THROWS_AS(runtime::RuntimeShape{9}.active(), std::invalid_argument);
}

TEST_CASE("ONNX lane admission retires partial sessions and preserves the rejection",
          "[model][rfdetr][runtime][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const test::ScopedTempDir root("onnx-lane-admission");
  const test::ScopedTestStream stream(0);
  const auto path = root / "cast.onnx";
  const auto open = [&] {
    return runtime::make_runtime_backend(
        {.model_path = path,
         .save_compiled_model_path = {},
         .device = 0,
         .command_stream = {reinterpret_cast<std::uintptr_t>(stream.get()), true}});
  };
  using Tensor = mmltk_onnx::TensorProto;
  const auto write_model = [&](int input_type, int output_type, std::size_t outputs) {
    mmltk_onnx::ModelProto model;
    model.set_ir_version(8);
    model.add_opset_import()->set_version(13);
    auto* graph = model.mutable_graph();
    graph->set_name("cast");
    auto* input = graph->add_input();
    input->set_name("x");
    auto* tensor = input->mutable_type()->mutable_tensor_type();
    tensor->set_elem_type(input_type);
    tensor->mutable_shape()->add_dim()->set_dim_value(1);
    for (std::size_t i = 0; i < outputs; ++i) {
      auto* output = graph->add_output();
      *output = *input;
      output->set_name("y" + std::to_string(i));
      output->mutable_type()->mutable_tensor_type()->set_elem_type(output_type);
      auto* cast = graph->add_node();
      cast->set_op_type("Cast");
      cast->add_input(input->name());
      cast->add_output(output->name());
      auto* to = cast->add_attribute();
      to->set_name("to");
      to->set_type(mmltk_onnx::AttributeProto::INT);
      to->set_i(output_type);
    }
    write_fixture_graph(path, model);
  };
  // A missing model never acquires a session or needs a post-session wait.
  {
    NativeInstallationFault wait{.stream = stream.get(), .injected = true};
    ScopedObservation binding{wait};
    CHECK_THROWS_AS(open(), Ort::Exception);
    CHECK(wait.synchronizations == 0);
  }
  const auto check_rejection = [&](const char* cause, unsigned allocator_refusals = 0) {
    OrtAllocatorObservation watch{.refuse_allocations = allocator_refusals};
    NativeInstallationFault wait{.stream = stream.get(), .injected = true};
    ScopedObservation<NativeInstallationFault> binding;
    watch.after_session = [&] {
      binding.install(wait);
    };
    const test::ScopedTestCleanup detach{[&] { watch.after_session = {}; }};
    ScopedObservation allocator{watch};
    CHECK_THROWS_WITH(open(), cause);
    REQUIRE(watch.session);
    REQUIRE(watch.allocator);
    CHECK(watch.allocator_attempts == allocator_refusals + 1);
    CHECK(watch.session_released);
    CHECK(watch.allocator_released);
    CHECK(watch.waits_at_allocator_release == 1);
  };
  write_model(Tensor::UINT8, Tensor::FLOAT, 1);
  check_rejection("unsupported ONNX Runtime tensor element type");
  write_model(Tensor::FLOAT, Tensor::UINT8, 1);
  check_rejection("unsupported ONNX Runtime tensor element type");
  write_model(Tensor::FLOAT, Tensor::FLOAT, runtime::kMaximumRuntimeOutputs + 1);
  check_rejection("model output count exceeds the public runtime bound");
  write_model(Tensor::FLOAT, Tensor::FLOAT, 1);
  check_rejection("refused session allocator", 1);
  OrtAllocatorObservation watch{.refuse_allocations = std::numeric_limits<unsigned>::max()};
  ScopedObservation binding{watch};
  CHECK_CUDA_FAILURE(cudaErrorUnknown,
                     "ONNX lane admission cleanup after refused session allocator",
                     runtime::make_runtime_backend(
                         {.model_path = path, .save_compiled_model_path = {}, .device = 0}));
  REQUIRE(watch.session);
  CHECK(watch.allocator_attempts >= 2);
  CHECK_FALSE(watch.session_released);
  CHECK_FALSE(watch.allocator);
}

TEST_CASE(
    "Runtime lanes bind the requested device tensors across changed addresses and resolved shapes",
    "[model][rfdetr][runtime][gpu]") {
  const auto devices = std::min(2, test::checked_cuda_device_count());
  if (!devices)
    SKIP("CUDA unavailable");
  const test::ScopedTempDir root("runtime-tensor-bindings");
  const auto path = root / "neg.onnx";
  const auto host_path = root / "scaler.onnx";
  const auto mixed_path = root / "scaler-neg.onnx";
  {
    mmltk_onnx::ModelProto model;
    model.set_ir_version(8);
    model.add_opset_import()->set_version(13);
    auto* graph = model.mutable_graph();
    graph->set_name("dynamic_vector");
    auto* node = graph->add_node();
    node->set_op_type("Neg");
    node->add_input("x");
    node->add_output("y");
    auto* x = graph->add_input();
    x->set_name("x");
    auto* y = graph->add_output();
    y->set_name("y");
    for (auto* value : {x, y}) {
      auto* type = value->mutable_type()->mutable_tensor_type();
      type->set_elem_type(mmltk_onnx::TensorProto::FLOAT16);
      type->mutable_shape()->add_dim()->set_dim_param("count");
    }
    write_fixture_graph(path, model);
    // The ML-domain Scaler runs on CPU and computes the same negation.
    auto* ml = model.add_opset_import();
    ml->set_domain("ai.onnx.ml");
    ml->set_version(1);
    node->set_domain("ai.onnx.ml");
    node->set_op_type("Scaler");
    for (auto* value : {x, y})
      value->mutable_type()->mutable_tensor_type()->set_elem_type(mmltk_onnx::TensorProto::FLOAT);
    for (const auto& [name, coefficient] : {std::pair{"offset", 0.F}, std::pair{"scale", -1.F}}) {
      auto* attribute = node->add_attribute();
      attribute->set_name(name);
      attribute->set_type(mmltk_onnx::AttributeProto::FLOATS);
      attribute->add_floats(coefficient);
    }
    write_fixture_graph(host_path, model);
    node->set_output(0, "scaled");
    node->mutable_attribute(1)->set_floats(0, 1.F);
    auto* negation = graph->add_node();
    negation->set_op_type("Neg");
    negation->add_input("scaled");
    negation->add_output("y");
    write_fixture_graph(mixed_path, model);
  }
  const auto invalid_path = root / "invalid.onnx";
  std::ofstream(invalid_path, std::ios::binary) << "invalid protobuf";
  CHECK_THROWS_WITH(runtime::TensorRtEngine(invalid_path, {}),
                    Catch::Matchers::ContainsSubstring("desc="));

  struct PendingRead {
    test::CudaTestGate& gate;
    const void* input;
    void* output;
    std::size_t bytes;

    void Enqueue(std::uintptr_t stream_value) const {
      const auto stream = reinterpret_cast<cudaStream_t>(stream_value);
      gate.hold(stream);
      gpu::ensure_cuda_ok(cudaMemcpyAsync(output, input, bytes, cudaMemcpyDeviceToDevice, stream),
                          "gated runtime device read");
    }
  };

  using Code = nvinfer1::ErrorCode;
  const auto vendor_codes = [](const std::exception_ptr& failure) {
    std::vector<Code> codes;
    const auto visit = [&](this const auto& self, const std::exception_ptr& cause) -> void {
      if (!cause)
        return;
      try {
        std::rethrow_exception(cause);
      } catch (const runtime::TensorRtOperationError& reported) {
        codes.push_back(static_cast<Code>(reported.code()));
      } catch (const gpu::ImageFailure& group) {
        self(group.primary());
        self(group.secondary());
      } catch (...) {
      }
    };
    visit(failure);
    return codes;
  };
  std::string previous_compatibility;
  for (int device = 0; device < devices; ++device) {
    CAPTURE(device);
    const c10::cuda::CUDAGuard device_guard{static_cast<c10::DeviceIndex>(device)};
    const tensor_fixture::GuardedTestStream stream(device);
    cudaDeviceProp properties{};
    MMLTK_REQUIRE_CUDA(cudaGetDeviceProperties(&properties, device));
    const auto identity = runtime::tensorrt_engine_compatibility(device);
    CHECK(identity.starts_with(
        std::string_view(properties.uuid.bytes, sizeof(properties.uuid.bytes))));
    CHECK(runtime::tensorrt_engine_compatibility(device) == identity);
    if (device)
      CHECK(identity != previous_compatibility);
    previous_compatibility = identity;
    const auto engine_path = root / ("neg-" + std::to_string(device) + ".engine");
    const auto fixed_path = root / ("fixed-neg-" + std::to_string(device) + ".engine");
    // Force both compiling and direct loading to select the requested GPU independently of the ambient one.
    const auto other = devices - 1 - device;
    MMLTK_REQUIRE_CUDA(cudaSetDevice(other));
    {
      runtime::TensorRtEngineOptions options;
      options.device = device;
      options.allow_fp16 = false;
      options.optimization_profiles = {{"x", {1}, {2}, {3}}};
      runtime::TensorRtEngine engine(path, options);
      REQUIRE(engine.device() == device);
      REQUIRE(engine.available());
      if (!device) {
        {
          runtime::TensorRtContext lane(engine);
          TensorRtGraphObservation watch;
          watch.next_peek = cudaErrorMemoryAllocation;
          constexpr auto operation = "configure TensorRT upscaler output";
          try {
            static_cast<void>(lane.OutputShape("missing-output", operation));
            FAIL("A missing output must fail through its lane recorder");
          } catch (const gpu::ImageFailure& failure) {
            REQUIRE(failure.primary());
            try {
              std::rethrow_exception(failure.primary());
            } catch (const gpu::CudaError& error) {
              CHECK(error.status() == cudaErrorMemoryAllocation);
              CHECK(std::string_view(error.what()).starts_with(operation));
            }
          }
          CHECK(watch.next_peek == cudaSuccess);
        }
        using Access = runtime::detail::TensorRtEngineAccess;
        auto live_errors = Access::ContextErrors(engine);
        auto live = Access(engine, &live_errors).CreateContext();
        auto trial_errors = Access::ContextErrors(engine);
        auto* original_recorder = Access(engine).inspect().getErrorRecorder();
        REQUIRE(original_recorder);
        for (const auto code : {Code::kINTERNAL_ERROR, Code::kFAILED_ALLOCATION}) {
          CAPTURE(code);
          std::exception_ptr failure;
          {
            const Access creation(engine, &trial_errors);
            auto* recorder = creation.inspect().getErrorRecorder();
            REQUIRE(recorder == &trial_errors);
            REQUIRE(recorder->getNbErrors() == 0);
            static_cast<void>(recorder->reportError(code, "test context creation failure"));
            try {
              static_cast<void>(creation.CreateContext());
            } catch (...) {
              failure = std::current_exception();
            }
          }
          REQUIRE(failure);
          CHECK(Access(engine).inspect().getErrorRecorder() == original_recorder);
          CHECK(original_recorder->getNbErrors() == 0);
          CHECK(live->getErrorRecorder() == &live_errors);
          CHECK(live_errors.getNbErrors() == 0);
          CHECK(runtime::runtime_physical_failure(failure) ==
                (code == Code::kINTERNAL_ERROR ? cudaErrorUnknown : cudaSuccess));
          CHECK(std::ranges::equal(vendor_codes(failure), std::array{code}));
        }
        auto trial = Access(engine, &trial_errors).CreateContext();
        auto* recorder = trial->getErrorRecorder();
        REQUIRE(recorder == &trial_errors);
        const auto capacity = EngineErrors::kCapacity;
        std::vector<Code> expected(capacity, Code::kUNSUPPORTED_STATE);
        for (const auto code : expected)
          REQUIRE_FALSE(recorder->reportError(code, "test unsupported state"));
        REQUIRE(recorder->getNbErrors() == capacity);
        CHECK_FALSE(recorder->hasOverflowed());
        CHECK_FALSE(trial_errors.CheckCapture(false, cudaErrorStreamCaptureUnsupported,
                                              cudaErrorStreamCaptureInvalidated, cudaSuccess));
        for (const auto code : {Code::kINTERNAL_ERROR, Code::kFAILED_ALLOCATION}) {
          CHECK(recorder->reportError(code, "test omitted vendor error") ==
                (code == Code::kINTERNAL_ERROR));
          expected.push_back(code);
        }
        REQUIRE(recorder->getNbErrors() == capacity);
        CHECK(recorder->hasOverflowed());
        CHECK(recorder->getErrorCode(capacity - 1) == Code::kUNSUPPORTED_STATE);
        CHECK(recorder->getErrorCode(capacity) == Code::kUNSPECIFIED_ERROR);
        for (const bool capture : {false, true}) {
          try {
            if (capture)
              static_cast<void>(trial_errors.CheckCapture(true, cudaErrorStreamCaptureUnsupported,
                                                          cudaErrorStreamCaptureInvalidated,
                                                          cudaSuccess));
            else
              trial_errors.Check(true, "test ordinary vendor return", true);
            FAIL("overflow concealed a physical vendor failure");
          } catch (const gpu::ImageStreamExecutionFailure&) {
            const auto failure = std::current_exception();
            CHECK(runtime::runtime_physical_failure(failure) == cudaErrorUnknown);
            CHECK(std::ranges::equal(vendor_codes(failure), expected));
          }
        }
        recorder->clear();
        CHECK(recorder->getNbErrors() == 0);
        CHECK_FALSE(recorder->hasOverflowed());
        CHECK(trial_errors.cancellation_failure_only());
        CHECK_NOTHROW(trial_errors.Check(true, "test cleared recorder"));
        CHECK(trial_errors.CheckCapture(true, cudaSuccess, cudaSuccess, cudaSuccess));
        for (const bool internal : {false, true}) {
          if (internal)
            REQUIRE(recorder->reportError(Code::kINTERNAL_ERROR,
                                          "test internal error alongside CUDA allocation"));
          TensorRtGraphObservation watch;
          watch.next_peek = cudaErrorMemoryAllocation;
          try {
            trial_errors.Check(false, "test ordinary enqueue");
            FAIL("ordinary CUDA allocation refusal returned successfully");
          } catch (const gpu::ImageFailure& evidence) {
            const auto failure = std::current_exception();
            CHECK(runtime::runtime_physical_failure(failure) ==
                  (internal ? cudaErrorUnknown : cudaSuccess));
            CHECK(gpu::is_image_execution_failure(failure) == internal);
            REQUIRE(evidence.primary());
            try {
              std::rethrow_exception(evidence.primary());
            } catch (const gpu::CudaError& cuda) {
              CHECK(cuda.status() == cudaErrorMemoryAllocation);
            }
            CHECK(std::ranges::equal(
                vendor_codes(evidence.secondary()),
                internal ? std::vector{Code::kINTERNAL_ERROR} : std::vector<Code>{}));
          }
          CHECK(watch.next_peek == cudaSuccess);
        }
        try {
          static_cast<void>(trial_errors.CheckCapture(
              false, cudaErrorMemoryAllocation, cudaErrorLaunchFailure, cudaErrorIllegalAddress));
          FAIL("capture discarded independent CUDA and TensorRT failures");
        } catch (const gpu::ImageStreamExecutionFailure&) {
          const auto failure = std::current_exception();
          CHECK(runtime::runtime_physical_failure(failure) == cudaErrorLaunchFailure);
          CHECK(std::ranges::equal(vendor_codes(failure), std::array{Code::kINTERNAL_ERROR}));
        }
        trial_errors.clear();
        CHECK_CUDA_FAILURE(
            cudaErrorInvalidValue, "end TensorRT inference capture",
            trial_errors.CheckCapture(false, cudaSuccess, cudaErrorInvalidValue, cudaSuccess));
        static_cast<void>(trial_errors.reportError(Code::kFAILED_ALLOCATION,
                                                   "test captured enqueue allocation failure"));
        try {
          static_cast<void>(trial_errors.CheckCapture(false, cudaErrorStreamCaptureInvalidated,
                                                      cudaSuccess, cudaErrorIllegalAddress));
          FAIL("independent capture failures returned successfully");
        } catch (const gpu::ImageFailure& evidence) {
          const auto failure = std::current_exception();
          CHECK_CUDA_FAILURE(cudaErrorIllegalAddress, "finish TensorRT inference capture",
                             std::rethrow_exception(evidence.primary()));
          CHECK(gpu::find_image_failure<runtime::TensorRtOperationError>(evidence.secondary()));
          CHECK(runtime::runtime_physical_failure(failure) == cudaErrorIllegalAddress);
        }
        CHECK(live->getErrorRecorder() == &live_errors);
        CHECK(live_errors.getNbErrors() == 0);
        CHECK(Access(engine).inspect().getErrorRecorder() == original_recorder);
      }
      engine.Save(engine_path);
      int selected = -1;
      MMLTK_REQUIRE_CUDA(cudaGetDevice(&selected));
      REQUIRE(selected == device);
      // The graph still declares a symbolic dimension. Only its admitted profile fixes it.
      options.optimization_profiles = {{"x", {2}, {2}, {2}}};
      runtime::TensorRtEngine(path, options).Save(fixed_path);
    }
    {
      const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.get()),
                                                   true};
      auto lane = runtime::make_runtime_backend({.kind = runtime::RuntimeBackendKind::TensorRt,
                                                 .model_path = fixed_path,
                                                 .device = device,
                                                 .command_stream = command});
      REQUIRE(lane->model_info().input_profile);
      CHECK(lane->model_info().input_profile->minimum == lane->model_info().input_profile->maximum);
      const auto options = torch::TensorOptions().device(torch::kCUDA, device).dtype(at::kHalf);
      auto input = torch::zeros({2}, options), output = torch::empty_like(input);
      const auto buffer = [](const torch::Tensor& tensor) {
        return runtime::RuntimeTensorBuffer{
          tensor.data_ptr(), tensor.nbytes(), {1, {2}}, runtime::RuntimeElementType::Float16};
      };

      struct Continuation {
        int calls{}, device{-1};
        std::uintptr_t stream{};

        void operator()(int issued_device, std::uintptr_t issued_stream) {
          ++calls;
          device = issued_device;
          stream = issued_stream;
        }
      } first, second;

      const auto issue = [&](runtime::RuntimeBackend& target, Continuation& call, float value,
                             runtime::RuntimeExecutionPurpose purpose =
                                 runtime::RuntimeExecutionPurpose::Inference) {
        input.fill_(value);
        output.fill_(77);
        MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
        MMLTK_REQUIRE_CUDA(cudaSetDevice(other));
        std::array outputs{buffer(output)};
        auto submission = target.Run(buffer(input), outputs, {}, {.enqueue = call}, {},
                                     runtime::runtime_physical_failure, purpose);
        CHECK(submission.stream() == target.command_stream());
        CHECK(submission.device() == device);
        target.ReleaseAfterCompletion(std::move(submission));
        CHECK(call.device == device);
        CHECK(call.stream == target.command_stream().native_handle);
        CHECK(output.eq(-value).all().item<bool>());
      };
      TensorRtGraphObservation observed;
      issue(*lane, first, 3);
      CHECK(observed.begins == 0);
      issue(*lane, second, -5);
      issue(*lane, first, 9);
      CHECK(first.calls == 2);
      CHECK(second.calls == 1);
      CHECK(observed.device == device);
      CHECK(observed.stream == stream.get());
      CHECK(observed.mode == cudaStreamCaptureModeThreadLocal);
      CHECK(observed.begins == 1);
      CHECK(observed.ends == 1);
      CHECK(observed.instantiations == 1);
      CHECK(observed.launches == 2);
      auto held = output;
      output = torch::empty_like(held);
      issue(*lane, second, 11);
      CHECK(held.eq(-9).all().item<bool>());
      input = torch::empty_like(input);
      issue(*lane, first, -13);
      issue(*lane, second, -1);
      CHECK(observed.begins == 1);
      CHECK(observed.launches == 2);
      CHECK(observed.destroys == 1);
      if (!device) {
        using Purpose = runtime::RuntimeExecutionPurpose;
        {
          auto clone = lane->MakeLane(command);
          Continuation after_enqueue;
          TensorRtGraphObservation watch;
          watch.report_after_clear = true;
          try {
            issue(*clone, after_enqueue, 7);
            INFO("vendor error injection remained armed: " << watch.report_after_clear);
            FAIL("ordinary enqueue published a receipt with a recorded vendor error");
          } catch (const gpu::ImageFailure&) {
            const auto failure = std::current_exception();
            CHECK(std::ranges::equal(vendor_codes(failure), std::array{Code::kFAILED_ALLOCATION}));
            CHECK(runtime::runtime_physical_failure(failure) == cudaSuccess);
          }
          CHECK_FALSE(watch.report_after_clear);
          CHECK(after_enqueue.calls == 0);
          CHECK(output.eq(-7).all().item<bool>());
          issue(*clone, after_enqueue, 2);
          CHECK(after_enqueue.calls == 1);
          CHECK(clone->Close() == cudaSuccess);
        }
        {
          auto clone = lane->MakeLane(command);
          TensorRtGraphObservation watch;
          issue(*clone, first, 3, Purpose::Prime);
          issue(*clone, second, 5);
          auto previous_input = std::exchange(input, torch::empty_like(input));
          issue(*clone, first, -7);
          issue(*clone, second, 1);
          CHECK(previous_input.eq(5).all().item<bool>());
          watch.CheckSingleRetirement();
          CHECK(clone->Close() == cudaSuccess);
        }
        for (const bool invalidate : {false, true}) {
          CAPTURE(invalidate);
          auto clone = lane->MakeLane(command);
          TensorRtGraphObservation watch;
          watch.invalidate = invalidate;
          watch.begin_failure = invalidate ? cudaSuccess : cudaErrorStreamCaptureUnsupported;
          issue(*clone, first, 4, Purpose::Prime);
          issue(*clone, first, -2);
          CHECK(watch.begins == 1);
          CHECK(watch.ends == static_cast<unsigned>(invalidate));
          CHECK(watch.instantiations == 0);
          CHECK(watch.launches == 0);
          if (invalidate) {
            CHECK(watch.invalidation == cudaErrorStreamCaptureUnsupported);
            CHECK(watch.end_status == cudaErrorStreamCaptureInvalidated);
          }
          CHECK(clone->Close() == cudaSuccess);
        }
        {
          TensorRtGraphObservation watch;
          auto clone = lane->MakeLane(command);
          watch.end_failure = cudaErrorInvalidValue;
          CHECK_CUDA_FAILURE(cudaErrorInvalidValue, "end TensorRT inference capture",
                             issue(*clone, first, 1, Purpose::Prime));
          CHECK(watch.ends == 1);
          CHECK(watch.end_status == cudaSuccess);
          CHECK(watch.instantiations == 0);
          CHECK(watch.launches == 0);
          CHECK(clone->Close() == cudaSuccess);
        }
        {
          TensorRtGraphObservation watch;
          auto clone = lane->MakeLane(command);
          watch.instantiate_failure = cudaErrorMemoryAllocation;
          CHECK_CUDA_FAILURE(cudaErrorMemoryAllocation, "instantiate TensorRT inference graph",
                             issue(*clone, first, 1, Purpose::Prime));
          CHECK(watch.ends == 1);
          CHECK(watch.launches == 0);
          CHECK(clone->Close() == cudaSuccess);
        }
        {
          TensorRtGraphObservation watch;
          auto clone = lane->MakeLane(command);
          issue(*clone, first, -4, Purpose::Prime);
          watch.launch_failure = cudaErrorLaunchFailure;
          CHECK_CUDA_FAILURE(cudaErrorLaunchFailure, "launch TensorRT inference graph",
                             issue(*clone, first, 2));
          CHECK(watch.launches == 1);
          watch.destroy_failure = cudaErrorInvalidResourceHandle;
          CHECK(clone->Close() == cudaErrorInvalidResourceHandle);
          watch.destroy_failure = cudaSuccess;
          CHECK(clone->Close() == cudaSuccess);
          CHECK(watch.destroys == 2);
        }
        {
          auto clone = lane->MakeLane(command);
          TensorRtGraphObservation watch;
          issue(*clone, first, -3, Purpose::Prime);
          auto storage = std::make_shared<std::array<torch::Tensor, 2>>(std::array{input, output});
          const std::weak_ptr<void> custody = storage;
          std::array outputs{buffer(output)};
          NativeInstallationFault refusal{
            .stream = stream.get(), .settle = cudaErrorIllegalAddress, .injected = true};
          watch.launch_failure = cudaErrorLaunchFailure;
          ScopedObservation binding{refusal};
          CHECK_CUDA_FAILURE(cudaErrorLaunchFailure, "launch TensorRT inference graph",
                             clone->Run(buffer(input), outputs, {}, {}, std::move(storage)));
          CHECK(refusal.synchronizations == 1);
          CHECK(clone->Close() == cudaErrorLaunchFailure);
          clone.reset();
          CHECK_FALSE(custody.expired());
          CHECK(watch.destroys == 0);
        }
        cudaStream_t blocking{};
        MMLTK_REQUIRE_CUDA(cudaStreamCreate(&blocking));
        const test::ScopedTestCleanup close_blocking(
            [&] { static_cast<void>(cudaStreamDestroy(blocking)); });
        for (const auto borrowed : {cudaStream_t{}, blocking}) {
          TensorRtGraphObservation watch;
          auto clone = lane->MakeLane({reinterpret_cast<std::uintptr_t>(borrowed), true});
          issue(*clone, first, -3, Purpose::Prime);
          issue(*clone, second, 6);
          CHECK(watch.begins == 0);
          CHECK(watch.launches == 0);
          CHECK(clone->Close() == cudaSuccess);
          CHECK(cudaStreamQuery(borrowed) == cudaSuccess);
        }
      }
      REQUIRE(lane->Close() == cudaSuccess);
    }
    for (const auto& artifact : {path, host_path, mixed_path, engine_path}) {
      const bool host_feed = artifact == host_path || artifact == mixed_path;
      CAPTURE(artifact);
      const auto kind = artifact == engine_path ? runtime::RuntimeBackendKind::TensorRt
                                                : runtime::RuntimeBackendKind::Onnx;
      const auto command =
          runtime::BorrowedCommandStream{reinterpret_cast<std::uintptr_t>(stream.get()), true};
      MMLTK_REQUIRE_CUDA(cudaSetDevice(other));
      auto lane = runtime::make_runtime_backend({.kind = kind,
                                                 .model_path = artifact,
                                                 .save_compiled_model_path = {},
                                                 .device = device,
                                                 .command_stream = command});
      REQUIRE(lane->device() == device);
      REQUIRE(lane->command_stream() == command);
      const auto type = lane->model_info().input.element_type;
      REQUIRE(type == (host_feed ? runtime::RuntimeElementType::Float32
                                 : runtime::RuntimeElementType::Float16));
      const auto options =
          torch::TensorOptions()
              .device(torch::kCUDA, device)
              .dtype(type == runtime::RuntimeElementType::Float16 ? at::kHalf : at::kFloat);
      const auto buffer = [type](const torch::Tensor& tensor, std::int64_t active) {
        return runtime::RuntimeTensorBuffer{.device_data = tensor.data_ptr(),
                                            .capacity_bytes = tensor.nbytes(),
                                            .shape = {1, {active}},
                                            .element_type = type};
      };
      auto input = torch::arange(1, 4, options);
      auto output = torch::empty_like(input);
      cudaEvent_t completion{};
      const auto run = [&](std::int64_t active, bool exact_capacity = false) {
        output.fill_(99);
        std::array outputs{buffer(output, active)};
        auto source = buffer(input, active);
        if (exact_capacity)
          source.capacity_bytes = outputs[0].capacity_bytes =
              static_cast<std::size_t>(active) * input.element_size();
        auto submission = lane->Run(source, outputs, {}, {}, {});
        CHECK(submission.device() == device);
        CHECK(submission.stream() == command);
        completion = reinterpret_cast<cudaEvent_t>(submission.completion_event());
        lane->ReleaseAfterCompletion(std::move(submission));
        CHECK(outputs[0].shape.extents[0] == active);
        CHECK(torch::equal(output.narrow(0, 0, active), input.narrow(0, 0, active).neg()));
        CHECK(output.narrow(0, active, output.numel() - active).eq(99).all().item<bool>());
      };
      {
        TensorRtGraphObservation watch;
        run(1);
        input.add_(7);
        run(1);
        run(1, true);
        if (kind == runtime::RuntimeBackendKind::TensorRt) {
          REQUIRE(lane->model_info().input_profile);
          CHECK(lane->model_info().input_profile->minimum !=
                lane->model_info().input_profile->maximum);
          CHECK(watch.begins == 0);
          CHECK(watch.launches == 0);
        }
      }
      if (host_feed) {
        // The next contents cannot become visible until the backend reaches the producer wait.
        test::CudaTestGate producer;
        producer.hold(stream.get());
        MMLTK_REQUIRE_CUDA(cudaMemsetAsync(input.data_ptr(), 0, input.nbytes(), stream.get()));
        std::array outputs{buffer(output, 1)};
        const auto source = buffer(input, 1);
        std::promise<void> first_sync;
        auto observed = first_sync.get_future();
        auto submission = test::launch_async([&] {
          NativeInstallationFault watch{
            .stream = stream.get(), .injected = true, .first_sync = &first_sync};
          ScopedObservation binding{watch};
          auto receipt = lane->Run(source, outputs, {}, {}, {});
          lane->ReleaseAfterCompletion(std::move(receipt));
        });
        const auto reached = observed.wait_for(10s);
        producer.release();
        test::await_test_future(submission, "ONNX cross-location feed", 10s);
        CHECK(reached == std::future_status::ready);
        CHECK(output[0].item<float>() == 0.F);
        const auto reject_settled = [](int, std::uintptr_t) {
          throw std::domain_error("reject copied feed");
        };
        CHECK_THROWS_AS(lane->Run(source, outputs, {}, {.enqueue = reject_settled}, {}),
                        std::domain_error);
        input.fill_(3);
        run(1);
        if (!device) {
          // A real, pending stream access survives a refused settlement and removal of the caller's owners.
          test::CudaTestGate pending;
          NativeInstallationFault fault{
            .stream = stream.get(),
            .settle = cudaErrorIllegalAddress,
            .injected = true,
            .event = completion,
            .record = artifact == mixed_path ? cudaErrorLaunchFailure : cudaSuccess};
          ScopedObservation<NativeInstallationFault> binding;
          PendingRead read{pending, source.device_data, outputs[0].device_data, sizeof(float)};
          const auto reject = [&](int, std::uintptr_t submitted_stream) {
            read.Enqueue(submitted_stream);
            binding.install(fault);
            if (fault.record == cudaSuccess)
              throw std::domain_error("reject pending read");
          };
          auto custody = std::make_shared<std::array<torch::Tensor, 2>>(std::array{input, output});
          std::weak_ptr<void> retained = custody;
          const auto expected = fault.record == cudaSuccess ? fault.settle : fault.record;
          CHECK_CUDA_FAILURE(
              expected,
              fault.record == cudaSuccess ? "unsettled runtime submission" : "cudaEventRecord",
              lane->Run(source, outputs, {}, {.enqueue = reject}, std::move(custody)));
          binding.reset();
          CHECK(fault.synchronizations == 1);
          input.reset();
          output.reset();
          CHECK_FALSE(retained.expired());
          CHECK_CUDA_FAILURE(expected, "unsettled runtime submission",
                             lane->Run(source, outputs, {}, {}, {}));
          CHECK(lane->Close() == expected);
          lane.reset();
          CHECK(cudaEventQuery(completion) == cudaSuccess);
          CHECK_FALSE(retained.expired());
          pending.release();
          continue;
        }
        CHECK(lane->Close() == runtime::kRuntimeSuccess);
        continue;
      }
      // The input shape is applied before the backend discovers this destination cannot hold the resolved result.
      std::array too_small{buffer(output, 1)};
      too_small[0].capacity_bytes = output.element_size();
      CHECK_THROWS(lane->Run(buffer(input, 2), too_small, {}, {}, {}));
      run(1);
      run(3);
      auto retained = output;
      auto saved = retained.clone();
      output = torch::empty_like(retained);
      input.add_(5);
      run(3);
      CHECK(torch::equal(retained, saved));
      input = input.neg();
      run(3);
      run(2);
      auto invalid = buffer(input, 2);
      invalid.capacity_bytes = 2 * input.element_size() - 1;
      std::array valid{buffer(output, 2)};
      CHECK_THROWS_AS(lane->Run(invalid, valid, {}, {}, {}), std::invalid_argument);
      invalid = buffer(input, 2);
      invalid.element_type = runtime::RuntimeElementType::Float32;
      CHECK_THROWS_AS(lane->Run(invalid, valid, {}, {}, {}), std::invalid_argument);
      const auto reject = [](std::int32_t, std::uintptr_t) {
        throw std::domain_error("consumer rejected output");
      };
      CHECK_THROWS_AS(lane->Run(buffer(input, 2), valid, {}, {.enqueue = reject}, {}),
                      std::domain_error);
      run(2);
      if (!device) {
        enum class Finish {
          Complete,
          ReleaseLast,
          AbandonLast,
          RetryClose
        };
        for (const auto finish :
             {Finish::Complete, Finish::ReleaseLast, Finish::AbandonLast, Finish::RetryClose}) {
          CAPTURE(static_cast<unsigned>(finish));
          test::CudaTestGate pending;
          auto trial = lane->MakeLane(command);
          auto storage = std::make_shared<std::array<torch::Tensor, 2>>(
              std::array{input.clone(), torch::empty_like(output)});
          std::weak_ptr<void> retained_storage = storage;
          const auto source = buffer((*storage)[0], 2);
          std::array destinations{buffer((*storage)[1], 2)};
          PendingRead read{pending, source.device_data, destinations[0].device_data,
                           2 * static_cast<std::size_t>(input.element_size())};
          const auto enqueue = [&](int, std::uintptr_t value) {
            read.Enqueue(value);
          };
          auto receipt =
              trial->Run(source, destinations, {}, {.enqueue = enqueue}, std::move(storage));
          const auto event = reinterpret_cast<cudaEvent_t>(receipt.completion_event());
          auto* receiver = trial.get();
          if (finish != Finish::RetryClose)
            trial.reset();
          if (finish == Finish::Complete)
            pending.release();
          auto disposition = test::launch_async([&, receipt = std::move(receipt)]() mutable {
            NativeInstallationFault refused{
              .stream = stream.get(),
              .injected = true,
              .event = event,
              .observe = finish == Finish::Complete ? cudaSuccess : cudaErrorIllegalAddress};
            ScopedObservation binding{refused};
            runtime::RuntimeStatus status{};
            try {
              if (finish == Finish::AbandonLast)
                receipt.Abandon();
              else
                receiver->ReleaseAfterCompletion(std::move(receipt));
            } catch (const runtime::CudaOperationError& error) {
              status = error.status();
            }
            return std::pair{status, refused.observations};
          });
          const test::ScopedTestCleanup unblock{[&] { pending.release(); }};
          const auto [status, observations] =
              test::await_test_future(disposition, "valid runtime receipt retirement", 10s);
          if (finish == Finish::Complete) {
            CHECK(status == runtime::kRuntimeSuccess);
            CHECK(retained_storage.expired());
          } else {
            CHECK(status ==
                  (finish == Finish::AbandonLast ? cudaSuccess : cudaErrorIllegalAddress));
            CHECK(observations >= (finish == Finish::RetryClose ? 1U : 2U));
            CHECK_FALSE(retained_storage.expired());
            CHECK(cudaEventQuery(event) == cudaErrorNotReady);
            if (finish == Finish::RetryClose) {
              NativeInstallationFault second{
                .stream = stream.get(), .event = event, .observe = cudaErrorLaunchFailure};
              ScopedObservation binding{second};
              CHECK(trial->Close() == cudaErrorIllegalAddress);
              CHECK(second.observations == 1);
              binding.reset();
              pending.release();
              CHECK(trial->Close() == runtime::kRuntimeSuccess);
              CHECK(retained_storage.expired());
            }
          }
        }
        if (kind == runtime::RuntimeBackendKind::Onnx) {
          // Both a published clone and a clone refused during placement own their
          // actual arena until work issued at session destruction physically settles.
          const test::ScopedTestStream clone_stream(device);
          MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
          for (const bool reject_admission : {false, true}) {
            for (const bool refuse_wait : {false, true}) {
              CAPTURE(reject_admission, refuse_wait);
              const auto borrowed = reject_admission ? clone_stream.get() : stream.get();
              test::CudaTestGate pending;
              OrtAllocatorObservation watch{
                .refuse_placement = reject_admission,
                .pinned_bytes = refuse_wait ? static_cast<std::size_t>(input.element_size()) : 0U};
              std::exception_ptr rejection;
              auto shutdown = test::launch_async([&] {
                NativeInstallationFault wait{
                  .stream = borrowed,
                  .settle = refuse_wait ? cudaErrorIllegalAddress : cudaSuccess,
                  .injected = true};
                ScopedObservation<NativeInstallationFault> binding;
                watch.after_session = [&] {
                  binding.install(wait);
                  if (watch.pinned && !watch.allocator_released) {
                    pending.hold(borrowed);
                    gpu::ensure_cuda_ok(
                        cudaMemcpyAsync(watch.pinned, input.data_ptr(), watch.pinned_bytes,
                                        cudaMemcpyDeviceToHost, borrowed),
                        "pending ORT pinned read");
                  }
                };
                const test::ScopedTestCleanup detach{[&] { watch.after_session = {}; }};
                ScopedObservation allocator{watch};
                auto closed = runtime::kRuntimeSuccess;
                try {
                  auto trial = lane->MakeLane({reinterpret_cast<std::uintptr_t>(borrowed), true});
                  if (refuse_wait)
                    closed = trial->Close();
                  trial.reset();
                } catch (...) {
                  rejection = std::current_exception();
                }
                return std::pair{closed, wait.synchronizations};
              });
              const test::ScopedTestCleanup unblock{[&] { pending.release(); }};
              const auto [closed, waits] =
                  test::await_test_future(shutdown, "ONNX pinned allocator release", 10s);
              if (watch.callback_failure)
                std::rethrow_exception(watch.callback_failure);
              REQUIRE(watch.session);
              REQUIRE(watch.allocator);
              REQUIRE(watch.session_released);
              REQUIRE(watch.allocator_released == !refuse_wait);
              CHECK(waits >= (refuse_wait ? 2U : 1U));
              if (reject_admission) {
                REQUIRE(rejection);
                if (refuse_wait)
                  CHECK_CUDA_FAILURE(cudaErrorIllegalAddress,
                                     "ONNX lane admission cleanup after refused input placement",
                                     std::rethrow_exception(rejection));
                else {
                  try {
                    std::rethrow_exception(rejection);
                  } catch (const Ort::Exception& error) {
                    CHECK(error.GetOrtErrorCode() == ORT_FAIL);
                    CHECK(std::string_view(error.what()) == "refused input placement");
                  }
                }
              } else {
                CHECK_FALSE(rejection);
                CHECK(closed == (refuse_wait ? cudaErrorIllegalAddress : cudaSuccess));
              }
              if (refuse_wait) {
                REQUIRE(watch.pinned);
                CHECK(cudaStreamQuery(borrowed) == cudaErrorNotReady);
                pending.release();
                MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(borrowed));
                CHECK(static_cast<float>(*static_cast<at::Half*>(watch.pinned)) ==
                      input[0].item<float>());
                Ort::ThrowOnError(Ort::GetApi().AllocatorFree(watch.allocator, watch.pinned));
              } else {
                CHECK(watch.waits_at_allocator_release == 1);
                if (reject_admission)
                  run(2);
              }
            }
          }
          // Use Torch's actual binding exception and the same classification as RF-DETR's output hook.
          for (const auto& [primary, settle] :
               {std::pair{cudaErrorMemoryAllocation, cudaSuccess},
                std::pair{cudaErrorMemoryAllocation, cudaErrorIllegalAddress},
                std::pair{cudaErrorLaunchFailure, cudaErrorIllegalAddress}}) {
            CAPTURE(primary, settle);
            auto trial = lane->MakeLane(command);
            NativeInstallationFault wait{
              .stream = stream.get(), .settle = settle, .injected = true};
            ScopedObservation<NativeInstallationFault> binding;
            const auto reject_torch = [&](int, std::uintptr_t,
                                          std::span<runtime::RuntimeTensorBuffer>) {
              binding.install(wait);
              C10_CUDA_CHECK(primary);
            };
            const auto run_binding = [&] {
              static_cast<void>(trial->Run(buffer(input, 2), valid, {.bind = reject_torch}, {}, {},
                                           rfdetr::rfdetr_physical_failure));
            };
            if (primary == cudaErrorMemoryAllocation && settle != cudaSuccess) {
              check_cuda_operation(run_binding, settle, "unsettled runtime submission");
            } else {
              try {
                run_binding();
                FAIL("refused Torch binding produced a receipt");
              } catch (const c10::AcceleratorError& error) {
                CHECK(error.get_error_code() == primary);
              }
            }
            CHECK(wait.synchronizations > 0);
            binding.reset();
            if (settle == cudaSuccess) {
              auto successful = trial->Run(buffer(input, 2), valid, {}, {}, {});
              trial->ReleaseAfterCompletion(std::move(successful));
              CHECK(trial->Close() == runtime::kRuntimeSuccess);
            } else {
              const auto expected = primary == cudaErrorMemoryAllocation ? settle : primary;
              CHECK_CUDA_FAILURE(expected, "unsettled runtime submission",
                                 trial->Run(buffer(input, 2), valid, {}, {}, {}));
              CHECK(trial->Close() == expected);
            }
          }
        }
      }
      CHECK(lane->Close() == runtime::kRuntimeSuccess);
    }
  }
}

TEST_CASE("bbox-only runtime consumers do not turn mask capacity into demand", kPredictionTags) {
  const test::ScopedTempDir files{"prediction-bbox-consumer"};
  const auto& root = files.path();
  write_prediction_model(root / "rf-detr-nano.onnx");
  const tensor_fixture::GuardedTestStream stream_owner(0);
  const auto stream = stream_owner.get();
  const auto cuda = torch::TensorOptions().device(torch::kCUDA).dtype(at::kFloat);
  auto input = torch::zeros({1, 3, 8, 8}, cuda);
  auto boxes = torch::empty({2, 4}, cuda);
  auto labels = torch::empty({2}, cuda.dtype(at::kInt));
  auto scores = torch::empty({2}, cuda);
  auto masks = torch::ones({2, 2, 2}, cuda.dtype(torch::kUInt8));
  masks.mul_(77);
  std::array<runtime::AnalysisAnnotationStorage, 1> annotations{
    {{.source_region = {.width = 2, .height = 2},
      .value_capacity = 2,
      .boxes_xyxy = {.address = reinterpret_cast<std::uintptr_t>(boxes.data_ptr()),
                     .capacity_bytes = 32,
                     .shape = {.rank = 2, .extents = {2, 4}},
                     .element_type = runtime::AnalysisElementType::Float32},
      .class_references = {.address = reinterpret_cast<std::uintptr_t>(labels.data_ptr()),
                           .capacity_bytes = 8,
                           .shape = {.rank = 1, .extents = {2}},
                           .element_type = runtime::AnalysisElementType::Int32},
      .confidences = {.address = reinterpret_cast<std::uintptr_t>(scores.data_ptr()),
                      .capacity_bytes = 8,
                      .shape = {.rank = 1, .extents = {2}},
                      .element_type = runtime::AnalysisElementType::Float32},
      .masks = {.address = reinterpret_cast<std::uintptr_t>(masks.data_ptr()),
                .capacity_bytes = 8,
                .shape = {.rank = 3, .extents = {2, 2, 2}},
                .element_type = runtime::AnalysisElementType::Uint8}}}};
  rfdetr::ModelArtifactRequest artifacts;
  artifacts.onnx_path = root / "rf-detr-nano.onnx";
  const rfdetr::RfdetrRuntimeBackendOptions model_options{
    .artifacts = artifacts,
    .backend = rfdetr::InferenceArtifactKind::Onnx,
    .lane = {.device = 0,
             .command_stream = {reinterpret_cast<std::uintptr_t>(stream), true},
             .static_resolution = 8,
             .maximum_detections = 2}};
  auto backend = rfdetr::make_rfdetr_runtime_backend(model_options);
  const runtime::RuntimeTensorBuffer input_buffer{
    .device_data = input.data_ptr(),
    .capacity_bytes = 3U * 8U * 8U * sizeof(float),
    .shape = {.rank = 4, .extents = {1, 3, 8, 8}},
    .element_type = runtime::RuntimeElementType::Float32};
  const auto run = [&](rfdetr::RfdetrRuntimeBackend& selected, bool include_masks) {
    auto submission = selected.Run(input_buffer, annotations, {}, include_masks);
    selected.ReleaseAfterCompletion(std::move(submission));
    CHECK(annotations[0].count.value() == 0U);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
    annotations[0].count.SettleAfterCompletion(annotations[0].value_capacity);
    CHECK(annotations[0].count.value() == 2U);
    CHECK(annotations[0].class_domain == class_data::ClassReferenceDomain::RawOutputSlot);
    CHECK(labels[0].item<int>() == 0);
    CHECK(labels[1].item<int>() == 1);
  };
  const auto view = [&](const runtime::RuntimeTensorBuffer& buffer, at::ScalarType dtype) {
    return torch::from_blob(buffer.device_data,
                            at::IntArrayRef(buffer.shape.extents.data(), buffer.shape.rank),
                            cuda.dtype(dtype));
  };

  struct DestinationSnapshot {
    const runtime::AnalysisAnnotationStorage& output;
    const rfdetr::RfdetrOutputSelection& destination;
    const std::int64_t* count = output.count.device_view();
    const rfdetr::RfdetrOutputSelection selection = destination;

    void Check(std::source_location site = std::source_location::current()) const {
      INFO(site.line());
      CHECK(output.count.device_view() == count);
      CHECK(destination.custody == selection.custody);
    }
  };

  const auto check_selected = [&](const rfdetr::RfdetrOutputSelection& selection) {
    REQUIRE(selection.custody);
    REQUIRE(selection.mask_logits);
    CHECK(torch::equal(view(selection.query_indices, at::kLong).cpu(),
                       torch::tensor({{0L, 1L}}, at::kLong)));
    const auto logits = view(*selection.mask_logits, at::kFloat).cpu();
    CHECK(logits[0][0].eq(1.F).all().item<bool>());
    CHECK(logits[0][1].eq(-1.F).all().item<bool>());
  };
  const auto warm_selected = [&](rfdetr::RfdetrRuntimeBackend& lane,
                                 std::span<rfdetr::RfdetrOutputSelection> selections) {
    auto receipt = lane.Run(input_buffer, annotations, selections, true);
    const auto event = reinterpret_cast<cudaEvent_t>(receipt.completion_event());
    lane.ReleaseAfterCompletion(std::move(receipt));
    return event;
  };
  const auto check_settled_selection = [&](const rfdetr::RfdetrOutputSelection& selection) {
    annotations[0].count.SettleAfterCompletion(2);
    CHECK(annotations[0].count.value() == 2);
    check_selected(selection);
  };
  SECTION("direct writes accept a leading extent larger than their writable prefix") {
    for (auto* plane : {&annotations[0].boxes_xyxy, &annotations[0].class_references,
                        &annotations[0].confidences, &annotations[0].masks})
      plane->shape.extents[0] = 5;
  }
  SECTION("large source regions without a mask destination do not allocate expanded masks") {
    auto& output = annotations[0];
    const auto original_masks = output.masks;
    const auto original_region = output.source_region;
    output.masks = {};
    output.source_region = {.width = 50000, .height = 40000};
    run(*backend, true);
    CHECK_FALSE(output.masks_available);
    output.source_region = original_region;
    output.masks = original_masks;
  }
  SECTION("separately selected logits leave the caller's mask plane untouched") {
    std::array<rfdetr::RfdetrOutputSelection, 1> separate;
    annotations[0].masks.shape.extents[2] = 1;
    const auto run_selected = [&] {
      auto submission = backend->Run(input_buffer, annotations, separate, true);
      backend->ReleaseAfterCompletion(std::move(submission));
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
      REQUIRE(separate[0].mask_logits);
    };
    run_selected();
    CHECK_FALSE(annotations[0].masks_available);
    CHECK(masks.eq(77).all().item<bool>());
    const auto first = separate[0];
    auto first_count = annotations[0].count;
    run(*backend, false);
    run_selected();
    CHECK(first.custody != separate[0].custody);
    CHECK(first.query_indices.device_data != separate[0].query_indices.device_data);
    CHECK(first.mask_logits->device_data != separate[0].mask_logits->device_data);
    CHECK(first_count.device_view() != annotations[0].count.device_view());
    first_count.SettleAfterCompletion(2);
    CHECK(first_count.value() == 2);
    CHECK(torch::equal(view(first.query_indices, at::kLong),
                       view(separate[0].query_indices, at::kLong)));
    CHECK(torch::equal(view(*first.mask_logits, at::kFloat),
                       view(*separate[0].mask_logits, at::kFloat)));
    annotations[0].masks.shape.extents[2] = 2;
  }
  SECTION("refused submissions preserve the pending receipt and distinct completed destinations") {
    AnalysisTestFrame other(stream);
    other.Reserve(annotations[0].source_region, {2, 0, 2, 2});
    std::array<rfdetr::RfdetrOutputSelection, 1> previous, current;
    auto prior = backend->Run(input_buffer, {&other.output, 1}, previous, true, 1.F);
    backend->ReleaseAfterCompletion(std::move(prior));
    const DestinationSnapshot prior_output{other.output, previous[0]};
    auto pending = backend->Run(input_buffer, annotations, current, true);
    const DestinationSnapshot active_output{annotations[0], current[0]};
    REQUIRE(active_output.count);
    REQUIRE(prior_output.count);
    REQUIRE(active_output.count != prior_output.count);
    CHECK_THROWS_AS(backend->Run(input_buffer, annotations, current, false, 1.F), std::logic_error);
    CHECK_THROWS_AS(backend->Run(input_buffer, {&other.output, 1}, previous, false),
                    std::logic_error);
    CHECK(annotations[0].count.pending());
    active_output.Check();
    CHECK(current[0].mask_logits == active_output.selection.mask_logits);
    CHECK(current[0].query_indices == active_output.selection.query_indices);
    CHECK(other.output.proposals_available);
    prior_output.Check();
    backend->ReleaseAfterCompletion(std::move(pending));
    annotations[0].count.SettleAfterCompletion(2);
    other.output.count.SettleAfterCompletion(2);
    CHECK(annotations[0].count.value() == 2);
    CHECK(other.output.count.value() == 0);
    CHECK(labels[0].item<int>() == 0);
    CHECK(labels[1].item<int>() == 1);
    check_selected(current[0]);
    check_selected(previous[0]);
  }
  SECTION(
      "abandonment settles independently retained counts and selections after wrapper "
      "destruction") {
    auto last = rfdetr::make_rfdetr_runtime_backend(model_options);
    std::weak_ptr<const rfdetr::ClassArtifactAdmission> admitted = last->class_artifact();
    std::array<rfdetr::RfdetrOutputSelection, 1> selections;
    auto first = last->Run(input_buffer, annotations, selections, true);
    last->ReleaseAfterCompletion(std::move(first));
    auto first_count = annotations[0].count;
    const auto first_selection = selections[0];
    {
      auto abandoned = last->Run(input_buffer, annotations, selections, true, 1.F);
      last.reset();
      CHECK_FALSE(admitted.expired());
      CHECK(annotations[0].count.pending());
    }
    CHECK(admitted.expired());
    annotations[0].count.SettleAfterCompletion(2);
    first_count.SettleAfterCompletion(2);
    CHECK(annotations[0].count.value() == 0);
    CHECK(first_count.value() == 2);
    REQUIRE(selections[0].mask_logits);
    REQUIRE(first_selection.mask_logits);
    CHECK(first_selection.mask_logits->device_data != selections[0].mask_logits->device_data);
    check_selected(first_selection);
    check_selected(selections[0]);
  }
  SECTION("two-region destination admission and delivery") {
    auto pair_options = model_options;
    pair_options.artifacts.onnx_path = root / "pair.onnx";
    write_prediction_model(pair_options.artifacts.onnx_path, 2, true, {}, 2);
    auto batch_lane = rfdetr::make_rfdetr_runtime_backend(pair_options);
    auto pair_tensor = input.repeat({2, 1, 1, 1});
    const runtime::RuntimeTensorBuffer pair_input{
      pair_tensor.data_ptr(), pair_tensor.nbytes(), {4, {2, 3, 8, 8}}, input_buffer.element_type};
    AnalysisTestFrame first(stream), second(stream);
    for (auto* frame : {&first, &second})
      frame->Reserve(annotations[0].source_region, {2, 0, 2, 2});
    std::array outputs{first.output, second.output};
    std::array<rfdetr::RfdetrOutputSelection, 2> separate;
    SECTION(
        "direct writes reject malformed regions, trailing extents and undersized color storage "
        "before admission") {
      auto prior = batch_lane->Run(pair_input, outputs, separate, true);
      const auto generation = prior.generation();
      batch_lane->ReleaseAfterCompletion(std::move(prior));
      for (auto& output : outputs)
        output.count.SettleAfterCompletion(2);
      const std::array counts{outputs[0].count.device_view(), outputs[1].count.device_view()};
      const auto retained = separate;
      NativeInstallationFault fault{
        .stream = stream, .settle = cudaErrorIllegalAddress, .injected = true};
      {
        ScopedObservation binding{fault};
        const auto reject = [&](std::string_view reason) {
          try {
            static_cast<void>(batch_lane->Run(pair_input, outputs, separate, true));
            FAIL("invalid RF-DETR destinations produced a receipt");
          } catch (const std::invalid_argument& error) {
            CHECK(std::string_view(error.what()) == reason);
          }
          CHECK(fault.synchronizations == 0);
          for (std::size_t i = 0; i < outputs.size(); ++i) {
            CHECK(outputs[i].count.device_view() == counts[i]);
            CHECK(outputs[i].count.value() == 2);
            CHECK(outputs[i].proposals_available);
            CHECK(separate[i].custody == retained[i].custody);
            CHECK(separate[i].mask_logits == retained[i].mask_logits);
            CHECK(separate[i].query_indices == retained[i].query_indices);
          }
        };
        for (auto& output : outputs) {
          const auto width = output.source_region.width;
          output.source_region.width = 0;
          reject("RF-DETR prediction extent exceeds supported storage");
          output.source_region.width = std::numeric_limits<std::uint32_t>::max();
          reject("RF-DETR prediction extent exceeds supported storage");
          output.source_region.width = width;
          output.value_capacity = 0;
          reject("RF-DETR candidate limit exceeds supported signed indexing");
          output.value_capacity = 2;
          ++output.boxes_xyxy.shape.extents[1];
          reject("RF-DETR incompatible annotation plane: boxes_xyxy");
          --output.boxes_xyxy.shape.extents[1];
          --output.colors_rgb.capacity_bytes;
          reject("RF-DETR incompatible annotation plane: colors_rgb");
          ++output.colors_rgb.capacity_bytes;
        }
      }
      for (const auto& selection : separate)
        check_selected(selection);
      auto retry = batch_lane->Run(pair_input, outputs, separate, true, 1.F);
      CHECK(retry.generation() == generation + 1);
      batch_lane->ReleaseAfterCompletion(std::move(retry));
      for (auto& output : outputs) {
        output.count.SettleAfterCompletion(2);
        CHECK(output.count.value() == 0);
      }
    }
    SECTION("a later region's delivery failure withdraws the partial batch before retry") {
      for (bool deferred : {false, true}) {
        auto selections = deferred ? std::span<rfdetr::RfdetrOutputSelection>(separate)
                                   : std::span<rfdetr::RfdetrOutputSelection>{};
        --outputs[1].proposals_xyxy.capacity_bytes;
        CHECK_THROWS_WITH(batch_lane->Run(pair_input, outputs, selections, true),
                          Catch::Matchers::ContainsSubstring("proposal storage"));
        for (const auto& output : outputs) {
          CHECK(output.count.empty());
          CHECK_FALSE(output.proposals_available);
          CHECK_FALSE(output.masks_available);
        }
        for (const auto& selection : selections) {
          CHECK_FALSE(selection.custody);
          CHECK_FALSE(selection.mask_logits);
          CHECK(selection.query_indices.device_data == nullptr);
        }
        ++outputs[1].proposals_xyxy.capacity_bytes;
        auto retry = batch_lane->Run(pair_input, outputs, selections, true);
        batch_lane->ReleaseAfterCompletion(std::move(retry));
        for (auto& output : outputs) {
          output.count.SettleAfterCompletion(2);
          CHECK(output.count.value() == 2);
          CHECK(output.proposals_available);
          CHECK(output.masks_available == !deferred);
        }
        for (const auto& selection : selections)
          check_selected(selection);
      }
    }
    CHECK(batch_lane->Close() == runtime::kRuntimeSuccess);
  }
  SECTION("an issuing run orders a competing submission or close at the completion record") {
    const bool closing = GENERATE(false, true);
    auto trial = rfdetr::make_rfdetr_runtime_backend(model_options);
    std::array<rfdetr::RfdetrOutputSelection, 1> selections;
    const auto event = warm_selected(*trial, selections);
    test::TestGate recording("RF-DETR completion record");
    const auto deadline = 10s;
    auto issuing = test::launch_async([&] {
      NativeInstallationFault fault{
        .stream = stream,
        .injected = true,
        .event = event,
        .record = closing ? cudaSuccess : cudaErrorInvalidResourceHandle,
        .at_record = &recording};
      ScopedObservation binding{fault};
      return trial->Run(input_buffer, annotations, selections, true);
    });
    const test::AwaitedTestGate entered(recording, deadline);
    REQUIRE(annotations[0].count.pending());
    REQUIRE(selections[0].mask_logits);
    std::promise<void> competing;
    auto next = test::launch_async([&]() -> runtime::RuntimeStatus {
      competing.set_value();
      if (closing)
        return trial->Close();
      auto retry = trial->Run(input_buffer, annotations, selections, true, 1.F);
      trial->ReleaseAfterCompletion(std::move(retry));
      return runtime::kRuntimeSuccess;
    });
    const auto release = release_on_exit(recording);
    test::await_test_promise(competing, "competing RF-DETR operation", deadline);
    recording.Release();
    if (closing) {
      auto receipt = test::await_test_future(issuing, "issuing RF-DETR run", deadline);
      // Keep the receipt active for the concurrent Close.
      REQUIRE(test::await_test_future(next, "RF-DETR close during issue", deadline) ==
              runtime::kRuntimeSuccess);
      receipt.Abandon();
    } else {
      CHECK_CUDA_FAILURE(cudaErrorInvalidResourceHandle, "cudaEventRecord",
                         test::await_test_future(issuing, "failed RF-DETR record", deadline));
      REQUIRE(test::await_test_future(next, "RF-DETR retry following failed issue", deadline) ==
              runtime::kRuntimeSuccess);
    }
    trial.reset();
    annotations[0].count.SettleAfterCompletion(2);
    CHECK(annotations[0].count.value() == (closing ? 2U : 0U));
    check_selected(selections[0]);
  }
  SECTION("unregister serializes concurrent close and refuses reentry and new submissions") {
    struct CountRelease {
      test::TestGate gate{"RF-DETR count unregister"};
      rfdetr::RfdetrRuntimeBackend* lane{};
      std::atomic<unsigned> calls{};
      runtime::RuntimeStatus reentered{};
    } release;

    auto options = model_options;
    options.lane.registered_host_operations.context.context = &release;
    options.lane.registered_host_operations.unregister = [](void* opaque, void* address) {
      auto& releasing = *static_cast<CountRelease*>(opaque);
      if (++releasing.calls == 1) {
        releasing.reentered = releasing.lane->Close();
        releasing.gate.ArriveAndWait();
      }
      return cuMemHostUnregister(address);
    };
    auto trial = rfdetr::make_rfdetr_runtime_backend(options);
    release.lane = trial.get();
    run(*trial, false);
    annotations[0].count.Reset();
    // The second lane lends live destinations to the already-closing one.
    std::array<rfdetr::RfdetrOutputSelection, 1> selections;
    auto active = backend->Run(input_buffer, annotations, selections, true);
    const DestinationSnapshot retained_output{annotations[0], selections[0]};
    const auto deadline = 10s;
    auto first = test::launch_async([&] { return trial->Close(); });
    const test::AwaitedTestGate entered(release.gate, deadline);
    CHECK(release.reentered == cudaErrorNotReady);
    CHECK_THROWS(trial->Run(input_buffer, annotations, selections, false));
    std::promise<void> competing;
    auto second = test::launch_async([&] {
      competing.set_value();
      return trial->Close();
    });
    const auto unblock = release_on_exit(release.gate);
    test::await_test_promise(competing, "second RF-DETR close", deadline);
    release.gate.Release();
    CHECK(test::await_test_future(first, "RF-DETR count cleanup", deadline) ==
          runtime::kRuntimeSuccess);
    CHECK(test::await_test_future(second, "duplicate RF-DETR close", deadline) ==
          runtime::kRuntimeSuccess);
    CHECK(release.calls.load() == 1);
    CHECK_THROWS(trial->Run(input_buffer, annotations, selections, false));
    retained_output.Check();
    backend->ReleaseAfterCompletion(std::move(active));
    check_settled_selection(selections[0]);
  }
  SECTION(
      "failed physical observations preserve active storage and the first cause through close "
      "retry") {
    auto trial = rfdetr::make_rfdetr_runtime_backend(model_options);
    std::array<rfdetr::RfdetrOutputSelection, 1> selections;
    auto pending = trial->Run(input_buffer, annotations, selections, true);
    const DestinationSnapshot retained_output{annotations[0], selections[0]};
    NativeInstallationFault fault{
      .stream = stream,
      .injected = true,
      .event = reinterpret_cast<cudaEvent_t>(pending.completion_event()),
      .observe = cudaErrorIllegalAddress};
    ScopedObservation binding{fault};
    CHECK_CUDA_FAILURE(cudaErrorIllegalAddress, "runtime submission completion observation failed",
                       trial->ReleaseAfterCompletion(std::move(pending)));
    fault.observe = cudaErrorLaunchFailure;
    CHECK(trial->Close() == cudaErrorIllegalAddress);
    CHECK_CUDA_FAILURE(cudaErrorIllegalAddress, "unsettled runtime submission",
                       trial->Run(input_buffer, annotations, selections, false));
    retained_output.Check();
    CHECK(fault.observations == 2);
    binding.reset();
    REQUIRE(trial->Close() == runtime::kRuntimeSuccess);
    trial.reset();
    check_settled_selection(selections[0]);
  }
  SECTION(
      "a refused completion record retains issued count and selected mask reads through terminal "
      "settlement") {
    // CLEANUP-IGNORE: Independent completion-failure and abandonment tests retain their own fresh backend, weak admission and output selection.
    auto trial = rfdetr::make_rfdetr_runtime_backend(model_options);
    std::weak_ptr<const rfdetr::ClassArtifactAdmission> admitted = trial->class_artifact();
    std::array<rfdetr::RfdetrOutputSelection, 1> selections;
    const auto event = warm_selected(*trial, selections);
    test::TestGate recording("terminal RF-DETR record");
    test::CudaTestGate pending;
    const auto received_count = torch::empty({1}, cuda.dtype(at::kLong));
    const auto received_mask = torch::empty({1}, cuda);
    const auto deadline = 10s;
    NativeInstallationFault fault{.stream = stream,
                                  .injected = true,
                                  .event = event,
                                  .record = cudaErrorLaunchFailure,
                                  .at_record = &recording};
    auto issuing = test::launch_async([&] {
      ScopedObservation binding{fault};
      return trial->Run(input_buffer, annotations, selections, true);
    });
    const test::AwaitedTestGate entered(recording, deadline);
    REQUIRE(annotations[0].count.device_view());
    REQUIRE(selections[0].mask_logits);
    pending.hold(stream);
    const test::ScopedTestCleanup unblock{[&] { pending.release(); }};
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(received_count.data_ptr(),
                                       annotations[0].count.device_view(), sizeof(std::int64_t),
                                       cudaMemcpyDeviceToDevice, stream));
    MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(received_mask.data_ptr(),
                                       selections[0].mask_logits->device_data, sizeof(float),
                                       cudaMemcpyDeviceToDevice, stream));
    fault.settle = cudaErrorIllegalAddress;
    recording.Release();
    CHECK_CUDA_FAILURE(cudaErrorLaunchFailure, "cudaEventRecord",
                       test::await_test_future(issuing, "unsettled RF-DETR record", deadline));
    CHECK(annotations[0].count.empty());
    CHECK_FALSE(selections[0].custody);
    CHECK_FALSE(selections[0].mask_logits);
    CHECK(trial->Close() == cudaErrorLaunchFailure);
    trial.reset();
    CHECK_FALSE(admitted.expired());
    REQUIRE(cudaStreamQuery(stream) == cudaErrorNotReady);
    pending.release();
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
    CHECK(received_count.item<std::int64_t>() == 2);
    CHECK(received_mask.item<float>() == 1.F);
  }
  SECTION("failure after count publication retires storage and allows retry") {
    annotations[0].masks.shape.extents[2] = 3;
    CHECK_THROWS(backend->Run(input_buffer, annotations, {}, true));
    CHECK(annotations[0].count.empty());
    annotations[0].masks.shape.extents[2] = 2;
  }
  run(*backend, false);
  CHECK_FALSE(annotations[0].masks_available);
  CHECK(masks.eq(77).all().item<bool>());
  run(*backend, true);
  CHECK(annotations[0].masks_available);
  CHECK(masks[0].eq(1).all().item<bool>());
  CHECK(masks[1].eq(0).all().item<bool>());
  const auto produced = masks.clone();
  run(*backend, false);
  CHECK_FALSE(annotations[0].masks_available);
  CHECK(torch::equal(masks, produced));
  write_prediction_model(root / "bbox.onnx", 2, false);
  artifacts.onnx_path = root / "bbox.onnx";
  auto bbox_backend = rfdetr::make_rfdetr_runtime_backend(
      {.artifacts = artifacts,
       .backend = rfdetr::InferenceArtifactKind::Onnx,
       .lane = {.device = 0,
                .command_stream = {reinterpret_cast<std::uintptr_t>(stream), true},
                .static_resolution = 8,
                .maximum_detections = 2}});
  annotations[0].masks_available = true;
  run(*bbox_backend, false);
  CHECK_FALSE(annotations[0].masks_available);
  CHECK(torch::equal(masks, produced));
  for (const bool destination : {false, true}) {
    const auto saved = annotations[0].masks;
    if (!destination)
      annotations[0].masks = {};
    CHECK_THROWS_WITH(bbox_backend->Run(input_buffer, annotations, {}, true),
                      Catch::Matchers::ContainsSubstring("RF-DETR requested masks are absent"));
    CHECK_FALSE(annotations[0].masks_available);
    annotations[0].masks = saved;
    run(*bbox_backend, false);
  }
  // CLEANUP-IGNORE: An empty two-slot layout is an explicit shared input to distinct delivery and mask-demand cases, which retain separate artifact lifetimes.
  auto empty_layout = rfdetr::native_training_class_layout(class_data::ClassCatalog{});
  empty_layout.slots.resize(2, {rfdetr::ClassSlotRole::Unused, {}});
  artifacts.onnx_path = root / "empty.onnx";
  write_prediction_model(artifacts.onnx_path, 2, true, empty_layout);
  auto empty_backend = rfdetr::make_rfdetr_runtime_backend(
      {.artifacts = artifacts,
       .backend = rfdetr::InferenceArtifactKind::Onnx,
       .lane = {.device = 0,
                .command_stream = {reinterpret_cast<std::uintptr_t>(stream), true},
                .static_resolution = 8,
                .maximum_detections = 2}});
  // Caller storage may retain capacity even though this model has no eligible slots.
  const auto prior_boxes = boxes.clone();
  std::array<rfdetr::RfdetrOutputSelection, 1> selections;
  for (const bool retain_selection : {false, true}) {
    annotations[0].keypoints_available = true;
    annotations[0].masks_available = true;
    auto submission =
        empty_backend->Run(input_buffer, annotations,
                           retain_selection ? std::span<rfdetr::RfdetrOutputSelection>(selections)
                                            : std::span<rfdetr::RfdetrOutputSelection>{},
                           true);
    empty_backend->ReleaseAfterCompletion(std::move(submission));
    CHECK(annotations[0].count.value() == 0);
    CHECK(annotations[0].count.device_view() == nullptr);
    CHECK(annotations[0].count.empty());
    CHECK_FALSE(annotations[0].masks_available);
    CHECK_FALSE(annotations[0].keypoints_available);
    REQUIRE(annotations[0].class_catalog);
    CHECK(annotations[0].class_catalog->empty());
    CHECK(annotations[0].class_domain == class_data::ClassReferenceDomain::Foreground);
    CHECK(selections[0].query_indices.device_data == nullptr);
    CHECK_FALSE(selections[0].mask_logits);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
    CHECK(torch::equal(boxes, prior_boxes));
    CHECK(torch::equal(masks, produced));
  }
  // The admitted Live threshold only changes the selected valid prefix. Default
  // Run retains every prior detector/mask outcome and exact inclusive ties.
  const auto reference_scores = scores.to(torch::kCPU).contiguous();
  const auto* confidence = reference_scores.data_ptr<float>();
  for (const float threshold : {0.0F, confidence[0], confidence[1], 1.0F}) {
    auto submission = backend->Run(input_buffer, annotations, {}, false, threshold);
    backend->ReleaseAfterCompletion(std::move(submission));
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
    annotations[0].count.SettleAfterCompletion(annotations[0].value_capacity);
    CHECK(annotations[0].count.value() ==
          static_cast<std::uint32_t>((confidence[0] >= threshold) + (confidence[1] >= threshold)));
    CHECK(torch::equal(scores.to(torch::kCPU), reference_scores));
  }
  for (const float threshold : {-0.1F, 1.1F, std::numeric_limits<float>::quiet_NaN(),
                                std::numeric_limits<float>::infinity()})
    CHECK_THROWS_AS(backend->Run(input_buffer, annotations, {}, false, threshold),
                    std::invalid_argument);
  CHECK(empty_backend->Close() == runtime::kRuntimeSuccess);
  CHECK(bbox_backend->Close() == runtime::kRuntimeSuccess);
  CHECK(backend->Close() == runtime::kRuntimeSuccess);
}

TEST_CASE("encoded mask allowance counts emitted runs across masks",
          "[model][rfdetr][prediction]") {
  std::size_t remaining = 4U;
  std::array<rfdetr::EncodedMask, 3> masks;
  rfdetr::encode_mask_values_into(
      1U, 6U, masks[0], [](auto pixel) { return pixel % 2U == 0U; }, remaining);
  REQUIRE(masks[0].runs.size() == 3U);
  REQUIRE(masks[0].runs.capacity() > masks[0].runs.size());
  remaining -= masks[0].runs.size();
  rfdetr::encode_mask_values_into(1U, 6U, masks[1], [](auto) { return false; }, remaining);
  CHECK(masks[1].runs.empty());
  CHECK(masks[1].runs.capacity() == 0U);
  rfdetr::encode_mask_values_into(1U, 6U, masks[2], [](auto) { return true; }, remaining);
  remaining -= masks[2].runs.size();
  CHECK(remaining == 0U);
  CHECK_THROWS_AS(rfdetr::encode_mask_values_into(
                      1U, 1U, masks[1], [](auto) { return true; }, remaining),
                  std::invalid_argument);
}

TEST_CASE(
    "mask chunks account for model gather expansion device bools and registered host capacity",
    "[model][rfdetr][prediction]") {
  using rfdetr::SelectedMaskCapacity;
  const auto source_dominant = PredictionMaskChunk::Resolve(100, 1, 1, 1024, 1024, 4);
  CHECK(source_dominant.count == 2U);
  CHECK(source_dominant.capacity.Total() <= source_dominant.retained_limit);
  const auto half_precision = PredictionMaskChunk::Resolve(100, 1, 1, 1024, 1024, 2);
  CHECK(half_precision.count == 3U);
  CHECK(half_precision.capacity.Total() <= half_precision.retained_limit);
  const auto model_dominant = PredictionMaskChunk::Resolve(5000, 256, 256, 1, 1, 4);
  CHECK(model_dominant.count == 63U);
  CHECK(model_dominant.capacity.Total() <= model_dominant.retained_limit);
  CHECK_THROWS_AS(SelectedMaskCapacity::Resolve(5000, 256, 256, 1, 1, 4), std::invalid_argument);
  const auto exact = PredictionMaskChunk::Resolve(99, 1024, 1024, 1024, 1024, 4);
  CHECK(exact.count == 1U);
  const auto exact_bytes = rfdetr::SelectedMaskCapacity::Resolve(1, 1, 1, 2, 1398101, 4);
  CHECK(exact_bytes.Total() == rfdetr::kPredictionMaskChunkBytes);
  CHECK(PredictionMaskChunk::Resolve(2, 1, 1, 2, 1398101, 4).count == 1U);
  CHECK(PredictionMaskChunk::Resolve(2, 1, 2, 2, 1398101, 4).count == 1U);
  const auto oversized_one = PredictionMaskChunk::Resolve(2, 16384, 16384, 1, 1, 4);
  CHECK(oversized_one.count == 1U);
  CHECK(oversized_one.capacity.bytes[0] == rfdetr::kMaximumPredictionTensorBytes);
  CHECK(oversized_one.capacity.Total() <= oversized_one.retained_limit);
  CHECK_THROWS_AS(PredictionMaskChunk::Resolve(2, 16385, 16384, 1, 1, 4), std::invalid_argument);
  CHECK_THROWS_AS(
      PredictionMaskChunk::Resolve(2, 1, 1, std::numeric_limits<std::size_t>::max(), 2, 4),
      std::invalid_argument);
  CHECK_THROWS_AS(PredictionMaskChunk::Resolve(0, 1, 1, 1, 1, 4), std::invalid_argument);
  SelectedMaskCapacity overflow{{std::numeric_limits<std::size_t>::max(), 1U, 0U, 0U}};
  CHECK_THROWS_AS(overflow.Total(), std::invalid_argument);
}

TEST_CASE("selected mask workspace reuses allocation and resets dtype and shape high water",
          "[model][rfdetr][prediction]") {
  rfdetr::SelectedMaskWorkspace workspace;
  const auto queries =
      torch::tensor({0L, 1L}, torch::TensorOptions().dtype(at::kLong)).reshape({1, 2});
  auto logits = torch::ones({1, 2, 4, 4});
  auto masks = workspace.Materialize(logits, queries, 8, 8);
  const auto address = masks.data_ptr();
  CHECK(masks.all().item<bool>());
  masks = torch::Tensor{};
  CHECK(workspace.Materialize(logits, queries, 8, 8).data_ptr() == address);
  const auto first = workspace.RetainedCapacity(128U);
  CHECK(first.bytes == rfdetr::SelectedMaskCapacity::Resolve(2, 4, 4, 8, 8, 4).bytes);
  logits = -torch::ones({1, 2, 8, 8}, torch::TensorOptions().dtype(at::kHalf));
  CHECK_FALSE(workspace.Materialize(logits, queries, 4, 4).any().item<bool>());
  CHECK(workspace.RetainedCapacity(32U).bytes ==
        rfdetr::SelectedMaskCapacity::Resolve(2, 8, 8, 4, 4, 2).bytes);
  workspace.ResetSettled();
  CHECK(workspace.RetainedCapacity(0U).Total() == 0U);
}

TEST_CASE("raw preparation settles submitted tensor copies and reports unobservable work",
          kPredictionTags) {
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const auto stream = c10::cuda::getCurrentCUDAStream(0).stream();
  const auto source = torch::ones({2, 2}, torch::TensorOptions().device(torch::kCUDA));
  auto destination = torch::zeros_like(source);
  runtime::AnalysisAnnotationStorage annotation;
  std::string failure;
  rfdetr::PredictionRawPreparation raw(true, annotation, failure, stream);
  raw.Execute([&] {
    destination.copy_(source, true);
    annotation.masks.address = reinterpret_cast<std::uintptr_t>(destination.data_ptr());
    throw std::runtime_error("dense copy failure after submission");
  });
  CHECK_FALSE(raw.available());
  CHECK(annotation.masks.address == 0U);
  CHECK(destination.eq(1).all().item<bool>());
  rfdetr::PredictionRawPreparation unsafe(
      true, annotation, failure, stream, +[](cudaStream_t) { return cudaErrorUnknown; });
  // These are the exact allocations the session retains on the typed failure;
  // no replacement tensor stands in for an in-flight source or destination.
  const auto source_address = source.data_ptr();
  const auto destination_address = destination.data_ptr();
  CHECK_THROWS_AS(unsafe.Execute([&] {
    destination.copy_(source, true);
    annotation.masks.address = reinterpret_cast<std::uintptr_t>(destination.data_ptr());
    throw std::runtime_error("unobservable dense copy");
  }),
                  runtime::CudaOperationError);
  CHECK_FALSE(unsafe.available());
  CHECK(annotation.masks.address == 0U);
  CHECK(source.data_ptr() == source_address);
  CHECK(destination.data_ptr() == destination_address);
  // The fake settlement failure did not poison actual hardware. Finish the
  // real work before these test-owned allocations leave scope.
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
}

TEST_CASE(
    "compiled inference loader admits explicit readers beyond prefetch and retains default sizing",
    "[model][rfdetr][prediction][gpu][loader]") {
  namespace system = mmltk::common::system;
  const test::ScopedTempDir root("inference-loader-readers");
  // Three 12 MiB images provide three bounded gather chunks in one slot;
  // the fourth image also exercises the factory's retained partial batch.
  const data_test::FixtureSpec fixture{.root_dir = root.path().string(),
                                       .width = 1024,
                                       .height = 1024,
                                       .num_images = 4,
                                       .background_images = 4};
  data_test::create_synthetic_dataset(fixture);
  data_test::compile_existing_fixture(fixture);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const auto placement = gpu::resolve_device_execution(0, system::NumaTopology::Capture());
  rfdetr::PredictRequest execution;
  execution.source_transfer = data::SourceTransfer::H2d;
  execution.numa_node = placement.placement.numa_node;
  execution.cpu_affinity = system::format_cpu_list(placement.placement.cpus);
  const auto source = rfdetr::inference_detail::open_source(data_test::compiled_bin_path(fixture));
  std::atomic<std::size_t> admitted_readers{0U};
  const auto observe = observe_prediction_log([&](std::string_view payload) {
    if (payload.starts_with("event=execution.placement owner=compiled-read "))
      ++admitted_readers;
  });
  for (const auto [readers, prefetch] :
       std::array{std::pair{3, 1U}, std::pair{0, 1U}, std::pair{0, 2U}}) {
    CAPTURE(readers, prefetch, placement.placement.cpus.size());
    execution.workers = readers;
    admitted_readers = 0U;
    auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(
        rfdetr::DatasetBatchLease::kSourceRetirementCapacity);
    auto loader = rfdetr::inference_detail::make_loader(source, execution, 3U, prefetch, placement,
                                                        authority);
    const auto requested_readers = readers == 0 ? static_cast<int>(prefetch) : readers;
    CHECK(admitted_readers.load() ==
          static_cast<std::size_t>(system::clamp_worker_count_to_cpus(
              requested_readers, placement.placement.cpus.size(), 1, 1)));
    CHECK(authority->fact().reservations == 1U);
    CHECK(loader->num_batches() == 2U);
    std::size_t delivered = 0U;
    data::Batch batch;
    while (loader->next_batch(batch)) {
      CHECK(batch.annotation_views == nullptr);
      CHECK(batch.num_images == (delivered == 0U ? 3U : 1U));
      for (std::size_t image = 0U; image < batch.num_images; ++image)
        CHECK(batch.image_indices[image] == delivered + image);
      loader->wait_batch(batch);
      CHECK_FALSE(batch.image_custody.expired());
      delivered += batch.num_images;
      loader->release_batch(batch);
    }
    CHECK(delivered == 4U);
    loader->synchronize();
    loader.reset();
    CHECK(authority->fact().reservations == 0U);
    CHECK(authority->admission_open());
  }
  execution.workers = -1;
  CHECK_THROWS_WITH(rfdetr::inference_detail::make_loader(source, execution, 3U, 1U, placement),
                    "gather_workers must be non-negative");
}

TEST_CASE(
    "compiled prediction batch unwind closes shared source custody without losing the primary "
    "failure",
    "[model][rfdetr][prediction][gpu][custody]") {
  using data_test::FixtureSpec;
  const test::ScopedTempDir root("prediction-batch-custody");
  const FixtureSpec fixture{root.path().string(), "train", 4, 4, 2};
  data_test::create_synthetic_dataset(fixture);
  data_test::compile_existing_fixture(fixture);
  const test::ScopedTestStream stream_owner(0);
  const auto stream = stream_owner.get();
  const data::DatasetLoader::Config loading{
    .compiled_path = data_test::compiled_bin_path(fixture),
    .batch_size = 1U,
    .shuffle = false,
    .prefetch_factor = 2,
    .gather_workers = 1,
    .stage_annotations = false,
    .loading = data::data_loading_options(data::SourceTransfer::H2d)};
  enum class Release {
    Success,
    Status,
    DriverException
  };
  enum class Handoff {
    None,
    Rejected,
    Default,
    Lane,
    LaneToDefault,
    DefaultToLane
  };
  for (const auto [handoff, failure] : std::array{
         std::pair{Handoff::None, Release::Success}, std::pair{Handoff::Rejected, Release::Success},
         std::pair{Handoff::Lane, Release::Success}, std::pair{Handoff::Default, Release::Success},
         std::pair{Handoff::Default, Release::Status},
         std::pair{Handoff::Lane, Release::DriverException},
         std::pair{Handoff::LaneToDefault, Release::Status},
         std::pair{Handoff::DefaultToLane, Release::Success}})
    for (const bool explicit_release : {false, true}) {
      CAPTURE(handoff, failure, explicit_release);
      const auto expected_status = failure == Release::Status ? cudaErrorInvalidResourceHandle
                                   : failure == Release::DriverException ? cudaErrorUnknown
                                                                         : cudaSuccess;
      const bool unsafe = expected_status != cudaSuccess;
      auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(
          rfdetr::DatasetBatchLease::kSourceRetirementCapacity);
      static thread_local std::optional<cudaStream_t> recorded_consumer;
      static thread_local unsigned records;
      records = 0;
      static thread_local Release release;
      release = failure;
      recorded_consumer.reset();
      const auto record = +[](cudaEvent_t event, cudaStream_t value) -> cudaError_t {
        ++records;
        recorded_consumer = value;
        if (release == Release::DriverException)
          throw std::runtime_error("compiled driver restoration failure");
        const auto recorded = cudaEventRecord(event, value);
        if (release == Release::Success || recorded != cudaSuccess)
          return recorded;
        const auto status = cudaStreamSynchronize(value);
        return status == cudaSuccess ? cudaErrorInvalidResourceHandle : status;
      };
      auto config = loading;
      const bool producer_only = handoff == Handoff::None || handoff == Handoff::Rejected;
      if (producer_only)
        config.prefetch_factor = 1;
      auto loader = std::make_shared<data::DatasetLoader>(config, authority, record);
      std::weak_ptr<data::DatasetLoader> exact_loader = loader;
      data::Batch batch{};

      struct PrimaryFailure final : std::runtime_error {
        PrimaryFailure() : std::runtime_error("ordinary prediction failure") {}
      };

      bool primary_preserved = false;
      try {
        rfdetr::DatasetBatchLease transaction(loader, authority);
        CHECK_NOTHROW(transaction.Release());
        CHECK(authority->fact().reservations == 2U);
        CHECK(authority->admission_open());
        loader->begin_epoch();
        REQUIRE(loader->next_batch(batch));
        transaction.Adopt(batch);
        if (handoff == Handoff::Rejected) {
          rejected_batch_handoff = stream;
          const test::ScopedTestCleanup clear{[] { rejected_batch_handoff.reset(); }};
          try {
            transaction.Handoff(reinterpret_cast<std::uintptr_t>(stream));
            FAIL("compiled consumer handoff succeeded after its wait failed");
          } catch (const gpu::CudaError& error) {
            CHECK(error.status() == cudaErrorInvalidResourceHandle);
            CHECK(std::string_view(error.what()).contains("compiled image consumer handoff"));
          }
          CHECK_FALSE(rejected_batch_handoff.has_value());
        } else if (handoff != Handoff::None) {
          const auto first =
              handoff == Handoff::Default || handoff == Handoff::DefaultToLane ? nullptr : stream;
          transaction.Handoff(reinterpret_cast<std::uintptr_t>(first));
          if (handoff == Handoff::DefaultToLane || handoff == Handoff::LaneToDefault) {
            MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(first));
            transaction.AdoptOrderedConsumer(
                handoff == Handoff::LaneToDefault ? 0U : reinterpret_cast<std::uintptr_t>(stream));
          }
        }
        auto checkout = std::move(transaction);
        CHECK_NOTHROW(transaction.Release());
        CHECK(checkout.batch(*loader).lease_id == batch.lease_id);
        if (producer_only)
          CHECK_THROWS_AS(checkout.AdoptOrderedConsumer(0), std::logic_error);
        if (explicit_release) {
          if (unsafe) {
            try {
              checkout.Release();
              FAIL("unsettled consumer returned successfully");
            } catch (const runtime::CudaOperationError& error) {
              CHECK(error.status() == expected_status);
              CHECK(std::string_view(error.what())
                        .contains(failure == Release::Status
                                      ? "compiled image completion event"
                                      : "compiled driver restoration failure"));
            }
          } else
            checkout.Release();
          CHECK_NOTHROW(checkout.Release());
        }
        throw PrimaryFailure{};
      } catch (const PrimaryFailure&) {
        primary_preserved = true;
      }
      REQUIRE(primary_preserved);
      CHECK(records == (producer_only ? 0U : 1U));
      if (!producer_only) {
        REQUIRE(recorded_consumer.has_value());
        CHECK(
            *recorded_consumer ==
            (handoff == Handoff::Default || handoff == Handoff::LaneToDefault ? nullptr : stream));
      } else
        CHECK_FALSE(recorded_consumer.has_value());
      gpu::test_support::check_terminal_occupancy(*authority, unsafe);
      CHECK(authority->fact().first_failure == expected_status);
      CHECK(authority->fact().reservations == 1U);  // exact compiled stream still belongs to loader
      if (producer_only) {
        data::Batch next;
        REQUIRE(loader->next_batch(next));
        CHECK(next.slot_index == batch.slot_index);
        CHECK(next.lease_id != batch.lease_id);
        CHECK(next.image_indices[0] == 1U);
        loader->wait_batch(next);
        loader->release_batch(next);
      }
      loader->stop_workers();  // Idempotent after failed cleanup.
      if (failure == Release::Status) {
        try {
          (void)loader->next_batch(batch);
          FAIL("stopped source lost its physical CUDA failure");
        } catch (const gpu::CudaError& error) {
          CHECK(error.status() == expected_status);
        }
      } else if (failure == Release::DriverException) {
        CHECK_THROWS_WITH(loader->next_batch(batch), "compiled driver restoration failure");
      } else {
        CHECK_FALSE(loader->next_batch(batch));
      }
      loader.reset();
      CHECK(exact_loader.expired() == !unsafe);
      if (unsafe) {
        for (unsigned attempt = 0U; attempt < 4U; ++attempt) {
          CHECK_FALSE(authority->Reserve());
          CHECK_THROWS(data::DatasetLoader(loading, authority));
        }
        CHECK(authority->fact().occupancy == 1U);
        CHECK(authority->fact().reservations == 1U);
      } else {
        CHECK(authority->fact().reservations == 0U);
        data::DatasetLoader restarted(loading, authority);
      }
    }
  // Both workers own a reservation before either discovers that its consumer
  // cannot settle. Either record or the stopped-stream synchronization can fail.
  {
    auto authority = std::make_shared<gpu::TerminalCudaRetirementOwner>(2U);
    static thread_local unsigned records;
    auto loader = std::make_shared<data::DatasetLoader>(
        loading, nullptr, +[](cudaEvent_t, cudaStream_t) {
          ++records;
          return cudaErrorInvalidResourceHandle;
        });
    const std::weak_ptr exact_loader = loader;
    const std::weak_ptr mapping = loader->compiled_source();
    test::TestGate release("concurrent dataset checkout retirement");
    std::vector<std::future<std::pair<int, unsigned>>> workers;
    workers.reserve(2);
    const auto unblock = release_on_exit(release);
    for (unsigned lane = 0; lane < 2; ++lane) {
      rfdetr::DatasetBatchLease checkout(loader, authority);
      data::Batch batch;
      REQUIRE(loader->next_batch(batch));
      checkout.Adopt(batch);
      checkout.Handoff(reinterpret_cast<std::uintptr_t>(stream));
      workers.push_back(test::launch_async([lease = std::move(checkout), gate = release.receipt(),
                                            stream]() mutable {
        auto local = std::move(lease);
        records = 0;
        NativeInstallationFault stopped{stream, cudaSuccess, cudaErrorInvalidResourceHandle, true};
        ScopedObservation binding{stopped};
        gate.ArriveAndWait();
        int status = cudaSuccess;
        try {
          local.Release();
        } catch (const runtime::CudaOperationError& error) {
          status = error.status();
        }
        local.Release();
        return std::pair{status, records + stopped.synchronizations};
      }));
    }
    test::AwaitedTestGate ready(release, 2s, 2);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
    REQUIRE(authority->fact().reservations == 2U);
    release.Release();
    for (auto& worker : workers) {
      const auto [status, calls] =
          test::await_test_future(worker, "concurrent terminal loader cleanup");
      CHECK(status == cudaErrorInvalidResourceHandle);
      CHECK(calls == 1U);
    }
    CHECK(authority->fact().occupancy == 2U);
    CHECK(authority->fact().reservations == 0U);
    loader.reset();
    CHECK_FALSE(exact_loader.expired());
    CHECK_FALSE(mapping.expired());
  }
}

TEST_CASE("ONNX metadata survives simplification and same-path prediction rebind",
          "[model][rfdetr][layout][gpu]") {
  const auto root = test::make_temp_root("prediction-class-rebind");
  const test::ScopedTestCleanup files{[&] { std::filesystem::remove_all(root); }};
  const auto model = root / "rf-detr-nano.onnx", image = root / "frame.ppm";
  {
    std::ofstream file(image, std::ios::binary);
    file << "P6\n1 1\n255\n";
    file.put(127);
    file.put(0);
    file.put(0);
  }
  write_prediction_model(model);
  // CLEANUP-IGNORE: The CUDA stream and prediction request are independent owners with scenario-specific lifetimes; the match spans their unrelated setup.
  const test::ScopedTestStream stream_owner(0);
  const auto stream = stream_owner.get();
  rfdetr::PredictRequest request;
  request.source_kind = rfdetr::PredictSourceKind::ImageFiles;
  request.onnx_path = model;
  request.output_path = root / "predictions.json";
  request.resolution = 8;
  request.precision = rfdetr::ComputePrecision::Float32;
  request.include_masks = true;
  request.max_dets_per_image = 2;
  request.image_inputs = {{image, "frame", 7}};
  rfdetr::PredictionSession session;
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream), true};
  const auto raw_images = session
                              .Run(request, command,
                                   {.completed =
                                        [](const auto& record, auto, const auto&) {
                                          REQUIRE(record.detections.size() == 2);
                                          CHECK(record.detections[0].class_domain ==
                                                class_data::ClassReferenceDomain::RawOutputSlot);
                                          CHECK(record.detections[0].class_reference == 0);
                                        }})
                              .processed_images;
  CHECK(raw_images == 1);
  auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog({"first", "last"}));
  layout.slots.pop_back();
  layout.slots[0].foreground_index = 1;
  layout.slots[1].foreground_index = 0;
  layout.provenance = {rfdetr::ClassLayoutOrigin::Embedded, "explicit test producer", {}};
  write_prediction_model(model, 2, true, layout);
  CHECK(rfdetr::load_onnx_model_info(model).class_layout == layout);
  rfdetr::simplify_onnx_model_file(model);
  CHECK(rfdetr::load_onnx_model_info(model).class_layout == layout);
  const auto mapped_images = session
                                 .Run(request, command,
                                      {.completed =
                                           [](const auto& record, auto, const auto&) {
                                             REQUIRE(record.detections.size() == 2);
                                             CHECK(record.detections[0].class_domain ==
                                                   class_data::ClassReferenceDomain::Foreground);
                                             CHECK(record.detections[0].class_reference == 1);
                                             CHECK(record.detections[1].class_reference == 0);
                                             CHECK(record.detections[0].mask.area == 1);
                                             CHECK(record.detections[1].mask.area == 0);
                                           }})
                                 .processed_images;
  CHECK(mapped_images == 1);
  CHECK(session.Close() == runtime::kRuntimeSuccess);
}

TEST_CASE("ONNX output roles accept explicit producer names without shape guessing",
          "[model][rfdetr][layout][onnx]") {
  const test::ScopedTempDir root("rfdetr-named-output-roles");
  const auto path = root / "custom.onnx";
  const bool masks = GENERATE(false, true);
  write_prediction_model(path, 2, masks);
  auto model = read_fixture_graph(path);
  rename_and_reverse_prediction_outputs(model);
  write_fixture_graph(path, model);
  CHECK_THROWS(rfdetr::load_onnx_model_info(path));
  std::vector<rfdetr::RfdetrNamedOutputRole> roles;
  if (masks)
    roles.push_back({"producer_pred_masks", rfdetr::RfdetrOutputRole::Masks});
  roles.push_back({"producer_pred_boxes", rfdetr::RfdetrOutputRole::Boxes});
  roles.push_back({"producer_pred_logits", rfdetr::RfdetrOutputRole::Logits});
  const auto admitted = rfdetr::load_onnx_model_info(path, roles);
  CHECK(admitted.num_classes == 2);
  CHECK(admitted.num_queries == 2);
  CHECK(admitted.has_masks == masks);
  CHECK(admitted.resolved_roles.index<rfdetr::RfdetrOutputRole::Boxes>() == (masks ? 1U : 0U));
  CHECK(admitted.resolved_roles.index<rfdetr::RfdetrOutputRole::Logits>() == (masks ? 2U : 1U));
  REQUIRE(admitted.output_contract);
  CHECK(admitted.output_contract->task ==
        (masks ? rfdetr::ModelTask::Segmentation : rfdetr::ModelTask::Detection));
  CHECK_FALSE(admitted.class_layout);
  // CLEANUP-IGNORE: Two foreground slots are explicit inputs to distinct output-role mapping and retained descriptor identity cases.
  auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog({"cat", "dog"}));
  layout.slots.pop_back();
  const auto companion = std::filesystem::path(path.string() + ".classes.json");
  const auto descriptor = simplify_with_companion(path, companion, layout, roles);
  CHECK((rfdetr::rfdetr_output_roles(rfdetr::load_onnx_model_info(path, descriptor.output_roles)) ==
         descriptor.output_roles));
}

TEST_CASE("Same-path ONNX simplification rebinds authoritative companion layout and roles",
          "[model][rfdetr][layout][onnx]") {
  const test::ScopedTempDir root("onnx-companion-simplification");
  const auto path = root / "model.onnx";
  const auto companion = std::filesystem::path(path.string() + ".classes.json");
  write_prediction_model(path, 2, false);
  auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog({"dog", "cat"}));
  layout.slots.pop_back();
  layout.slots[0].foreground_index = 1;
  layout.slots[1].foreground_index = 0;
  const auto roles = rfdetr::rfdetr_output_roles(rfdetr::load_onnx_model_info(path));
  const auto descriptor = simplify_with_companion(path, companion, layout, roles);
  CHECK((descriptor.output_roles == roles));
  const auto info = rfdetr::load_onnx_model_info(path, descriptor.output_roles);
  CHECK(rfdetr::ClassArtifactAdmission(path).Resolve(info.num_classes, info.class_layout) ==
        layout);
  CHECK((rfdetr::rfdetr_output_roles(info) == roles));
  // Malformed graph serialization must preserve both admitted files on failure.
  {
    std::ofstream output(path, std::ios::trunc);
    output << "not a protobuf";
  }
  rfdetr::test_support::write_class_descriptor_fixture(
      companion, {1, io::sha256_hex(io::sha256_file(path)), layout, roles});
  const auto old_artifact = io::sha256_file(path), old_companion = io::sha256_file(companion);
  CHECK_THROWS(rfdetr::simplify_onnx_model_file(path));
  CHECK(io::sha256_file(path) == old_artifact);
  CHECK(io::sha256_file(companion) == old_companion);
}

TEST_CASE("Validation binds a consumed ONNX descriptor before TensorRT-only materialization",
          "[model][rfdetr][layout][gpu]") {
  const test::ScopedTempDir root("validation-source-descriptor");
  const data_test::FixtureSpec fixture{root.path().string(), "train", 8, 8, 8, 1, 0, true};
  data_test::create_synthetic_dataset(fixture);
  const auto categories =
      std::filesystem::path(data_test::dataset_dir(fixture)) / "categories.json";
  nlohmann::json catalog;
  {
    std::ifstream input(categories);
    input >> catalog;
  }
  catalog["classes"].erase(catalog["classes"].begin() + 2, catalog["classes"].end());
  for (int index = 3; index <= fixture.num_images; ++index) {
    auto filename = std::to_string(index);
    filename.insert(0U, 6U - filename.size(), '0');
    const auto path = std::filesystem::path(data_test::dataset_dir(fixture)) / fixture.split /
                      (filename + ".jsonl");
    nlohmann::json annotation;
    {
      std::ifstream input(path);
      input >> annotation;
    }
    annotation["class"] = index % 2 == 0 ? "person" : "ret";
    {
      std::ofstream output(path);
      output << annotation.dump() << '\n';
    }
  }
  {
    std::ofstream output(categories);
    output << catalog;
  }
  data_test::compile_existing_fixture(fixture);
  const auto source = root / "rf-detr-nano.onnx";
  write_prediction_model(source, 2, false);
  auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog({"person", "ret"}));
  layout.slots.pop_back();
  const auto descriptor = root / "selected.classes.json";
  const auto encoded = rfdetr::test_support::write_class_descriptor_fixture(
      descriptor, {1, io::sha256_hex(io::sha256_file(source)), layout});
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const auto stream = c10::cuda::getCurrentCUDAStream(0).stream();
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream), true};
  rfdetr::ValidateRequest request;
  request.onnx_path = source;
  request.class_layout_path = descriptor;
  request.compiled_path = data_test::compiled_bin_path(fixture);
  request.save_engine_path = root / "model.engine";
  request.eval_order = "tensorrt";
  request.resolution = 8;
  request.candidate_count = request.eval_max_dets = 2;
  request.limit_images = 1;
  request.precision = rfdetr::ComputePrecision::Float32;
  request.write_report_json = false;
  request.log_mode = rfdetr::ValidationLogMode::Quiet;
  request.source_transfer = data::SourceTransfer::H2d;
  rfdetr::ValidationSession session;
  const auto selected_digest = io::sha256_file(descriptor);
  {
    auto compile_request = request;
    compile_request.save_engine_path.clear();
    compile_request.eval_order = "onnx";
    compile_request.source_dir = data_test::dataset_dir(fixture);
    compile_request.split = fixture.split;
    compile_request.compiled_path = root / "validation-source.bin";
    compile_request.compile_workers = 1;
    for (const auto mode : {mmltk::backend::imaging::resample::ImageResizeMode::Stretch,
                            mmltk::backend::imaging::resample::ImageResizeMode::Letterbox}) {
      compile_request.compile_resize_mode = mode;
      const auto compiled_result = session.Run(compile_request, command);
      CHECK(compiled_result.processed_images == 1U);
      CHECK(data::CompiledDataset::open(compile_request.compiled_path).header().resize_mode ==
            mode);
      compile_request.recompile = true;
    }
    compile_request.recompile = false;
    compile_request.source_dir = root / "missing-source";
    CHECK(session.Run(compile_request, command).processed_images == 1U);
    compile_request.recompile = true;
    CHECK_THROWS(session.Run(compile_request, command));
    CHECK(data::CompiledDataset::open(compile_request.compiled_path).header().resize_mode ==
          mmltk::backend::imaging::resample::ImageResizeMode::Letterbox);
    compile_request.recompile = false;
    compile_request.compiled_path = root / "missing.bin";
    compile_request.source_dir.clear();
    CHECK_THROWS(session.Run(compile_request, command));
  }
  const auto only = session.Run(request, command);
  auto single_backend = request;
  single_backend.eval_order = "onnx";
  single_backend.save_engine_path.clear();
  check_delivery_retirement<rfdetr::ValidationSession>(
      [&](auto& active, const auto& authority, auto completed) {
        active.Run(
            single_backend, command,
            {.sample =
                 [&](rfdetr::ValidationSampleView sample) { completed(std::move(sample.pixels)); },
             .retirement = authority});
      },
      "validation session retirement failed");
  CHECK(only.eval_order == std::vector<std::string>{"tensorrt"});
  CHECK(only.limits.resolved_candidate_count == 2);
  CHECK(only.limits.resolved_eval_max_dets == 2);
  CHECK(only.processed_images == 1U);
  CHECK(only.backends.at("tensorrt").artifacts.preset_name == "rf-detr-nano");
  CHECK(only.backends.at("tensorrt").artifacts.class_layout == layout);
  const auto engine_descriptor =
      rfdetr::detail::read_class_descriptor(request.save_engine_path.string() + ".classes.json");
  CHECK(engine_descriptor.layout == layout);
  CHECK(only.backends.at("tensorrt").artifacts.input_path == request.save_engine_path);
  CHECK(only.backends.at("tensorrt").artifacts.artifact_sha256 ==
        engine_descriptor.artifact_sha256);
  CHECK(engine_descriptor.artifact_sha256 ==
        io::sha256_hex(io::sha256_file(request.save_engine_path)));
  {
    auto explicit_build = request;
    explicit_build.eval_order = "onnx,tensorrt";
    explicit_build.deployment =
        rfdetr::DeploymentBuild{.precision = rfdetr::DeploymentPrecision::Float32};
    explicit_build.deployment_backend = rfdetr::InferenceArtifactKind::TensorRt;
    explicit_build.save_engine_path = root / "explicit.engine";
    explicit_build.write_report_json = true;
    explicit_build.report_json_path = root / "deployment.json";
    const auto result = session.Run(explicit_build, command);
    const auto& imported = result.backends.at("onnx");
    const auto& built = result.backends.at("tensorrt");
    CHECK_FALSE(imported.requested);
    CHECK_FALSE(imported.model_info.deployment);
    REQUIRE(built.requested == explicit_build.deployment);
    REQUIRE(built.model_info.deployment);
    CHECK(imported.artifacts.input_path == explicit_build.onnx_path);
    CHECK(imported.artifacts.artifact_sha256 ==
          io::sha256_hex(io::sha256_file(explicit_build.onnx_path)));
    CHECK(built.artifacts.input_path == explicit_build.save_engine_path);
    CHECK(built.artifacts.artifact_sha256 ==
          io::sha256_hex(io::sha256_file(explicit_build.save_engine_path)));
    CHECK(built.artifacts.deployment == built.model_info.deployment);
    CHECK(built.model_info.deployment->precision == rfdetr::DeploymentPrecision::Float32);
    CHECK(built.model_info.deployment->recipe == rfdetr::kDeploymentRecipe);
    CHECK(built.model_info.deployment->calibration_rows == 0);
    rfdetr::write_validation_report(explicit_build, result);
    std::ifstream input(explicit_build.report_json_path);
    const auto backends = nlohmann::json::parse(input).at("backends");
    CHECK(backends.at("onnx").at("requested_deployment") == "as-supplied");
    CHECK(backends.at("onnx").at("deployment_request").is_null());
    CHECK(backends.at("onnx").at("deployment").is_null());
    CHECK(backends.at("tensorrt").at("requested_deployment") == "Float32");
    CHECK_FALSE(backends.at("tensorrt").at("deployment_request").contains("calibration"));
    CHECK(backends.at("tensorrt").at("deployment") ==
          nlohmann::json::parse(rfdetr::encode_deployment_fact(*built.model_info.deployment)));
    auto imported_engine = explicit_build;
    imported_engine.preset_name = "rf-detr-nano";
    imported_engine.tensorrt_path = built.artifacts.input_path;
    imported_engine.save_engine_path.clear();
    unsigned completed_backends = 0;
    CHECK_THROWS_WITH(
        session.Run(imported_engine, command,
                    {.sample = [&](rfdetr::ValidationSampleView) { ++completed_backends; }}),
        Catch::Matchers::ContainsSubstring("cannot be reconverted"));
    CHECK(completed_backends == 1);
    auto alternate = explicit_build;
    alternate.eval_order = "tensorrt";
    alternate.onnx_path = root / "alternate.onnx";
    alternate.preset_name = "rf-detr-nano";
    alternate.class_layout_path = root / "alternate.classes.json";
    alternate.save_engine_path = root / "alternate.engine";
    auto graph = read_fixture_graph(source);
    for (auto& value : *graph.mutable_graph()->mutable_initializer())
      if (value.name() == "pred_logits_values")
        value.set_float_data(0, 3.F);
    write_fixture_graph(alternate.onnx_path, graph);
    rfdetr::test_support::write_class_descriptor_fixture(
        alternate.class_layout_path,
        {1, io::sha256_hex(io::sha256_file(alternate.onnx_path)), layout});
    REQUIRE(session.Run(alternate, command).processed_images == 1U);
    const rfdetr::ClassArtifactAdmission replacement(alternate.save_engine_path);
    REQUIRE(replacement.file()->sha256 != io::sha256_file(explicit_build.save_engine_path));
    rfdetr::ValidationDelivery between;
    between.sample = [](auto) {
    };
    bool installed_replacement = false;
    between.samples_selected = [&](auto, auto) {
      rfdetr::ClassArtifactPublication(explicit_build.save_engine_path).PublishCopy(replacement);
      installed_replacement = true;
    };
    CHECK_THROWS(session.Run(explicit_build, command, between));
    REQUIRE(installed_replacement);
    rfdetr::RfdetrRuntimeBackendOptions direct{
      .backend = rfdetr::InferenceArtifactKind::TensorRt,
      .lane = {
        .device = 0, .command_stream = command, .static_resolution = 8, .maximum_detections = 2}};
    direct.artifacts.tensorrt_path = alternate.save_engine_path;
    const rfdetr::ClassArtifactAdmission original(alternate.onnx_path, alternate.class_layout_path);
    direct.selection.verify_sources = [&](std::stop_token token) {
      original.RequireNamedSourcesUnchanged(token);
    };
    auto retained = rfdetr::make_rfdetr_runtime_backend(direct);
    const auto installed_companion = rfdetr::class_companion_path(alternate.save_engine_path);
    const auto copy = root / "replacement-companion.json";
    std::filesystem::copy_file(installed_companion, copy);
    std::filesystem::rename(copy, installed_companion);
    CHECK_FALSE(retained->sources_match({}));
    CHECK_THROWS(retained->MakeLane(command));
    CHECK(retained->Close() == runtime::kRuntimeSuccess);
  }
  for (const auto order : {"onnx,tensorrt", "tensorrt,onnx"}) {
    request.eval_order = order;
    const auto mixed = session.Run(request, command);
    CHECK(mixed.eval_order.front() == std::string(order).substr(0, std::string(order).find(',')));
    CHECK(mixed.processed_images == 2U);
    CHECK(mixed.delta_tensorrt_minus_onnx.has_value());
    CHECK(mixed.backends.at("onnx").artifacts.class_layout == layout);
    CHECK(mixed.backends.at("tensorrt").artifacts.class_layout == layout);
  }
  {
    auto mixed = request;
    mixed.eval_order = "onnx,tensorrt";
    mixed.tensorrt_path = request.save_engine_path;
    mixed.save_engine_path.clear();
    mixed.preset_name = "rf-detr-nano";
    rfdetr::ValidationSession fresh;
    std::stop_source stop;
    FirstLaneSourceFence second{.stop_on_wait = &stop};
    const auto interrupted = fresh.Run(
        mixed, command, {.stop = stop.get_token(), .progress = [&](auto processed, auto total) {
                           REQUIRE(processed == total);
                           FirstLaneSourceFence::active = &second;
                         }});
    REQUIRE(second.waits == 1);
    REQUIRE(interrupted.cancelled);
    CHECK(interrupted.eval_order == std::vector<std::string>{"onnx", "tensorrt"});
    CHECK(interrupted.processed_images == 1);
    const auto& first = interrupted.backends.at("onnx");
    CHECK(first.timing.images == 1);
    CHECK(first.summary.bbox.available);
    CHECK_FALSE(first.details.empty());
    const auto& unstarted = interrupted.backends.at("tensorrt");
    const rfdetr::EvalSummary empty_summary{};
    CHECK(unstarted.timing.images == 0);
    CHECK(unstarted.summary == empty_summary);
    CHECK(interrupted.limits.resolved_candidate_count == first.summary.model_detection_budget);
    CHECK(interrupted.limits.resolved_candidate_count == mixed.candidate_count);
    CHECK(unstarted.details.empty());
    CHECK_FALSE(unstarted.class_catalog);
  }
  request.eval_order = "onnx";
  {
    auto automatic = request;
    automatic.save_engine_path.clear();
    automatic.candidate_count = 0;
    automatic.eval_max_dets = 0;
    const auto resolved = session.Run(automatic, command);
    CHECK(resolved.limits.resolved_candidate_count == 300);
    CHECK(resolved.limits.resolved_eval_max_dets == 500);
    CHECK(resolved.backends.at("onnx").artifacts.config.num_select == 300);
    CHECK(resolved.backends.at("onnx").artifacts.source_num_select == 300);
  }
  const auto original = data::CompiledDataset::open(request.compiled_path);
  std::optional<rfdetr::EvalSummary> reference_metrics;
  for (const auto [depth, population] :
       std::array{std::pair{1U, 5U}, std::pair{2U, 5U}, std::pair{4U, 5U}, std::pair{2U, 3U},
                  std::pair{2U, 7U}}) {
    CAPTURE(depth, population);
    request.limit_images = population;
    std::vector<std::uint32_t> chosen, captured;
    std::size_t selections = 0U;
    auto sampled_request = request;
    sampled_request.save_engine_path.clear();
    sampled_request.prefetch_factor = depth;
    sampled_request.workers = 1;
    sampled_request.lanes = depth == 1 ? 1 : 3;
    sampled_request.batch_size = 100;  // ONNX declares a static batch of one.
    sampled_request.compiled_path = root / "admitted.bin";
    std::filesystem::create_hard_link(request.compiled_path, sampled_request.compiled_path);
    std::array<unsigned, 4> reads{};
    unsigned reader_admissions = 0, label_ranges = 0;
    const auto observe = observe_prediction_log([&](std::string_view line) {
      if (line.starts_with("event=execution.placement owner=compiled-read "))
        ++reader_admissions;
      if (line.starts_with("event=compiled.stream.range ") && line.contains(" section=labels "))
        ++label_ranges;
      if (line.starts_with("event=compiled.stream.read "))
        for (std::size_t slot = 0; slot < reads.size(); ++slot)
          if (line.contains(" slot=" + std::to_string(slot) + " "))
            ++reads[slot];
    });
    const auto sampled = session.Run(
        sampled_request, command,
        {
          .mask_metrics = false,
          .samples_selected =
              [&](auto indices, auto) {
                ++selections;
                chosen.assign(indices.begin(), indices.end());
                REQUIRE(std::filesystem::remove(sampled_request.compiled_path));
              },
          .sample =
              [&](rfdetr::ValidationSampleView sample) {
                CHECK(sample.annotations.class_catalog);
                CHECK_FALSE(sample.ground_truth.empty());
                const auto slot = static_cast<std::uint32_t>(sample.prediction.dataset_index);
                check_compiled_prediction_pixels(sample.pixels, original, slot);
                const auto expected_labels = original.image_labels(slot);
                REQUIRE(sample.ground_truth.size() == expected_labels.size());
                for (std::size_t label = 0; label < expected_labels.size(); ++label) {
                  const auto& packed = expected_labels[label];
                  CHECK(sample.ground_truth[label].class_reference == packed.class_id);
                  CHECK(sample.ground_truth[label].bbox_xyxy ==
                        std::array<float, 4>{float(packed.bbox_x1), float(packed.bbox_y1),
                                             float(packed.bbox_x2), float(packed.bbox_y2)});
                }
                captured.push_back(slot);
              },
        });
    CHECK(reader_admissions ==
          1);  // One real one-worker ring, including the static-batch override.
    CHECK(label_ranges == 0);
    CHECK(std::count_if(reads.begin(), reads.end(), [](unsigned count) { return count != 0; }) ==
          depth);
    CHECK(std::accumulate(reads.begin(), reads.end(), 0U) == population);
    if (population == 5) {
      const auto& summary = sampled.backends.at("onnx").summary;
      if (!reference_metrics)
        reference_metrics = summary;
      CHECK(summary == *reference_metrics);
    }
    CHECK(selections == 1U);
    CHECK(chosen.size() == std::min<std::size_t>(6U, population));
    CHECK(std::ranges::adjacent_find(chosen) == chosen.end());
    CHECK(chosen.back() < population);
    CHECK(captured == chosen);
    CHECK(sampled.processed_images == population);
    CHECK_FALSE(sampled.backends.at("onnx").summary.mask);
    CHECK_FALSE(sampled.backends.at("onnx").details.empty());
  }
  std::stop_source cancelled;
  const auto partial = session.Run(
      request, command, {.stop = cancelled.get_token(), .progress = [&](auto processed, auto) {
                           if (processed == 1U)
                             cancelled.request_stop();
                         }});
  CHECK(partial.cancelled);
  CHECK(partial.processed_images == 1U);
  CHECK(partial.backends.at("onnx").timing.images == 1U);
  request.limit_images = 1U;
  auto prefix_request = request;
  prefix_request.save_engine_path.clear();
  const auto prefix = session.Run(prefix_request, command);
  const auto& accepted = partial.backends.at("onnx");
  const auto& expected = prefix.backends.at("onnx");
  CHECK(accepted.summary == expected.summary);
  REQUIRE(accepted.details.size() == expected.details.size());
  for (std::size_t index = 0; index < expected.details.size(); ++index) {
    CHECK(accepted.details[index].ground_truth_count == expected.details[index].ground_truth_count);
    CHECK(accepted.details[index].precision_curve == expected.details[index].precision_curve);
  }
  CHECK(io::sha256_file(descriptor) == selected_digest);
  const auto preserved = io::sha256_file(request.save_engine_path);
  auto unrelated = rfdetr::decode_class_descriptor(encoded);
  unrelated.artifact_sha256 = std::string(64, '0');
  rfdetr::test_support::write_class_descriptor_fixture(descriptor, unrelated);
  CHECK_THROWS_AS(session.Run(request, command), std::invalid_argument);
  CHECK(io::sha256_file(request.save_engine_path) == preserved);
  CHECK(session.Close() == runtime::kRuntimeSuccess);
}

TEST_CASE("Stopped synchronous export engine and validation skip production and preserve bundles",
          "[model][rfdetr][layout][cancellation]") {
  const test::ScopedTempDir root("rfdetr-stopped-producers");
  const auto output = root / "previous.model";
  const auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog({"cat"}));
  const rfdetr::test_support::ClassArtifactFixture bundle(output, "previous complete artifact",
                                                          layout);
  std::stop_source source;
  source.request_stop();
  rfdetr::ExportOnnxRequest export_request;
  export_request.deployment.precision = rfdetr::DeploymentPrecision::Float32;
  export_request.weights_path = root / "not-opened.pt";
  export_request.output_path = output;
  rfdetr::ExportOnnxSession exporter;
  CHECK_NOTHROW(exporter.Run(export_request, {}, source.get_token()));
  rfdetr::BuildEngineRequest engine;
  engine.onnx_path = root / "not-opened.onnx";
  engine.output_path = output;
  CHECK_NOTHROW(rfdetr::build_tensorrt_engine(engine, {}, {}, source.get_token()));
  rfdetr::ValidateRequest validation;
  validation.onnx_path = engine.onnx_path;
  validation.class_layout_path = root / "not-opened.classes.json";
  validation.compiled_path = root / "not-opened.bin";
  validation.save_engine_path = output;
  validation.eval_order = "tensorrt";
  rfdetr::ValidationSession validator;
  const auto result = validator.Run(validation, {}, {.stop = source.get_token()});
  CHECK(result.cancelled);
  CHECK(result.processed_images == 0U);
  CHECK(result.backends.empty());
  bundle.CheckPreserved();
}

TEST_CASE("ONNX inspection completes against its retained descriptor proof",
          "[model][rfdetr][layout][onnx]") {
  const test::ScopedTempDir root("onnx-retained-descriptor");
  const auto path = root / "model.onnx";
  const auto companion = std::filesystem::path(path.string() + ".classes.json");
  write_prediction_model(path, 2, false);
  // CLEANUP-IGNORE: Two foreground slots are explicit inputs to distinct output-role mapping and retained descriptor identity cases.
  auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog({"cat", "dog"}));
  layout.slots.pop_back();
  const auto encoded = rfdetr::test_support::write_class_descriptor_fixture(
      companion, {1, io::sha256_hex(io::sha256_file(path)), layout});
  const rfdetr::ClassArtifactAdmission admission(path);
  const auto info = rfdetr::load_onnx_model_info(path, admission.output_roles());
  CHECK(admission.Resolve(info.num_classes, info.class_layout) == layout);
  SECTION("selected companion aliases keep the explicit and adjacent evidence") {
    const auto alias = root / "classes.json";
    std::filesystem::create_symlink(companion, alias);
    const auto retained = rfdetr::inspect_onnx_artifact(
        std::make_shared<const rfdetr::ClassArtifactAdmission>(path, alias));
    CHECK(retained.model.class_layout == layout);
    CHECK(retained.evidence.proof->companion_digest() ==
          retained.evidence.proof->descriptor_digest());
    std::filesystem::remove(alias);
    CHECK_THROWS(retained.evidence.RequireNamedSourcesUnchanged({}));
    CHECK_NOTHROW(admission.RequireUnchanged());
  }
  SECTION("replacement after loading rejects the original parsed facts") {
    const auto replacement = root / "replacement.json";
    {
      std::ofstream output(replacement);
      output << encoded;
    }
    std::filesystem::rename(replacement, companion);
    CHECK_THROWS(admission.Resolve(info.num_classes, info.class_layout));
  }
  SECTION("stop after loading rejects completion without changing the source") {
    std::stop_source source;
    source.request_stop();
    CHECK_THROWS_AS(admission.Resolve(info.num_classes, info.class_layout, source.get_token()),
                    rfdetr::ArtifactPublicationCancelled);
    CHECK_NOTHROW(admission.RequireUnchanged());
  }
}

TEST_CASE("Analysis counts validate complete products and settled capacity",
          "[model][rfdetr][prediction]") {
  runtime::AnalysisValueCount count;
  CHECK(count.empty());
  CHECK(count.valid(0));
  CHECK_NOTHROW(count.SettleAfterCompletion(0));
  count.SetKnown(3, 4);
  CHECK(count.value() == 3);
  CHECK_FALSE(count.pending());
  CHECK_FALSE(count.valid(2));
  CHECK_THROWS(count.SetKnown(5, 4));
  CHECK(count.value() == 3);
  auto host = std::make_shared<std::int64_t>(2);
  const auto publish = [&](const std::int64_t* device, std::int64_t* completed,
                           std::shared_ptr<void> custody, std::size_t capacity) {
    count.PublishPending(device, completed, std::move(custody), capacity);
  };
  CHECK_THROWS(publish(nullptr, host.get(), host, 4));
  CHECK_THROWS(publish(host.get(), nullptr, host, 4));
  CHECK_THROWS(publish(host.get(), host.get(), {}, 4));
  CHECK_THROWS(publish(host.get(), host.get(), host, 0));
  CHECK(count.value() == 3);
  publish(host.get(), host.get(), host, 4);
  CHECK(count.pending());
  CHECK(count.value() == 0);
  CHECK_FALSE(count.empty());
  CHECK(count.valid(4));
  CHECK_FALSE(count.valid(0));
  for (const auto invalid : {-1L, 5L}) {
    *host = invalid;
    CHECK_THROWS(count.SettleAfterCompletion(4));
    CHECK(count.pending());
    CHECK(count.value() == 0);
  }
  *host = 4;
  count.SettleAfterCompletion(4);
  CHECK(count.value() == 4);
  CHECK_FALSE(count.pending());
  CHECK_THROWS(count.SettleAfterCompletion(3));
  const auto retained = count;
  count.Reset();
  CHECK(count.empty());
  CHECK(count.device_view() == nullptr);
  CHECK(retained.value() == 4);
  count.SetKnown(0, 0);
  CHECK(count.empty());
}

TEST_CASE("Prediction counts settle at readback and retain exact device custody", kPredictionTags) {
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  std::shared_ptr<rfdetr::PredictionCountStorage> storage;
  runtime::AnalysisAnnotationStorage output{.value_capacity = 4};
  const auto publish = [&](const torch::Tensor& value, int device) {
    output.count.Reset();
    rfdetr::PredictionCountStorage::Prepare(storage, 1U, device);
    storage->Publish(0U, value, output);
  };
  const auto options = torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA, 0);
  publish(torch::tensor({2L}, options), 0);
  CHECK(output.count.value() == 0);
  CHECK(output.count.pending());
  auto previous = output;
  auto first_storage = std::weak_ptr(storage);
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(c10::cuda::getCurrentCUDAStream(0).stream()));
  output.count.SettleAfterCompletion(output.value_capacity);
  CHECK(output.count.value() == 2);
  publish(torch::tensor({0L}, options), 0);
  CHECK(storage != first_storage.lock());
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(c10::cuda::getCurrentCUDAStream(0).stream()));
  output.count.SettleAfterCompletion(output.value_capacity);
  previous.count.SettleAfterCompletion(previous.value_capacity);
  CHECK(output.count.value() == 0);
  CHECK(previous.count.value() == 2);
  CHECK(previous.count.device_view() != output.count.device_view());
  previous.count.Reset();
  CHECK(first_storage.expired());
  const auto reusable = storage.get();
  publish(torch::tensor({1L}, options), 0);
  CHECK(storage.get() == reusable);
  // Abandoning the published view cannot free the execution owner's queued copy.
  output.count.Reset();
  CHECK(storage.use_count() == 1);
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(c10::cuda::getCurrentCUDAStream(0).stream()));
  for (const auto invalid : {-1L, 5L}) {
    publish(torch::tensor({invalid}, options), 0);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(c10::cuda::getCurrentCUDAStream(0).stream()));
    CHECK_THROWS(output.count.SettleAfterCompletion(output.value_capacity));
    CHECK(output.count.pending());
  }
  output.count.Reset();
  CHECK_THROWS(publish(torch::Tensor{}, 0));
  CHECK_THROWS(publish(torch::zeros({2}, options), 0));
  CHECK_THROWS(publish(torch::zeros({1}, options.dtype(at::kFloat)), 0));
  CHECK_THROWS(publish(torch::zeros({1}, options.device(torch::kCPU)), 0));
  CHECK_THROWS(publish(torch::zeros({1, 1}, options), 0));
  CHECK_THROWS(publish(torch::zeros({1}, options), 1));
  CHECK(output.count.empty());
  REQUIRE(storage->ReleaseSettled() == CUDA_SUCCESS);
  CHECK(storage->ReleaseSettled() == CUDA_SUCCESS);
}

TEST_CASE("Retained analysis count capacity is admitted before TensorRT installation",
          "[model][rfdetr][prediction][dma_fault]") {
  const auto install = [](std::size_t slots) {
    rfdetr::ResolvedInferenceArtifact artifact{};
    artifact.kind = rfdetr::InferenceArtifactKind::TensorRt;
    return rfdetr::install_rfdetr_runtime_backend(
        artifact, {}, {.command_stream = {0, true}, .retained_count_slots = slots});
  };
  CHECK_THROWS_AS(install(std::numeric_limits<std::size_t>::max()), std::overflow_error);
  CHECK_THROWS_WITH(install(63U), "terminal CUDA retirement capacity is outside the fixed bound");
}

TEST_CASE(
    "Pending analysis readback settles only the completed replay and observes successful transfers",
    kPredictionTags) {
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const auto stream = c10::cuda::getCurrentCUDAStream(0).stream();
  const auto lane = reinterpret_cast<std::uintptr_t>(stream);
  auto* previous = runtime::AnalysisActivity::current;
  runtime::AnalysisActivity outer, inner;
  {
    const runtime::AnalysisActivity::Scope recording(&outer);
    runtime::CapturedAnalysis captured;
    captured.product.value_capacity = 3;
    CHECK(captured.EnqueueCountReadback(lane) == cudaErrorInvalidValue);
    std::shared_ptr<rfdetr::PredictionCountStorage> storage;
    rfdetr::PredictionCountStorage::Prepare(storage, 1, 0);
    auto count =
        torch::zeros({1}, torch::TensorOptions().device(torch::kCUDA, 0).dtype(torch::kInt64));
    storage->Publish(0, count, captured.product, rfdetr::CountReadback::Replay);
    captured.product.value_capacity = 0;
    CHECK(captured.EnqueueCountReadback(lane) == cudaErrorInvalidValue);
    captured.product.value_capacity = 3;
    CHECK(outer.count_registrations == 1);
    CHECK(outer.count_readback_bytes == 0);
    const auto replay = [&](std::size_t value) {
      count.fill_(static_cast<std::int64_t>(value));
      REQUIRE(captured.EnqueueCountReadback(lane) == runtime::kRuntimeSuccess);
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
      auto completed = captured;
      completed.product.count.SettleAfterCompletion(completed.product.value_capacity);
      CHECK(completed.product.count.value() == value);
      CHECK(completed.EnqueueCountReadback(lane) == cudaErrorInvalidValue);
      CHECK(captured.product.count.pending());
      return completed.product.count;
    };
    {
      const runtime::AnalysisActivity::Scope nested(&inner);
      const auto first = replay(1);
      {
        const runtime::AnalysisActivity::Scope disabled(nullptr);
        CHECK(runtime::AnalysisActivity::current == nullptr);
        replay(3);
      }
      CHECK(first.value() == 1);
      CHECK(runtime::AnalysisActivity::current == &inner);
      CHECK(inner.count_readback_bytes == sizeof(std::int64_t));
    }
    CHECK(runtime::AnalysisActivity::current == &outer);
    replay(0);
    CHECK(outer.count_readback_bytes == sizeof(std::int64_t));
    runtime::AnalysisActivity measured;
    for (const auto rows : {0U, 2U, 3U}) {
      runtime::AnalysisActivity frame;
      {
        const runtime::AnalysisActivity::Scope observation(&frame);
        CHECK(replay(rows).value() == rows);
      }
      measured += frame;
    }
    runtime::visit_analysis_activity(measured, [](std::string_view name, auto value) {
      CHECK(value == (name == "count_readback_bytes" ? 3 * sizeof(std::int64_t) : 0));
    });
    CHECK(measured.count_readback_bytes == 3 * sizeof(std::int64_t));
    CHECK(outer.count_readback_bytes == sizeof(std::int64_t));
    captured.product.count.Reset();
    CHECK(storage->ReleaseSettled() == CUDA_SUCCESS);
  }
  CHECK(runtime::AnalysisActivity::current == previous);
}

TEST_CASE("batch counts share one registered extent independently of batch size", kPredictionTags) {
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  auto retirement = std::make_shared<gpu::TerminalCudaRetirementOwner>(2U);
  std::shared_ptr<rfdetr::PredictionCountStorage> storage;
  constexpr std::size_t batch = 129U;
  runtime::AnalysisActivity activity;
  const runtime::AnalysisActivity::Scope recording(&activity);
  rfdetr::PredictionCountStorage::Prepare(storage, batch, 0, retirement);
  std::vector<runtime::AnalysisAnnotationStorage> outputs(batch);
  const auto count =
      torch::ones({1}, torch::TensorOptions().dtype(torch::kInt64).device(torch::kCUDA, 0));
  for (std::size_t index = 0; index < batch; ++index) {
    outputs[index].value_capacity = 1;
    storage->Publish(index, count, outputs[index]);
  }
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(c10::cuda::getCurrentCUDAStream(0).stream()));
  CHECK(retirement->fact().reservations == 1U);
  for (auto& output : outputs) {
    output.count.SettleAfterCompletion(1U);
    CHECK(output.count.value() == 1U);
  }
  CHECK(storage->ReleaseSettled() == CUDA_ERROR_NOT_READY);
  const auto* original = storage.get();
  CHECK_THROWS_WITH(rfdetr::PredictionCountStorage::Prepare(storage, batch, 0, retirement),
                    "terminal CUDA custody reservation refused before resource allocation");
  CHECK(storage.get() == original);
  CHECK(retirement->fact().reservations == 1U);
  CHECK(activity.count_registrations == 1U);
  CHECK(activity.count_readback_bytes == batch * sizeof(std::int64_t));
  auto escaped = outputs.back().count;
  outputs.clear();
  CHECK(rfdetr::PredictionCountStorage::ReleaseOwner(storage, retirement.get()) == CUDA_SUCCESS);
  CHECK_FALSE(storage);
  CHECK(escaped.value() == 1U);
  CHECK(retirement->fact().reservations == 1U);
  escaped.Reset();
  CHECK(retirement->fact().reservations == 0U);
  CHECK(retirement->admission_open());
  rfdetr::PredictionCountStorage::Prepare(storage, batch, 0, retirement);
  CHECK(activity.count_registrations == 2U);
  CHECK(storage->ReleaseSettled() == CUDA_SUCCESS);
  CHECK(rfdetr::PredictionCountStorage::ReleaseOwner(storage, retirement.get()) == CUDA_SUCCESS);
  CHECK_FALSE(storage);
  CHECK(rfdetr::PredictionCountStorage::ReleaseOwner(storage, retirement.get()) == CUDA_SUCCESS);
  CHECK(retirement->fact().reservations == 0U);
}

TEST_CASE("Analysis providers distinguish empty known and pending counts",
          "[model][rfdetr][prediction]") {
  class Provider final : public runtime::AnalysisProvider {
  public:
    std::size_t calls = 0;
    bool asynchronous = false;
    bool advertise_masks = false;
    bool fail = false;
    bool retired = false;
    std::stop_source* cancel = nullptr;

  private:
    std::shared_ptr<std::int64_t> host_ = std::make_shared<std::int64_t>(1);
    runtime::AnalysisAnnotationStorage* output_ = nullptr;

    ProviderWorkResult DoAnalyze(const runtime::AnalysisRequest& request) noexcept override {
      ++calls;
      output_ = &request.annotations.front();
      output_->masks_available = advertise_masks;
      if (asynchronous)
        output_->count.PublishPending(host_.get(), host_.get(), host_, output_->value_capacity);
      else
        output_->count.SetKnown(output_->value_capacity, output_->value_capacity);
      if (cancel)
        cancel->request_stop();
      if (fail)
        return {.identity = request.identity,
                .terminal = runtime::AnalysisTerminal::DependencyFailure};
      return {.identity = request.identity,
              .terminal = runtime::AnalysisTerminal::Completed,
              .completed_ns = 1,
              .output_count = 1,
              .completion = request.source_ready};
    }

    runtime::RuntimeStatus ObserveCompletion(const runtime::AnalysisCompletion&) noexcept override {
      return runtime::kRuntimeSuccess;
    }

    runtime::RuntimeStatus RetireIssuedWork(const ProviderWorkResult&) noexcept override {
      retired = true;
      output_->count.Reset();
      return runtime::kRuntimeSuccess;
    }

    runtime::RuntimeStatus DoShutdown() noexcept override { return runtime::kRuntimeSuccess; }
  };

  const runtime::AnalysisRegion region{.width = 1, .height = 1};
  runtime::AnalysisAnnotationStorage output{
    .source_region = region,
    .value_capacity = 1,
    .boxes_xyxy = {.address = 1, .capacity_bytes = 16, .shape = {.rank = 2, .extents = {1, 4}}},
    .class_references = {.address = 1,
                         .capacity_bytes = 4,
                         .shape = {.rank = 1, .extents = {1}},
                         .element_type = runtime::AnalysisElementType::Int32},
    .confidences = {.address = 1, .capacity_bytes = 4, .shape = {.rank = 1, .extents = {1}}},
    .colors_rgb = {.address = 1,
                   .capacity_bytes = 3,
                   .shape = {.rank = 2, .extents = {1, 3}},
                   .element_type = runtime::AnalysisElementType::Uint8}};
  const runtime::AnalysisImageView source{
    .pixels = {.address = 1,
               .capacity_bytes = 3,
               .shape = {.rank = 3, .extents = {1, 1, 3}},
               .element_type = runtime::AnalysisElementType::Uint8},
    .pitch_bytes = 3,
    .width = 1,
    .height = 1,
    .channels = 3,
    .device = 0};
  std::stop_source cancellation;
  runtime::AnalysisRequest request{.identity = {1, 1},
                                   .source = source,
                                   .source_ready = {.device = 0, .event = 1, .producer_stream = 1},
                                   .regions = {&region, 1},
                                   .annotations = {&output, 1},
                                   .cancellation = cancellation.get_token()};
  auto provider = std::make_shared<Provider>();
  const auto analyze_completed = [&] {
    auto result = provider->Analyze(request);
    REQUIRE(result.terminal() == runtime::AnalysisTerminal::Completed);
    return result;
  };
  SECTION("provider accepts both clean orders and refuses unconverted YUV") {
    using Order = gpu::SourceChannels;
    for (auto order : {Order::Bgr, Order::Rgb}) {
      request.source.order = order;
      request.source.requested_order = Order::Rgb;
      CHECK(request.source.component(0) == (order == Order::Rgb ? 0 : 2));
      CHECK(request.source.component(1) == 1);
      CHECK(request.source.component(2) == (order == Order::Rgb ? 2 : 0));
      const auto calls = provider->calls;
      auto completion = analyze_completed();
      CHECK(completion.output_count() == 1);
      CHECK(output.count.value() == 1);
      CHECK(provider->calls == calls + 1);
    }
    const auto calls = provider->calls;
    request.source.order = Order::Yuv;
    CHECK(provider->Analyze(request).terminal() != runtime::AnalysisTerminal::Completed);
    CHECK(provider->calls == calls);
  }
  SECTION("an unmanaged provider refuses without attributing an earlier execution") {
    Provider unmanaged;
    output.ranking.emplace().operation = "previous";
    CHECK(unmanaged.Analyze(request).terminal() == runtime::AnalysisTerminal::DependencyFailure);
    CHECK(output.ranking->operation.empty());
    CHECK(unmanaged.calls == 0);
  }
  SECTION("an advertised result head needs initialized storage") {
    provider->advertise_masks = true;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::ExecutionFailure);
    CHECK(provider->retired);
  }
  SECTION("exact provider input with pitched image storage") {
    request.source.pitch_bytes = 8;
    request.source.pixels.capacity_bytes = 2;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::InvalidInput);
    request.source.pixels.capacity_bytes = 3;
    ++output.boxes_xyxy.shape.extents[0];
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::InvalidInput);
    --output.boxes_xyxy.shape.extents[0];
    auto result = analyze_completed();
    CHECK(provider->ReleaseAfterCompletion(std::move(result)));
  }
  SECTION("readiness from another device is rejected before the provider touches pixels") {
    ++request.source_ready.device;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::InvalidInput);
    CHECK(provider->calls == 0);
    --request.source_ready.device;
    auto result = analyze_completed();
    CHECK(provider->ReleaseAfterCompletion(std::move(result)));
  }
  SECTION("padded multirow input checks its final active byte") {
    const runtime::AnalysisRegion padded_region{.width = 1, .height = 2};
    request.regions = {&padded_region, 1};
    output.source_region = padded_region;
    request.source.height = 2;
    request.source.pixels.shape.extents[0] = 2;
    request.source.pitch_bytes = 8;
    request.source.pixels.capacity_bytes = 11;
    const auto last_address = std::numeric_limits<std::uintptr_t>::max();
    // Six packed bytes fit, but the second active row does not.
    request.source.pixels.address = last_address - 5;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::InvalidInput);
    CHECK(provider->calls == 0);
    CHECK(output.count.empty());
    // Eleven accessed bytes fit; unused padding in the final row is not read.
    request.source.pixels.address = last_address - 10;
    --request.source.pixels.capacity_bytes;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::InvalidInput);
    ++request.source.pixels.capacity_bytes;
    auto result = analyze_completed();
    CHECK(provider->calls == 1);
    CHECK(provider->ReleaseAfterCompletion(std::move(result)));
  }
  SECTION("bounded caller joint storage") {
    output.keypoint_capacity = 2;
    output.keypoints = {
      .address = 1,
      .capacity_bytes = 2 * sizeof(runtime::AnalysisKeypoint),
      .shape = {.rank = 3,
                .extents = {1, 2, static_cast<uint32_t>(runtime::kAnalysisKeypointChannels)}}};
    output.keypoint_counts = {.address = 1,
                              .capacity_bytes = 4,
                              .shape = {.rank = 1, .extents = {1}},
                              .element_type = runtime::AnalysisElementType::Int32};
    auto result = analyze_completed();
    CHECK(provider->ReleaseAfterCompletion(std::move(result)));
    output.count.Reset();
    --output.keypoints.capacity_bytes;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::InvalidInput);
    ++output.keypoints.capacity_bytes;
    output.keypoint_capacity = 257;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::InvalidInput);
  }
  SECTION("known host provider") {
    auto result = analyze_completed();
    CHECK(output.count.value() == 1);
    CHECK(provider->ReleaseAfterCompletion(std::move(result)));
  }
  SECTION("zero capacity provider") {
    output = {.source_region = region};
    auto result = analyze_completed();
    CHECK(output.count.empty());
    CHECK(provider->ReleaseAfterCompletion(std::move(result)));
  }
  SECTION("pending publication and request reuse") {
    provider->asynchronous = true;
    auto result = analyze_completed();
    CHECK(output.count.pending());
    CHECK(output.count.value() == 0);
    auto second_provider = std::make_shared<Provider>();
    CHECK(second_provider->Analyze(request).terminal() == runtime::AnalysisTerminal::InvalidInput);
    CHECK(provider->ReleaseAfterCompletion(std::move(result)));
    CHECK(output.count.value() == 1);
    CHECK_FALSE(output.count.pending());
  }
  SECTION("failed product cannot conceal pending custody behind a zero scalar") {
    provider->asynchronous = true;
    provider->fail = true;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::ExecutionFailure);
    CHECK(provider->retired);
    CHECK(output.count.empty());
  }
  SECTION("cancelled pending work retires before reset") {
    provider->asynchronous = true;
    provider->cancel = &cancellation;
    CHECK(provider->Analyze(request).terminal() == runtime::AnalysisTerminal::Cancelled);
    CHECK(provider->retired);
    CHECK(output.count.empty());
  }
  SECTION("abandoned pending product retires") {
    provider->asynchronous = true;
    {
      auto result = analyze_completed();
    }
    CHECK(provider->retired);
    CHECK(output.count.empty());
  }
}

TEST_CASE("prediction packed readback preserves admission and charges every retained allocation",
          "[model][rfdetr][prediction]") {
  using rfdetr::PredictionMaskReadback;
  const auto tiny = PredictionMaskChunk::Resolve(2U, 2U, 2U, 2U, 2U, 4U);
  const auto tiny_read = PredictionMaskReadback::Resolve(tiny, 4U, true, {}, 0U);
  CHECK_FALSE(tiny_read.packed);
  CHECK(tiny_read.bytes_per_mask == 4U);
  CHECK(tiny_read.capacity.bytes == tiny.capacity.bytes);
  const auto hd = PredictionMaskChunk::Resolve(300U, 2U, 2U, 1080U, 1920U, 4U);
  CHECK(hd.count == 1U);
  const auto packed = PredictionMaskReadback::Resolve(hd, 1080U * 1920U, true, {}, 0U);
  REQUIRE(packed.packed);
  CHECK(packed.bytes_per_mask == 259200U);
  CHECK(packed.device_bytes == hd.count * packed.bytes_per_mask);
  CHECK(packed.capacity.bytes.back() ==
        mmltk::common::system::page_rounded_bytes(packed.device_bytes));
  CHECK(packed.FitsRetained({}, 0U, hd.retained_limit));
  CHECK_FALSE(PredictionMaskReadback::Resolve(hd, 1080U * 1920U, false, {}, 0U).packed);
  const auto odd = PredictionMaskChunk::Resolve(3U, 2U, 2U, 257U, 65U, 4U);
  const auto odd_read = PredictionMaskReadback::Resolve(odd, 257U * 65U, true, {}, 0U);
  REQUIRE(odd_read.packed);
  CHECK(odd_read.bytes_per_mask == 2089U);
  CHECK(odd_read.device_bytes == odd.count * 2089U);
  // A previously retained bool host allocation can make new packing exceed
  // the budget even though unchanged bool readback still fits exactly.
  auto retained_bool = hd.capacity;
  retained_bool.bytes[0] += hd.retained_limit - retained_bool.Total();
  const auto fallback = PredictionMaskReadback::Resolve(hd, 1080U * 1920U, true, retained_bool, 0U);
  CHECK_FALSE(fallback.packed);
  CHECK(fallback.FitsRetained(retained_bool, 0U, hd.retained_limit));
  CHECK_FALSE(fallback.FitsRetained(retained_bool, 1U, hd.retained_limit));
  // Independent model/source/packed high waters are summed, not replaced by
  // the latest active shape. Such a combination requires settled trimming.
  const auto model = PredictionMaskChunk::Resolve(5000U, 256U, 256U, 1U, 1U, 4U);
  CHECK_FALSE(packed.FitsRetained(model.capacity, packed.device_bytes, hd.retained_limit));
  CHECK(packed.FitsRetained(packed.capacity, packed.device_bytes, hd.retained_limit));
  CHECK_FALSE(packed.FitsRetained(packed.capacity, hd.retained_limit, hd.retained_limit));
  CHECK(packed.FitsRetained({}, 0U, hd.retained_limit));
}

TEST_CASE("prediction mask packing retains exact odd-stride bytes through device and pinned reuse",
          kPredictionTags) {
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const tensor_fixture::GuardedTestStream stream_scope{-1, GENERATE(false, true)};
  const auto stream = stream_scope.get();
  mmltk::backend::ml::cuda::NumaHostTensor host(0);
  torch::Tensor packed, values;
  std::size_t previous_device = 0U, previous_host = 0U;
  for (const auto width : {65U, 129U, 7U, 65U}) {
    constexpr std::size_t count = 3U, height = 67U;
    const auto pixels = height * width;
    const auto stride = (pixels + 7U) / 8U;
    auto source = torch::empty(
        {1, static_cast<std::int64_t>(count), static_cast<std::int64_t>(height), width},
        torch::TensorOptions().dtype(torch::kBool));
    auto* boolean = source.data_ptr<bool>();
    for (std::size_t mask = 0U; mask < count; ++mask)
      for (std::size_t pixel = 0U; pixel < pixels; ++pixel)
        boolean[mask * pixels + pixel] = mask == 0U || (mask == 2U && pixel % 3U == 0U);
    const auto device = source.to(torch::kCUDA);
    if (!packed.defined())
      packed = torch::empty({0}, device.options().dtype(torch::kUInt8));
    packed.resize_({1, static_cast<std::int64_t>(count), static_cast<std::int64_t>(stride)});
    rfdetr::pack_bool_masks_cuda_into(device, packed);
    values = torch::Tensor{};
    values = host.view(packed.sizes(), torch::kUInt8);
    values.copy_(packed, true);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
    CHECK(static_cast<std::size_t>(values.numel()) == count * stride);
    CHECK(packed.storage().nbytes() == std::max(previous_device, count * stride));
    CHECK(host.capacity_bytes() ==
          std::max(previous_host, mmltk::common::system::page_rounded_bytes(count * stride)));
    previous_device = packed.storage().nbytes();
    previous_host = host.capacity_bytes();
    for (std::size_t mask = 0U; mask < count; ++mask) {
      const auto* bytes = values.data_ptr<std::uint8_t>() + mask * stride;
      for (std::size_t byte = 0U; byte < stride; ++byte) {
        std::uint8_t expected = 0U;
        for (std::size_t bit = 0U; bit < 8U && byte * 8U + bit < pixels; ++bit)
          if (boolean[mask * pixels + byte * 8U + bit])
            expected |= static_cast<std::uint8_t>(1U << bit);
        CHECK(bytes[byte] == expected);
      }
      rfdetr::EncodedMask expected;
      rfdetr::encode_mask_values_into(height, width, expected,
                                      [&](auto pixel) { return boolean[mask * pixels + pixel]; });
      const auto actual = rfdetr::encode_mask_from_packed_data(bytes, height, width);
      CHECK(actual.area == expected.area);
      CHECK(actual.runs == expected.runs);
    }
  }
  CHECK(host.ReleaseSettled() == CUDA_ERROR_NOT_READY);
  values = torch::Tensor{};
  CHECK(host.ReleaseSettled() == CUDA_SUCCESS);
  CHECK(host.capacity_bytes() == 0U);
}

TEST_CASE("Native prediction consumes shared compilation policy with full batches and source tails",
          "[model][rfdetr][prediction][compilation][precision][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; native prediction compilation remains unverified");
  const test::ScopedTempDir root("native-selective-prediction");
  const data_test::FixtureSpec dataset{.root_dir = (root / "dataset").string(),
                                       .width = 64,
                                       .height = 64,
                                       .num_images = 7,
                                       .background_images = 1};
  data_test::create_synthetic_dataset(dataset);
  data_test::compile_existing_fixture(dataset);
  auto config = rfdetr::test_support::small_first_preset_config();
  config.num_classes = 7;
  const auto layout = rfdetr::native_training_class_layout(
      class_data::ClassCatalog({"person", "ret", "scope", "iron_sight", "anchor_dot", "glint"}));
  rfdetr::NativeRfDetrModel model(config, layout);
  auto entries = rfdetr::collect_module_state(model);
  auto checkpoint = native_checkpoint(std::move(entries), config, layout);
  const auto weights = root / "model.native.pt";
  rfdetr::save_native_checkpoint(weights, checkpoint);
  const auto image = root / "frame.ppm";
  {
    std::ofstream output(image, std::ios::binary);
    output << "P6\n4 4\n255\n";
    const std::string pixels(4 * 4 * 3, char{81});
    output.write(pixels.data(), pixels.size());
  }
  const test::ScopedTestStream stream(0);
  rfdetr::PredictRequest request;
  request.weights_path = weights;
  request.preset_name = config.preset_name;
  request.resolution = 64;
  request.source_kind = rfdetr::PredictSourceKind::ImageFiles;
  request.batch_size = 2;
  request.lanes = GENERATE(1, 4);
  request.precision = rfdetr::ComputePrecision::Float32;
  request.include_masks = false;
  request.max_dets_per_image = 3;
  request.progress_bar = false;
  for (int64_t index = 0; index < 7; ++index)
    request.image_inputs.push_back({image, "frame", index});
  const auto image_inputs = request.image_inputs;
  // Full production admission rejects storage-only or damaged archives before
  // it can deliver a result from randomly retained core parameters.
  for (const int damage : {0, 1, 2}) {
    auto candidate_entries = checkpoint.entries();
    if (damage == 0)
      candidate_entries.clear();
    else {
      const auto query = std::ranges::find(candidate_entries, std::string_view{"query_feat.weight"},
                                           &rfdetr::NormalizedModelStateEntry::name);
      REQUIRE(query != candidate_entries.end());
      if (damage == 1)
        candidate_entries.erase(query);
      else
        query->tensor = torch::zeros({1, config.hidden_dim});
    }
    rfdetr::DecodedNativeModelState damaged(std::move(candidate_entries));
    damaged.metadata = checkpoint.metadata;
    const auto invalid_path = root / ("invalid-" + std::to_string(damage) + ".pt");
    rfdetr::save_native_checkpoint(invalid_path, damaged);
    auto invalid_request = request;
    invalid_request.weights_path = invalid_path;
    std::size_t delivered = 0;
    rfdetr::PredictionSession invalid_session;
    REQUIRE_THROWS(invalid_session.Run(
        invalid_request, {reinterpret_cast<std::uintptr_t>(stream.get()), true},
        {.encoded_masks = false,
         .completed = [&](const auto&, const auto&, const auto&) { ++delivered; }}));
    CHECK(delivered == 0);
  }
  for (const auto source :
       {rfdetr::PredictSourceKind::ImageFiles, rfdetr::PredictSourceKind::CompiledDataset}) {
    request.source_kind = source;
    if (source == rfdetr::PredictSourceKind::ImageFiles) {
      request.compiled_path.clear();
      request.image_inputs = image_inputs;
    } else {
      request.compiled_path = data_test::compiled_bin_path(dataset);
      request.image_inputs.clear();
    }
    std::vector<rfdetr::PredictionRecord> expected;
    for (const auto mode : {rfdetr::CompilationMode::kNone, rfdetr::CompilationMode::kSelective,
                            rfdetr::CompilationMode::kFullTrace}) {
      request.compilation_mode = mode;
      std::vector<rfdetr::PredictionRecord> records;
      rfdetr::PredictionSession session;
      const auto result = session.Run(
          request, {reinterpret_cast<std::uintptr_t>(stream.get()), true},
          {
            .encoded_masks = false,
            .demand =
                [](int64_t index) { return rfdetr::PredictionDemand{.source_pixels = index == 1}; },
            .completed =
                [&](const auto& record, const auto pixels, const auto&) {
                  CHECK((pixels.rgb8 != nullptr || pixels.chw != nullptr) ==
                        (record.dataset_index == 1));
                  records.push_back(record);
                },
          });
      REQUIRE(result.processed_images == 7);
      CHECK(result.execution.admitted_capacity == static_cast<std::uint64_t>(request.lanes));
      if (mode == rfdetr::CompilationMode::kNone)
        expected = records;
      else {
        REQUIRE(records.size() == expected.size());
        for (size_t index = 0; index < records.size(); ++index) {
          CHECK(records[index].image_id == expected[index].image_id);
          REQUIRE(records[index].detections.size() == expected[index].detections.size());
          for (size_t detection = 0; detection < records[index].detections.size(); ++detection) {
            const auto& actual = records[index].detections[detection];
            const auto& reference = expected[index].detections[detection];
            CHECK(actual.class_reference == reference.class_reference);
            CHECK(std::abs(actual.score - reference.score) < 2e-4);
            for (size_t axis = 0; axis < 4; ++axis)
              CHECK(std::abs(actual.bbox_xyxy[axis] - reference.bbox_xyxy[axis]) < 2e-3);
          }
        }
      }
    }
  }
  // Evaluate -> Validate -> Predict inherits exactly one current-format policy.
  std::optional<double> reference_ap;
  for (const auto mode : {rfdetr::CompilationMode::kNone, rfdetr::CompilationMode::kSelective,
                          rfdetr::CompilationMode::kFullTrace}) {
    rfdetr::EvaluateRequest evaluation;
    static_cast<rfdetr::ModelArtifactRequest&>(evaluation) = request;
    evaluation.compilation_mode = mode;
    evaluation.precision = rfdetr::ComputePrecision::Float32;
    evaluation.compiled_path = request.compiled_path;
    evaluation.batch_size = 2;
    evaluation.lanes = request.lanes;
    evaluation.backend = "weights";
    evaluation.progress_bar = false;
    const auto result = rfdetr::run_evaluation(evaluation);
    REQUIRE(result.image_count == 7);
    if (!reference_ap)
      reference_ap = result.result.summary.bbox.ap;
    else
      CHECK(result.result.summary.bbox.ap == *reference_ap);
  }
  request.compilation_mode = rfdetr::CompilationMode::kNone;
  rfdetr::PredictionSession session;
  for (const auto precision :
       {rfdetr::ComputePrecision::Float32, rfdetr::ComputePrecision::Float16,
        rfdetr::ComputePrecision::BFloat16, rfdetr::ComputePrecision::Float32}) {
    if (!rfdetr::precision_supported(precision, at::cuda::getDeviceProperties(0)->major))
      continue;
    CAPTURE(precision);
    request.precision = precision;
    std::size_t delivered = 0;
    const auto result = session.Run(
        request, {reinterpret_cast<std::uintptr_t>(stream.get()), true},
        {.encoded_masks = false, .completed = [&](const auto& record, const auto&, const auto&) {
           ++delivered;
           for (const auto& detection : record.detections) {
             CHECK(std::isfinite(detection.score));
             for (const auto coordinate : detection.bbox_xyxy)
               CHECK(std::isfinite(coordinate));
           }
         }});
    CHECK(result.processed_images == 7);
    CHECK(delivered == 7);
    rfdetr::EvaluateRequest evaluation;
    static_cast<rfdetr::ModelArtifactRequest&>(evaluation) = request;
    static_cast<rfdetr::InferenceExecutionConfig&>(evaluation) = request;
    evaluation.compiled_path = request.compiled_path;
    evaluation.batch_size = request.batch_size;
    evaluation.progress_bar = false;
    const auto evaluated = rfdetr::run_evaluation(evaluation);
    CHECK(evaluated.image_count == 7);
    CHECK(evaluated.result.summary.bbox.available);
    CHECK(std::isfinite(evaluated.result.summary.bbox.ap));
  }
}

namespace {
class ScopedCpuRandomState final {
public:
  ~ScopedCpuRandomState() { generator_.set_state(saved_); }

  void Seed(std::uint64_t seed) { generator_.set_current_seed(seed); }

  ScopedCpuRandomState() = default;
  ScopedCpuRandomState(const ScopedCpuRandomState&) = delete;
  ScopedCpuRandomState& operator=(const ScopedCpuRandomState&) = delete;

private:
  at::Generator generator_ = at::detail::getDefaultCPUGenerator();
  at::Tensor saved_ = generator_.get_state();
};

auto small_native_config(bool masks) {
  const auto preset = std::ranges::find_if(rfdetr::model_presets(), [masks](const auto& row) {
    return (row.task == rfdetr::ModelTask::Segmentation) == masks;
  });
  REQUIRE(preset != rfdetr::model_presets().end());
  auto config = rfdetr::native_config_from_preset(*preset);
  config.resolution = 96;
  return config;
}
}  // namespace

TEST_CASE("Frozen selected native soups preserve ONNX logits boxes masks and evaluation",
          "[model][rfdetr][prediction][selection][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; selected native/ONNX agreement remains unverified");
  // Compare FP32 export arithmetic without process-default TF32 convolutions.
  const tensor_fixture::FullMatrixPrecision precision;
  const test::ScopedTempDir root("selected-native-onnx");
  const data_test::FixtureSpec dataset{.root_dir = (root / "dataset").string(),
                                       .width = 96,
                                       .height = 96,
                                       .num_images = 3,
                                       .background_images = 0};
  data_test::create_synthetic_dataset(dataset);
  data_test::compile_existing_fixture(dataset);
  const auto compiled = data_test::compiled_bin_path(dataset);
  const auto source = data::CompiledDataset::open(compiled);
  const auto layout = rfdetr::native_training_class_layout(*source.class_catalog());
  ScopedCpuRandomState rng;
  for (const bool masks : {false, true}) {
    rng.Seed(731);
    const auto directory = root / (masks ? "masks" : "boxes");
    std::filesystem::create_directory(directory);
    auto config = small_native_config(masks);
    config.num_classes =
        mmltk::common::math::checked_cast<int>(layout.slots.size(), "selected native class count");
    config.num_queries = 3;
    config.num_select = 3;
    rfdetr::NativeRfDetrModel model(config, layout);
    auto entries = rfdetr::collect_module_state(model);
    const auto initialization = rfdetr::native_state_fingerprint(entries);
    const auto evaluate = [&](const std::filesystem::path& path) {
      rfdetr::EvaluateRequest request;
      request.weights_path = path;
      request.preset_name = config.preset_name;
      request.resolution = config.resolution;
      request.compiled_path = compiled;
      request.backend = "weights";
      request.batch_size = 1;
      request.progress_bar = false;
      request.precision = rfdetr::ComputePrecision::Float32;
      request.compilation_mode = rfdetr::CompilationMode::kNone;
      return rfdetr::run_evaluation(request).result.summary;
    };
    std::array<rfdetr::TrainingSelectionCandidate, 2> candidates;
    torch::NoGradGuard no_grad;
    for (std::size_t index = 0; index < candidates.size(); ++index) {
      if (index)
        model.named_parameters(true)["class_embed.bias"].add_(.01);
      auto state = native_checkpoint(entries, config, layout);
      auto& candidate = candidates[index].artifact;
      candidate.path = directory / ("model-" + std::to_string(index) + ".pt");
      rfdetr::save_native_checkpoint(candidate.path, state);
      candidate.session_id = "selected-native-onnx";
      candidate.model_id = index;
      candidate.initialization = initialization;
      candidate.configuration = std::string(64, masks ? 'a' : 'b');
      candidate.validation = io::sha256_hex(io::sha256_file(compiled));
      auto admission = std::make_shared<rfdetr::TrainingArtifactAdmission>(candidate.path);
      candidate.evaluation = evaluate(candidate.path);
      candidate.selection_metric = rfdetr::training_selection_metric(
          *candidate.evaluation,
          masks ? rfdetr::ModelTask::Segmentation : rfdetr::ModelTask::Detection);
      candidate = admission->describe(std::move(candidate));
      admission->release_decoded_state();
      candidates[index].admission = std::move(admission);
    }
    const auto selected = rfdetr::select_training_artifact(
        candidates, rfdetr::TrainFinalPolicy::Uniform,
        masks ? rfdetr::ModelTask::Segmentation : rfdetr::ModelTask::Detection, directory,
        evaluate);
    REQUIRE(selected.artifact.weights == rfdetr::EvaluatedWeights::Soup);
    CHECK_FALSE(rfdetr::inspect_training_checkpoint(selected.artifact.path).checkpoint().resumable);
    rfdetr::ExportOnnxRequest export_request;
    export_request.deployment.precision = rfdetr::DeploymentPrecision::Float32;
    export_request.weights_path = selected.artifact.path;
    export_request.preset_name = config.preset_name;
    export_request.resolution = config.resolution;
    export_request.output_path = directory / "selected.onnx";
    rfdetr::export_onnx(export_request);
    CHECK(rfdetr::load_onnx_model_info(export_request.output_path).class_layout == layout);
    rfdetr::load_model_weights(model, selected.artifact.path, true);
    model.to(torch::kCUDA);
    model.eval();
    auto input = torch::sin(torch::arange(3 * 96 * 96, torch::kFloat)).reshape({1, 3, 96, 96});
    const auto native = model.forward({input.to(torch::kCUDA), {}}, masks).main;
    runtime::OnnxEnvironment environment(ORT_LOGGING_LEVEL_ERROR, "selected-native-onnx");
    Ort::SessionOptions options;
    options.SetIntraOpNumThreads(1);
    options.SetInterOpNumThreads(1);
    Ort::Session session(environment.get(), export_request.output_path.c_str(), options);
    Ort::AllocatorWithDefaultOptions allocator;
    const auto input_name = session.GetInputNameAllocated(0, allocator);
    const char* input_names[] = {input_name.get()};
    const char* output_names[] = {"pred_logits", "pred_boxes", "pred_masks"};
    const auto memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    auto value = Ort::Value::CreateTensor<float>(memory, input.data_ptr<float>(), input.numel(),
                                                 input.sizes().data(), input.dim());
    auto outputs =
        session.Run(Ort::RunOptions{}, input_names, &value, 1, output_names, masks ? 3 : 2);
    std::vector<torch::Tensor> expected{native.pred_logits.cpu(), native.pred_boxes.cpu()};
    if (masks) {
      REQUIRE(native.pred_masks);
      expected.push_back(native.pred_masks->cpu());
    }
    std::vector<torch::Tensor> cpu_reference;
    for (std::size_t index = 0; index < expected.size(); ++index) {
      REQUIRE(outputs[index].GetTensorTypeAndShapeInfo().GetShape() ==
              expected[index].sizes().vec());
      const auto actual = torch::from_blob(outputs[index].GetTensorMutableData<float>(),
                                           expected[index].sizes(), torch::kFloat);
      const auto difference = (actual - expected[index]).abs();
      const bool matches = torch::allclose(actual, expected[index], 3e-4, 3e-4);
      CAPTURE(masks, index, difference.max().item<float>(),
              (difference / (expected[index].abs() * 3e-4 + 3e-4)).max().item<float>());
      CAPTURE(at::globalContext().allowTF32CuDNN(), at::globalContext().allowTF32CuBLAS());
      float native_cpu_difference = 0, onnx_cpu_difference = 0;
      if (!matches) {
        if (cpu_reference.empty()) {
          const auto read_cpu_reference = [&] {
            // Feature layouts retain their first device projection. A separate
            // model keeps this diagnostic from changing the CUDA owner's contract.
            rfdetr::NativeRfDetrModel reference_model(config, layout);
            rfdetr::load_model_weights(reference_model, selected.artifact.path, true);
            reference_model.eval();
            const auto cpu = reference_model.forward({input, {}}, masks).main;
            cpu_reference = {cpu.pred_logits, cpu.pred_boxes};
            if (masks)
              cpu_reference.push_back(*cpu.pred_masks);
          };
          REQUIRE_NOTHROW(read_cpu_reference());
        }
        native_cpu_difference = (expected[index] - cpu_reference[index]).abs().max().item<float>();
        onnx_cpu_difference = (actual - cpu_reference[index]).abs().max().item<float>();
      }
      CAPTURE(native_cpu_difference, onnx_cpu_difference);
      CHECK(matches);
    }
    rfdetr::EvaluateRequest onnx;
    onnx.onnx_path = export_request.output_path;
    onnx.compiled_path = compiled;
    onnx.backend = "onnx";
    onnx.preset_name = config.preset_name;
    onnx.resolution = config.resolution;
    onnx.batch_size = 1;
    onnx.precision = rfdetr::ComputePrecision::Float32;
    onnx.progress_bar = false;
    onnx.compilation_mode = rfdetr::CompilationMode::kNone;
    const auto actual = rfdetr::run_evaluation(onnx).result.summary;
    CHECK(std::abs(actual.bbox.ap - selected.validation.bbox.ap) < 1e-5);
    CHECK(actual.mask.has_value() == masks);
    if (masks) {
      REQUIRE(selected.validation.mask);
      CHECK(std::abs(actual.mask->ap - selected.validation.mask->ap) < 1e-5);
    }
    CHECK(rfdetr::read_training_selection(directory / "selected.json") == selected);
  }
}

TEST_CASE(
    "Model-taking export isolates eager selective and full source execution even when publication "
    "fails",
    "[model][rfdetr][prediction][compilation][export][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable; export isolation remains unverified");
  const tensor_fixture::FullMatrixPrecision precision;
  const test::ScopedTempDir root("export-source-isolation");
  using Access = rfdetr::test_support::FullTraceTestAccess;
  const auto backend_policy = [] {
    const auto& context = at::globalContext();
    return std::array{context.userEnabledFlashSDP(),          context.userEnabledFA3SDP(),
                      context.userEnabledMemEfficientSDP(),   context.userEnabledMathSDP(),
                      context.userEnabledCuDNNSDP(),          context.userEnabledOverrideableSDP(),
                      context.allowFP16BF16ReductionMathSDP()};
  };
  const auto global_policy = backend_policy();
  const auto global_priority = at::globalContext().sDPPriorityOrder();
  for (const auto mode : {rfdetr::CompilationMode::kNone, rfdetr::CompilationMode::kSelective,
                          rfdetr::CompilationMode::kFullTrace}) {
    CAPTURE(mode);
    auto config = rfdetr::test_support::small_first_preset_config(rfdetr::ModelTask::Segmentation);
    config.num_classes = 3;
    config.group_detr = 2;
    rfdetr::NativeRfDetrModel source(config);
    source.to(torch::Device(torch::kCUDA, 0));
    const bool reference = mode == rfdetr::CompilationMode::kSelective;
    source.set_force_pytorch_deformable_attn(reference);
    source.optimize_for_inference(1, true, mode);
    const auto input = torch::rand({1, 3, 64, 64}, torch::TensorOptions().device(torch::kCUDA));
    const auto expected = source.forward({input, {}}, true).main.pred_logits.detach().clone();
    const auto* full_identity = Access::identity(source, true);
    const auto* selective_identity = Access::backbone_identity(source, true);
    std::vector<torch::Tensor> weights;
    std::vector<bool> gradients;
    for (const auto& tensor : source.parameters()) {
      weights.push_back(tensor.detach().clone());
      gradients.push_back(tensor.requires_grad());
    }
    std::vector<torch::Tensor> buffers;
    for (const auto& item : source.named_buffers())
      buffers.push_back(item.value().detach().clone());
    rfdetr::ExportOnnxRequest request;
    request.deployment.precision = rfdetr::DeploymentPrecision::Float32;
    request.weights_path = "already-admitted-source.pt";
    request.simplify = false;
    for (const bool fail_publication : {false, true}) {
      CAPTURE(fail_publication);
      request.output_path = root / (std::to_string(static_cast<int>(mode)) +
                                    (fail_publication ? "-conflict.onnx" : "-ready.onnx"));
      bool collision_injected = false;
      bool policy_unchanged_during_export = true;
      // The existing gated preparation diagnostic fires after publication captured
      // the previous destination and before it publishes. This deterministic
      // competing-writer fixture exercises the real atomic publication rejection.
      const auto observe = observe_prediction_log([&](std::string_view payload) {
        policy_unchanged_during_export &= backend_policy() == global_policy;
        if (fail_publication && !collision_injected &&
            payload.find("region=full_model training=false preparation=disabled") !=
                std::string_view::npos) {
          test::write_text_file(request.output_path, "competing publisher");
          collision_injected = true;
        }
      });
      if (fail_publication) {
        CHECK_THROWS_WITH(
            rfdetr::export_onnx(source, request),
            Catch::Matchers::ContainsSubstring("artifact appeared during publication"));
        REQUIRE(collision_injected);
        const auto bytes = test::read_binary_file(request.output_path);
        CHECK(std::string(bytes.begin(), bytes.end()) == "competing publisher");
      } else {
        REQUIRE_NOTHROW(rfdetr::export_onnx(source, request));
        CHECK(rfdetr::load_onnx_model_info(request.output_path).class_layout ==
              source.class_layout()->record());
      }
      CHECK(policy_unchanged_during_export);
      CHECK(backend_policy() == global_policy);
      CHECK(at::globalContext().sDPPriorityOrder() == global_priority);
      CHECK(source.is_training());
      CHECK(Access::reference_attention(source) == reference);
      CHECK_FALSE(Access::math_attention(source));
      CHECK(Access::identity(source, true) == full_identity);
      CHECK(Access::backbone_identity(source, true) == selective_identity);
      const auto parameters = source.parameters();
      REQUIRE(parameters.size() == weights.size());
      for (std::size_t index = 0; index < weights.size(); ++index) {
        CHECK(torch::equal(parameters[index], weights[index]));
        CHECK(parameters[index].requires_grad() == gradients[index]);
      }
      std::size_t buffer_index = 0;
      for (const auto& item : source.named_buffers())
        CHECK(torch::equal(item.value(), buffers.at(buffer_index++)));
      CHECK(torch::allclose(source.forward({input, {}}, true).main.pred_logits, expected, 4e-4,
                            4e-4));
    }
  }
}

TEST_CASE("RF-DETR selects unclipped proposals and visible boxes in one candidate order",
          "[model][rfdetr][analysis]") {
  rfdetr::OutputTensors outputs;
  outputs.pred_logits = torch::tensor({1.F, 3.F}).reshape({1, 2, 1});
  outputs.pred_boxes =
      torch::tensor({.5F, .5F, .2F, .2F, .125F, .75F, .5F, 1.F}).reshape({1, 2, 4});
  auto ordinary = rfdetr::select_output_batch_fixed_size(outputs, 10, 20, 2);
  auto selected = rfdetr::select_output_batch_fixed_size(outputs, 10, 20, 2, false, nullptr, true);
  CHECK_FALSE(ordinary.proposals.defined());
  CHECK(torch::equal(ordinary.boxes, selected.boxes));
  CHECK(torch::equal(ordinary.query_indices, selected.query_indices));
  CHECK(selected.query_indices[0][0].item<int64_t>() == 1);
  CHECK(torch::allclose(selected.proposals[0][0], torch::tensor({-2.5F, 2.5F, 7.5F, 12.5F})));
  CHECK(torch::allclose(selected.boxes[0][0], torch::tensor({0.F, 2.5F, 7.5F, 10.F})));
}

TEST_CASE("Furnished TensorRT analysis accepts two-region heads with a varying input profile",
          "[model][rfdetr][analysis][tensorrt][gpu]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const test::ScopedTempDir root("furnished-varying-rfdetr");
  const auto source = root / "two-regions.onnx";
  write_prediction_model(source, 2, false, {}, 2);
  auto model = read_fixture_graph(source);
  model.mutable_graph()
      ->mutable_input(0)
      ->mutable_type()
      ->mutable_tensor_type()
      ->mutable_shape()
      ->mutable_dim(0)
      ->set_dim_param("regions");
  write_fixture_graph(source, model);
  const auto path = root / "two-regions.engine";
  runtime::TensorRtEngineOptions build;
  build.optimization_profiles = {{"images", {1, 3, 8, 8}, {2, 3, 8, 8}, {2, 3, 8, 8}}};
  runtime::TensorRtEngine(source, build).Save(path);
  auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog({"first", "second"}));
  layout.slots.pop_back();
  rfdetr::test_support::write_class_descriptor_fixture(
      path.string() + ".classes.json", {1, io::sha256_hex(io::sha256_file(path)), layout});
  const tensor_fixture::GuardedTestStream stream(0);
  rfdetr::RfdetrRuntimeBackendOptions options;
  options.artifacts.tensorrt_path = path;
  options.lane.command_stream = {reinterpret_cast<std::uintptr_t>(stream.get()), true};
  options.lane.maximum_detections = 2;
  TensorRtGraphObservation observed;
  auto provider = rfdetr::MakeRfdetrAnalysisProvider(options);
  CHECK_FALSE(provider->primed());
  AnalysisTestFrame first(stream.get()), second(stream.get());
  const std::array regions{runtime::AnalysisRegion{0, 1, 10, 8},
                           runtime::AnalysisRegion{12, 15, 8, 10}};
  first.Reserve(regions[0], provider->capacity(regions[0]));
  second.Reserve(regions[1], provider->capacity(regions[1]));
  runtime::AnalysisActivity setup, measured;
  for (std::uint64_t sequence = 1; sequence <= 2; ++sequence) {
    const runtime::AnalysisActivity::Scope observe(sequence == 1 ? &setup : &measured);
    std::array outputs{first.output, second.output};
    auto result = first.Submit(*provider, regions, outputs);
    REQUIRE(result.terminal() == runtime::AnalysisTerminal::Completed);
    CHECK(result.identity() == runtime::AnalysisIdentity{sequence, 1});
    CHECK(result.output_count() == regions.size());
    CHECK(result.completion().device == 0);
    REQUIRE(provider->ReleaseAfterCompletion(std::move(result)));
    for (const auto& output : outputs) {
      REQUIRE(output.count.value() == 2);
      CHECK(torch::equal(first.Read(output.class_references, at::kInt),
                         torch::tensor({0, 1}, at::kInt)));
    }
  }
  CHECK(setup.count_readback_bytes == regions.size() * sizeof(std::int64_t));
  CHECK(measured.count_readback_bytes == regions.size() * sizeof(std::int64_t));
  CHECK(measured.count_registrations == 0);
  REQUIRE(provider->Shutdown());
  CHECK(observed.begins == 0);
  CHECK(observed.launches == 0);
}

static void check_provider_inputs(std::optional<bool> backend) {
  MMLTK_SKIP_IF_NO_CUDA();
  const tensor_fixture::FullMatrixPrecision precision;
  constexpr double tolerance = 4.e-4;
  const bool empty = GENERATE(false, true);
  const test::ScopedTempDir root("provider-mask-delivery");
  std::optional<data_test::PhysicalTargets> targets;
  std::optional<data::CompiledDataset> original, source;
  gpu::DeviceDmaPool* pool{};
  if (backend) {
    targets.emplace(*backend, root.path());
    const data_test::FixtureSpec fixture{.root_dir = (root / "source").string(),
                                         .width = 32,
                                         .height = 32,
                                         .num_images = 8,
                                         .background_images = 2,
                                         .pixel_evidence = true};
    data_test::create_compiled_fixture(fixture, false);
    original.emplace(data::CompiledDataset::open(data_test::compiled_bin_path(fixture)));
    source.emplace(
        data::CompiledDataset::open(targets->publish(original->path(), root / "physical")));
    pool = &data_test::qualified_dma_pool(*source);
  }
  const int device = pool ? pool->context().device() : 0;
  const c10::cuda::CUDAGuard device_guard(static_cast<c10::DeviceIndex>(device));
  auto config = small_native_config(true);
  config.num_classes =
      empty
          ? 2
          : 2049;  // Two queries exercise bounded selection while retaining the original two survivors.
  config.num_queries = config.num_select = 2;
  auto layout = rfdetr::native_training_class_layout(empty ? class_data::ClassCatalog{}
                                                           : class_data::ClassCatalog({"object"}));
  layout.slots.resize(config.num_classes, {rfdetr::ClassSlotRole::Unused, {}});
  rfdetr::ModelArtifactRequest weights;
  weights.weights_path = root / "weights.pt";
  {
    ScopedCpuRandomState rng;
    rng.Seed(83);
    rfdetr::NativeRfDetrModel model(config, layout);
    torch::NoGradGuard guard;
    const auto parameters = model.named_parameters();
    parameters["class_embed.weight"].zero_();
    parameters["class_embed.bias"].fill_(-2);
    parameters["class_embed.bias"][0].fill_(2);
    rfdetr::save_native_checkpoint(
        weights.weights_path,
        native_checkpoint(rfdetr::collect_module_state(model), config, layout));
  }
  rfdetr::ExportOnnxRequest exported;
  exported.device_id = device;
  exported.deployment.precision = rfdetr::DeploymentPrecision::Float32;
  exported.weights_path = weights.weights_path;
  exported.output_path = root / "segmentation.onnx";
  rfdetr::export_onnx(exported);
  rfdetr::BuildEngineRequest engine;
  engine.device_id = device;
  engine.onnx_path = exported.output_path;
  engine.output_path = root / "segmentation.engine";
  engine.deployment.precision = rfdetr::DeploymentPrecision::Float32;
  rfdetr::build_tensorrt_engine(engine);
  rfdetr::ModelArtifactRequest onnx, trt;
  onnx.onnx_path = exported.output_path;
  trt.tensorrt_path = engine.output_path;
  const tensor_fixture::GuardedTestStream stream(device);
  std::unique_ptr<data::CompiledSourceReader> reader;
  gpu::DeviceDmaPool::Lease bgr;
  AnalysisTestFrame frame(stream.get());
  frame.requested = GENERATE(gpu::SourceChannels::Bgr, gpu::SourceChannels::Rgb);
  if (backend) {
    REQUIRE(pool);
    auto input = std::make_shared<data::CompiledTransferWindow::Counts>();
    reader = std::make_unique<data::CompiledSourceReader>(
        *source, *pool, data::data_loading_options(data::SourceTransfer::DmaRequired),
        data::DiskQueue{.counters = input});
    const std::uint32_t sample = 0;
    reader->images({&sample, 1}, stream.get(), [](std::size_t, const data::CompiledSlice&) {});
    const auto requests = input->physical.load();
    const auto physical_bytes = input->file.load() + input->raw.load();
    {
      data::CompiledTransferWindow independent;
      data::CompiledSourceReader other(*original, *pool,
                                       data::data_loading_options(data::SourceTransfer::H2d));
      other.images({&sample, 1}, stream.get(), [](std::size_t, const data::CompiledSlice&) {});
      CHECK(independent.counts().host.load() == original->header().image_stride);
      CHECK(independent.counts().h2d_readers.load() == 1);
    }
    CHECK(reader->actual() == data::SourceTransfer::DmaRequired);
    CHECK(reader->source().raw() == *backend);
    CHECK(input->host.load() == 0);
    CHECK(input->h2d_readers.load() == 0);
    CHECK(input->physical.load() == requests);
    CHECK(input->file.load() + input->raw.load() == physical_bytes);
    CHECK(input->raw_readers.load() == static_cast<unsigned>(*backend));
    CHECK(input->file_readers.load() == static_cast<unsigned>(!*backend));
    constexpr unsigned bytes = 32 * 32 * 3;
    bgr = pool->Reserve({.key = {.generation = 1, .useful_bytes = bytes},
                         .view = {{gpu::SourceLayout::Packed, gpu::SourceChannels::Bgr,
                                   gpu::SourceElement::U8, 32, 32, 96},
                                  0,
                                  bytes},
                         .padded_bytes = bytes,
                         .alignment = 1,
                         .producer = gpu::DmaProducer::Cuda});
    REQUIRE(bgr);
    frame.pixels = torch::from_blob(reinterpret_cast<void*>(bgr.Submit().address), {32, 32, 3},
                                    frame.pixels.options());
  }
  const runtime::AnalysisRegion region{3, 4, 19, 13};
  for (const auto& model : {weights, onnx, trt}) {
    const auto artifact = rfdetr::resolve_inference_artifact(model, {});
    CAPTURE(artifact.backend_name(), empty);
    const rfdetr::RfdetrRuntimeBackendOptions options{
      .artifacts = model,
      .lane = {.device = device,
               .command_stream = {reinterpret_cast<std::uintptr_t>(stream.get()), true},
               .maximum_detections = 2,
               .native_precision = rfdetr::ComputePrecision::Float32}};
    const bool tensorrt = artifact.kind == rfdetr::InferenceArtifactKind::TensorRt;
    TensorRtGraphObservation graph;
    const auto run = [&](runtime::AnalysisProvider& provider, bool ordinary_after_refusal = false) {
      if (reader) {
        const auto slot = static_cast<std::uint32_t>(artifact.kind) % 8;
        reader->images({&slot, 1}, stream.get(),
                       [&](std::size_t, const data::CompiledSlice& slice) {
                         rfdetr::resize_compiled_bgr(slice, frame.pixels.data_ptr<std::uint8_t>(),
                                                     32, 32, stream.get());
                       });
        auto rgb = torch::from_blob(const_cast<float*>(original->image_pixels(slot)), {3, 32, 32},
                                    torch::kFloat32);
        const auto expected =
            rgb.flip({0}).permute({1, 2, 0}).mul(255).round().clamp(0, 255).to(torch::kUInt8);
        CHECK(torch::equal(expected, frame.pixels.cpu()));
      }
      const auto launches = graph.launches;
      auto result = frame.Submit(provider);
      REQUIRE(result.terminal() == runtime::AnalysisTerminal::Completed);
      CHECK(result.identity() == runtime::AnalysisIdentity{frame.frame, 1});
      if (tensorrt)
        CHECK(graph.launches == launches + static_cast<unsigned>(!ordinary_after_refusal));
      CHECK(frame.output.count.pending() == !empty);
      REQUIRE(provider.ReleaseAfterCompletion(std::move(result)));
      REQUIRE(frame.output.class_catalog);
      CHECK(frame.output.class_catalog->record() == layout.foreground);
      CHECK(frame.output.class_domain == class_data::ClassReferenceDomain::Foreground);
      CHECK_FALSE(frame.output.keypoints_available);
    };
    auto provider = rfdetr::MakeRfdetrAnalysisProvider(options);
    CHECK(provider->primed() == tensorrt);
    CHECK(graph.begins == static_cast<unsigned>(tensorrt));
    CHECK(graph.ends == graph.begins);
    CHECK(graph.launches == 0);
    const auto ready = provider->catalog();
    REQUIRE(ready.catalog);
    CHECK(ready.catalog->record() == layout.foreground);
    CHECK(ready.domain == class_data::ClassReferenceDomain::Foreground);
    CHECK(std::cmp_equal(ready.output_slots, config.num_classes));
    REQUIRE(ready.artifact);
    CHECK(ready.artifact->path == artifact.path);
    REQUIRE(ready.artifact->file);
    const auto admitted = provider->capacity(region);
    REQUIRE(admitted.candidates == (empty ? 0 : 2));
    REQUIRE(admitted.mask_width != region.width);
    REQUIRE(admitted.mask_height != region.height);
    if (!reader && artifact.kind == rfdetr::InferenceArtifactKind::Weights && !empty) {
      const std::array regions{region, runtime::AnalysisRegion{9, 19, region.width, region.height}};
      frame.pixels.slice(0, 0, 17).select(2, 2).fill_(230);
      frame.pixels.slice(0, 19).select(2, 0).fill_(200);
      frame.pixels.select(2, 1).copy_(torch::arange(32, frame.pixels.options()) * 7);
      const auto single = [&](runtime::AnalysisRegion crop) {
        frame.Reserve(crop, admitted);
        run(*provider);
        REQUIRE(frame.output.count.value() == 2);
        REQUIRE(frame.output.masks_available);
        return frame.Read(frame.output.masks, at::kFloat);
      };
      const std::array reference{single(regions[0]), single(regions[1])};
      REQUIRE_FALSE(torch::allclose(reference[0], reference[1], tolerance, tolerance));
      AnalysisTestFrame other(stream.get());
      frame.Reserve(regions[0], admitted);
      other.Reserve(regions[1], admitted);
      std::array annotations{frame.output, other.output};
      auto result = frame.Submit(*provider, regions, annotations);
      REQUIRE(result.terminal() == runtime::AnalysisTerminal::Completed);
      REQUIRE(provider->ReleaseAfterCompletion(std::move(result)));
      for (std::size_t i = 0; i < annotations.size(); ++i) {
        REQUIRE(annotations[i].count.value() == 2);
        REQUIRE(annotations[i].masks_available);
        CHECK(torch::allclose(frame.Read(annotations[i].masks, at::kFloat), reference[i], tolerance,
                              tolerance));
      }
      CHECK(torch::allclose(single(regions[1]), reference[1], tolerance, tolerance));
    }
    torch::Tensor compact;
    for (const auto type :
         {runtime::AnalysisElementType::Float32, runtime::AnalysisElementType::Float16,
          runtime::AnalysisElementType::Uint8}) {
      auto capacity = admitted;
      capacity.candidates = 4;  // Excess writable rows must retain their original bytes.
      capacity.mask_type = type;
      if (type == runtime::AnalysisElementType::Uint8) {
        capacity.mask_height = region.height;
        capacity.mask_width = region.width;
      }
      frame.Reserve(region, capacity);
      run(*provider);
      auto& out = frame.output;
      CHECK(out.count.value() == (empty ? 0 : 2));
      CHECK(out.masks_available == !empty);
      CHECK(out.proposals_available == !empty);
      if (empty) {
        CHECK(out.count.empty());
        for (const auto& backing : frame.planes)
          CHECK(backing.eq(255).all().item<bool>());
        continue;
      }
      const auto boxes = frame.Read(out.boxes_xyxy, at::kFloat);
      const auto scores = frame.Read(out.confidences, at::kFloat);
      const auto classes = frame.Read(out.class_references, at::kInt);
      const auto proposals = frame.Read(out.proposals_xyxy, at::kFloat).narrow(0, 0, 2);
      const auto clipped = proposals.clone();
      clipped.slice(1, 0, 4, 2).clamp_(0, region.width);
      clipped.slice(1, 1, 4, 2).clamp_(0, region.height);
      CHECK(torch::allclose(clipped, boxes.narrow(0, 0, 2)));
      CHECK(torch::isfinite(boxes.narrow(0, 0, 2)).all().item<bool>());
      CHECK(torch::isfinite(scores.narrow(0, 0, 2)).all().item<bool>());
      CHECK(classes.narrow(0, 0, 2).eq(0).all().item<bool>());
      CHECK(frame.Read(out.colors_rgb, at::kByte).narrow(0, 0, 2).ne(255).any().item<bool>());
      for (const auto& backing : frame.planes)
        CHECK(backing.slice(0, backing.numel() / 2).eq(255).all().item<bool>());
      if (type == runtime::AnalysisElementType::Float32) {
        compact = frame.Read(out.masks, at::kFloat).narrow(0, 0, 2);
        CHECK(torch::isfinite(compact).all().item<bool>());
      } else if (type == runtime::AnalysisElementType::Float16) {
        CHECK(
            torch::equal(frame.Read(out.masks, at::kHalf).narrow(0, 0, 2), compact.to(at::kHalf)));
      } else {
        const auto expected = at::upsample_bilinear2d(compact.to(torch::kCUDA).unsqueeze(1),
                                                      {region.height, region.width}, false)
                                  .squeeze(1)
                                  .gt(0)
                                  .to(torch::kCPU, at::kByte);
        CHECK(torch::equal(frame.Read(out.masks, at::kByte).narrow(0, 0, 2), expected));
      }
    }
    if (!empty) {
      auto malformed = admitted;
      ++malformed.mask_width;
      frame.Reserve(region, malformed);
      CHECK(frame.Submit(*provider).terminal() == runtime::AnalysisTerminal::ExecutionFailure);
      CHECK(frame.output.count.empty());
      frame.Reserve(region, admitted);
      frame.output.masks.element_type = runtime::AnalysisElementType::Int32;
      CHECK(frame.Submit(*provider).terminal() == runtime::AnalysisTerminal::InvalidInput);
      frame.output.masks.element_type = admitted.mask_type;
      --frame.output.colors_rgb.capacity_bytes;
      CHECK(frame.Submit(*provider).terminal() == runtime::AnalysisTerminal::InvalidInput);
      CHECK(provider->physical_status() == runtime::kRuntimeSuccess);
    }
    auto boxes_only = admitted;
    boxes_only.candidates = 4;
    boxes_only.mask_width = boxes_only.mask_height = 0;
    frame.Reserve(region, boxes_only);
    frame.output.proposals_xyxy = {};
    // The malformed mask destination failed in the continuation. Restore
    // ordinary bindings on retry, including when the old graph was valid.
    run(*provider, !empty);
    CHECK_FALSE(frame.output.proposals_available);
    CHECK(frame.output.count.value() == (empty ? 0 : 2));
    CHECK_FALSE(frame.output.masks_available);
    CHECK(provider->Shutdown());
    if (tensorrt) {
      CHECK(graph.begins == 1);
      CHECK(graph.destroys == 1);
    }
    if (empty)
      continue;
    std::vector<torch::Tensor> reference;
    for (const auto method : {rfdetr::PostprocessSelectionMethod::StableSort,
                              rfdetr::PostprocessSelectionMethod::Bounded}) {
      auto treatment = options;
      treatment.lane.selection_method = method;
      namespace live = mmltk::backend::media::live;
      if (tensorrt && !reader) {
        live::LiveDataPlaneConfig live_config;
        live_config.retained_analysis_slots = 5;
        treatment.lane.retained_count_slots = live_config.result_slot_count();
        REQUIRE(treatment.lane.retained_count_slots == 10);
        if (method == rfdetr::PostprocessSelectionMethod::StableSort)
          treatment.lane.retirement = std::make_shared<gpu::TerminalCudaRetirementOwner>(2U);
      }
      const auto retained_slots = method == rfdetr::PostprocessSelectionMethod::Bounded
                                      ? treatment.lane.retained_count_slots
                                      : 0U;
      runtime::AnalysisActivity installed;
      auto* previous_activity = runtime::AnalysisActivity::current;
      auto compared = [&] {
        const runtime::AnalysisActivity::Scope recording(&installed);
        return rfdetr::MakeRfdetrAnalysisProvider(treatment);
      }();
      CHECK(runtime::AnalysisActivity::current == previous_activity);
      CHECK(installed.input_allocations == 1);

      // Give each retained graph its own result planes, all fed from the same source and final input.
      struct Slot {
        runtime::AnalysisAnnotationStorage output;
        std::vector<torch::Tensor> planes;
      };

      std::vector<Slot> additional;
      if (retained_slots)
        additional.reserve(retained_slots - 1);
      for (std::size_t slot = 1; slot < retained_slots; ++slot) {
        auto capacity = admitted;
        if (slot % 2)
          capacity.candidates = 1;
        frame.Reserve(region, capacity);
        additional.push_back({frame.output, std::move(frame.planes)});
      }
      frame.Reserve(region, admitted);
      frame.output.ranking.emplace();
      auto result = frame.Submit(*compared);
      REQUIRE(result.terminal() == runtime::AnalysisTerminal::Completed);
      if (treatment.lane.retirement)
        CHECK(treatment.lane.retirement->fact().reservations == 1);
      const auto active = *frame.output.ranking;
      REQUIRE(frame.Submit(*compared).terminal() == runtime::AnalysisTerminal::Refused);
      CHECK(*frame.output.ranking == active);
      REQUIRE(compared->ReleaseAfterCompletion(std::move(result)));
      REQUIRE(frame.output.count.value() == 2);
      const auto& work = *frame.output.ranking;
      CHECK(work.operation == mmltk::frameworks::reflection::enum_name(method));
      CHECK(work.provider == artifact.backend_name());
      CHECK(std::cmp_equal(
          work.ordered_per_row,
          method == rfdetr::PostprocessSelectionMethod::Bounded ? 2 : 2 * config.num_classes));
      if (reference.empty())
        for (const auto& plane : frame.planes)
          reference.push_back(plane.cpu().clone());
      else {
        REQUIRE(frame.planes.size() == reference.size());
        for (unsigned i = 0; i < reference.size(); ++i)
          CHECK(torch::equal(frame.planes[i].cpu(), reference[i]));
      }
      frame.output.count.Reset();
      auto malformed = frame.output.source_region;
      malformed.width = 0;
      CHECK(frame.Submit(*compared, {&malformed, 1}, {&frame.output, 1}).terminal() ==
            runtime::AnalysisTerminal::InvalidInput);
      CHECK(frame.output.ranking->operation.empty());
      auto last = frame.Submit(*compared);
      const auto issued = last.terminal();
      const bool released = compared->ReleaseAfterCompletion(std::move(last));
      CAPTURE(issued, last.terminal(), compared->physical_status(), method, frame.requested);
      REQUIRE(released);
      REQUIRE_FALSE(frame.output.ranking->operation.empty());
      // Changing only the source argument cannot change a prepared tensor.
      const auto lane = reinterpret_cast<std::uintptr_t>(stream.get());
      const auto input = compared->AcquireInput(lane);
      REQUIRE(input.tensor.device_data);
      REQUIRE(input.tensor.shape ==
              runtime::RuntimeShape{4, {1, 3, config.resolution, config.resolution}});
      const auto input_bytes = torch::from_blob(
          input.tensor.device_data, {static_cast<std::int64_t>(input.tensor.capacity_bytes)},
          frame.pixels.options());
      const auto retained_input = input_bytes.cpu().clone();
      auto original_pixels = std::exchange(frame.pixels, torch::full_like(frame.pixels, 7));
      frame.output.count.Reset();
      auto prepared = frame.Submit(*compared, {&frame.output.source_region, 1}, {&frame.output, 1},
                                   input.tensor.device_data);
      REQUIRE(compared->ReleaseAfterCompletion(std::move(prepared)));
      frame.pixels = std::move(original_pixels);
      const auto check_product = [&](std::string_view phase) {
        REQUIRE(compared->AcquireInput(lane).tensor == input.tensor);
        CHECK(torch::equal(input_bytes.cpu(), retained_input));
        for (unsigned i = 0; i < reference.size(); ++i) {
          CAPTURE(phase, method, i, frame.requested);
          const auto actual = frame.planes[i].cpu();
          if (artifact.kind == rfdetr::InferenceArtifactKind::Weights &&
              reinterpret_cast<std::uintptr_t>(frame.planes[i].data_ptr()) ==
                  frame.output.masks.address &&
              frame.output.masks.element_type == runtime::AnalysisElementType::Float32) {
            // FP32 tracing moves from recorded ATen to its profiling executor after
            // warm-up. Keep the existing native parity tolerance for mask arithmetic;
            // the retained input and every other output plane remain byte-exact.
            const auto values = frame.Read(frame.output.masks, at::kFloat).flatten();
            const auto expected =
                torch::from_blob(reference[i].data_ptr(), values.sizes(), torch::kFloat32);
            CHECK(torch::allclose(values, expected, tolerance, tolerance));
            continue;
          }
          const auto matches = torch::equal(actual, reference[i]);
          if (!matches) {
            const auto changed = torch::nonzero(actual != reference[i]).flatten();
            const auto first = changed[0].item<std::int64_t>();
            CAPTURE(first, actual[first].item<int>(), reference[i][first].item<int>(),
                    changed.numel());
            CHECK(matches);
          }
        }
      };
      check_product("prepared input");
      frame.output.count.Reset();
      {
        auto captured = compared->Capture(input, frame.output);
        if (!captured.selection) {
          REQUIRE_FALSE(captured.refusal.empty());
          auto ordinary = frame.Submit(*compared);
          REQUIRE(compared->ReleaseAfterCompletion(std::move(ordinary)));
          check_product("ordinary after unsupported capture");
        } else {
          REQUIRE(tensorrt);
          REQUIRE(captured.inference != 0);
          REQUIRE(captured.scratch);
          REQUIRE(captured.product.masks_available);
          REQUIRE(captured.product.proposals_available);
          REQUIRE(captured.product.count.pending());
          cudaGraphExec_t forward{}, selection{};
          const test::ScopedTestCleanup retire([&] {
            static_cast<void>(cudaStreamSynchronize(stream.get()));
            if (selection)
              static_cast<void>(cudaGraphExecDestroy(selection));
            if (forward)
              static_cast<void>(cudaGraphExecDestroy(forward));
          });
          MMLTK_REQUIRE_CUDA(
              cudaGraphInstantiate(&forward, reinterpret_cast<cudaGraph_t>(captured.inference), 0));
          MMLTK_REQUIRE_CUDA(cudaGraphInstantiate(
              &selection, reinterpret_cast<cudaGraph_t>(captured.selection), 0));
          for (unsigned replay = 0; replay < 2; ++replay) {
            for (auto& plane : frame.planes)
              plane.fill_(255);
            MMLTK_REQUIRE_CUDA(cudaGraphLaunch(forward, stream.get()));
            MMLTK_REQUIRE_CUDA(cudaGraphLaunch(selection, stream.get()));
            auto output = captured.product;
            REQUIRE(captured.EnqueueCountReadback(lane) == runtime::kRuntimeSuccess);
            MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
            output.count.SettleAfterCompletion(output.value_capacity);
            REQUIRE(output.count.value() == 2);
            REQUIRE(captured.product.count.pending());
            check_product("captured replay");
          }
        }
      }
      if (retained_slots) {
        const test::ScopedEnvironmentVariable comparison("MMLTK_LIVE_DISPATCH_COMPARISON",
                                                         "Device");
        // Exercise the real mask engine, its selected-output graph, the joined
        // forward and the source-driven receipt on an independent upload lane.
        test::ScopedTestStream producer(device);
        std::shared_ptr admission{
          test::allocate_cuda_test_object<live::detail::DeviceFrameAdmission>()};
        auto marker = test::allocate_cuda_test_object<live::detail::DeviceFrameGeneration>();
        MMLTK_REQUIRE_CUDA(cudaMemsetAsync(admission.get(), 0, sizeof(*admission), producer.get()));
        auto image = std::make_shared<live::DeviceFrameView>();
        image->capture_identity = {1, 1};
        image->capture.identity = {1, 1};
        image->capture.source_extent = image->allocation_extent =
            image->initialized_extent = {32, 32};
        image->capture.sampled = {0, 0, 32, 32};
        image->requested_order = frame.requested;
        image->clean_order = frame.stored;
        image->width = image->height = image->region.width = image->region.height = 32;
        image->pixels = image->allocation_base =
            reinterpret_cast<CUdeviceptr>(frame.pixels.data_ptr());
        image->pitch_bytes = 96;
        image->allocation_bytes = frame.pixels.nbytes();
        image->ready = frame.ready.get();
        image->stream = producer.get();
        image->admission = admission.get();
        image->admission_owner = admission;
        image->publication = marker.get();
        const auto publish = [&](std::uint64_t ordinal, std::uint64_t session = 1) {
          image->arrival = {session, ordinal, 1, 1};
          image->frame = {session, ordinal};
          REQUIRE(live::detail::produce_frame(
                      marker.get(),
                      {admission.get(), frame.pixels.data_ptr<std::uint8_t>(), session, ordinal},
                      false, producer.get()) == cudaSuccess);
          MMLTK_REQUIRE_CUDA(cudaEventRecord(frame.ready.get(), producer.get()));
        };
        frame.output.count.Reset();
        auto invalid = frame.output;
        invalid.source_region.width = 0;
        CHECK_THROWS_AS(compared->Capture(input, invalid), std::invalid_argument);
        invalid = frame.output;
        invalid.value_capacity = 0;
        CHECK_THROWS_AS(compared->Capture(input, invalid), std::invalid_argument);
        live::LiveGpuPipeline pipeline;
        const std::array providers{compared};
        const std::array commands{stream.get()};
        std::span output{&frame.output, 1};
        publish(1);
        runtime::AnalysisActivity setup;
        {
          const runtime::AnalysisActivity::Scope recording(&setup);
          REQUIRE(pipeline.Prepare(image, 50, 0, providers, commands, output));
        }
        INFO(pipeline.facts().reason);
        REQUIRE(pipeline.CanPublish(image));
        CHECK(setup.control_allocations == 1);
        CHECK(setup.control_registrations == 1);
        CHECK(setup.input_allocations == 0);
        CHECK(setup.input_binding_changes == 1);
        CHECK(setup.selection_pools == 1);
        CHECK(setup.count_readback_bytes >= sizeof(std::int64_t));
        const auto usable = [](const runtime::AnalysisAnnotationStorage& product,
                               std::size_t expected) {
          REQUIRE_FALSE(product.count.pending());
          REQUIRE(product.count.value() == expected);
          REQUIRE(product.proposals_available);
          REQUIRE(product.masks_available);
          REQUIRE(product.valid_planes(runtime::AnalysisPlaneUse::Initialized));
        };
        pipeline.Submit(*image, commands);
        REQUIRE(pipeline.Finish(output).valid());
        CHECK_FALSE(pipeline.facts().device_launched);
        usable(frame.output, 2);
        const auto* first_count = frame.output.count.device_view();
        REQUIRE(first_count);
        std::set<const std::int64_t*> counts{first_count};
        frame.output.count.Reset();
        const auto check_reused_input = [](const runtime::AnalysisActivity& activity) {
          CHECK(activity.input_allocations == 0);
          CHECK(activity.input_binding_changes == 0);
          CHECK(activity.control_allocations == 0);
          CHECK(activity.control_registrations == 0);
        };
        for (std::size_t slot = 1; slot <= additional.size(); ++slot) {
          CAPTURE(slot);
          auto& slot_output = additional[slot - 1].output;
          std::span products{&slot_output, 1};
          runtime::AnalysisActivity installed_slot;
          {
            const runtime::AnalysisActivity::Scope recording(&installed_slot);
            REQUIRE(pipeline.Prepare(image, 50, slot, providers, commands, products));
          }
          REQUIRE(pipeline.CanPublish(image));
          REQUIRE(pipeline.Destination(0) == input.tensor.device_data);
          check_reused_input(installed_slot);
          CHECK(installed_slot.selection_pools == 1);
          CHECK(installed_slot.count_registrations == 1);
          runtime::AnalysisActivity submitted;
          {
            const runtime::AnalysisActivity::Scope recording(&submitted);
            pipeline.Submit(*image, commands);
            REQUIRE(pipeline.Finish(products).valid());
          }
          CHECK(submitted.count_registrations == 0);
          CHECK(submitted.count_readback_bytes == sizeof(std::int64_t));
          usable(slot_output, slot % 2 ? 1 : 2);
          REQUIRE(slot_output.count.device_view());
          CHECK(counts.insert(slot_output.count.device_view()).second);
          slot_output.count.Reset();
        }
        // An ordinary run needs its own registration even when every graph is retained.
        runtime::AnalysisActivity beside;
        {
          const runtime::AnalysisActivity::Scope recording(&beside);
          auto ordinary = frame.Submit(*compared, {&region, 1}, output, pipeline.Destination(0));
          REQUIRE(compared->ReleaseAfterCompletion(std::move(ordinary)));
        }
        CHECK(beside.count_registrations == 1);
        CHECK(beside.count_readback_bytes == sizeof(std::int64_t));
        usable(frame.output, 2);
        CHECK_FALSE(counts.contains(frame.output.count.device_view()));
        std::vector<torch::Tensor> host;
        for (const auto& plane : frame.planes)
          host.push_back(plane.cpu().clone());
        for (const auto& slot : additional) {
          REQUIRE(slot.planes.size() == host.size());
          for (std::size_t i = 0; i < host.size(); ++i)
            CHECK(torch::equal(slot.planes[i].cpu(), host[i].narrow(0, 0, slot.planes[i].numel())));
        }
        frame.output.count.Reset();
        runtime::AnalysisActivity replay;
        {
          const runtime::AnalysisActivity::Scope recording(&replay);
          REQUIRE(pipeline.Prepare(image, 50, 0, providers, commands, output));
          pipeline.Arm(image);
          MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
          publish(2);
          pipeline.SourceReady(image);
          REQUIRE(pipeline.Finish(output).valid());
        }
        check_reused_input(replay);
        CHECK(replay.count_registrations == 0);
        CHECK(replay.selection_pools == 0);
        CHECK(replay.output_allocations == 0);
        CHECK(replay.count_readback_bytes == sizeof(std::int64_t));
        CHECK(replay.receipt_readback_bytes >= sizeof(live::detail::DeviceFrameContinuation));
        REQUIRE(pipeline.disposition() == live::detail::DeviceFrameDisposition::Completed);
        REQUIRE(pipeline.facts().device_launched);
        usable(frame.output, 2);
        CHECK(frame.output.count.device_view() == first_count);
        for (unsigned i = 0; i < host.size(); ++i)
          CHECK(torch::equal(frame.planes[i].cpu(), host[i]));
        // Present the same completed generation again, then exercise newer
        // publications without giving the host any detection-start decision.
        frame.output.count.Reset();
        REQUIRE(pipeline.Prepare(image, 50, 0, providers, commands, output));
        const auto prior = std::make_shared<const live::DeviceFrameView>(*image);
        const auto arm = [&] {
          pipeline.Arm(prior);
          MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
        };
        using Disposition = live::detail::DeviceFrameDisposition;
        const auto reject = [&](Disposition expected) {
          pipeline.SourceReady(image);
          CHECK_FALSE(pipeline.Finish(output).valid());
          CHECK(pipeline.disposition() == expected);
          CHECK_FALSE(pipeline.facts().device_launched);
        };
        arm();
        reject(Disposition::Superseded);
        publish(3);
        MMLTK_REQUIRE_CUDA(cudaEventSynchronize(frame.ready.get()));
        arm();
        reject(Disposition::Cancelled);  // Newest generation published before the arm.
        arm();
        publish(4);
        MMLTK_REQUIRE_CUDA(cudaEventSynchronize(frame.ready.get()));
        pipeline.Withdraw();
        arm();
        reject(Disposition::Cancelled);  // Captured a withdrawn ticket.
        arm();
        publish(5, 2);
        reject(Disposition::Cancelled);  // Different producer session.
        arm();
        publish(6);
        image->publication = nullptr;
        reject(Disposition::Cancelled);  // Incompatible read still settles on the GPU.
        image->publication = marker.get();
        arm();
        publish(8);
        publish(7);
        reject(Disposition::Superseded);  // Newer producer marker already visible.
        arm();
        pipeline.Withdraw();
        REQUIRE(pipeline.Close() == cudaSuccess);
      }
      REQUIRE(compared->Shutdown());
      if (treatment.lane.retirement) {
        frame.output.count.Reset();
        CHECK(treatment.lane.retirement->fact().reservations == 0);
      }
      CHECK(frame.Submit(*compared).terminal() == runtime::AnalysisTerminal::Refused);
      CHECK(frame.output.ranking->operation.empty());
    }
    // Resume the original boxes-only confidence refusal treatment.
    frame.Reserve(region, boxes_only);
    frame.output.proposals_xyxy = {};
    auto reject_scores = rfdetr::MakeRfdetrAnalysisProvider(options, 1.F);
    frame.output.count.Reset();
    run(*reject_scores);
    CHECK(frame.output.count.value() == 0);
    CHECK(reject_scores->Shutdown());
    if (tensorrt) {
      // Retaining a deferred reader changes the raw mask address on the next
      // submission. The previous model-resolution values remain readable.
      auto mask_backend = rfdetr::make_rfdetr_runtime_backend(options);
      const auto shape = mask_backend->model_info().input.shape;
      auto pixels = torch::zeros(at::IntArrayRef(shape.extents.data(), shape.rank),
                                 torch::TensorOptions().device(torch::kCUDA).dtype(at::kFloat));
      runtime::RuntimeTensorBuffer input{pixels.data_ptr(), pixels.nbytes(), shape,
                                         runtime::RuntimeElementType::Float32};
      TensorRtGraphObservation held;
      auto warm = mask_backend->Prime(input);
      mask_backend->ReleaseAfterCompletion(std::move(warm));
      std::array<rfdetr::RfdetrOutputSelection, 1> selections;
      const auto select = [&](float value) {
        pixels.fill_(value);
        frame.Reserve(region, admitted);
        auto submission = mask_backend->Run(input, {&frame.output, 1}, selections, true);
        mask_backend->ReleaseAfterCompletion(std::move(submission));
        REQUIRE(selections[0].mask_logits);
        const auto& mask = *selections[0].mask_logits;
        return torch::from_blob(mask.device_data,
                                at::IntArrayRef(mask.shape.extents.data(), mask.shape.rank),
                                pixels.options())
            .cpu();
      };
      const auto original_masks = select(-1);
      const auto held_masks = selections[0];
      REQUIRE(held.launches == 1);
      const auto next = select(1);
      REQUIRE(held_masks.mask_logits->device_data != selections[0].mask_logits->device_data);
      CHECK_FALSE(torch::equal(original_masks, next));
      CHECK(torch::equal(original_masks, torch::from_blob(held_masks.mask_logits->device_data,
                                                          original_masks.sizes(), pixels.options())
                                             .cpu()));
      CHECK(torch::equal(next, select(1)));
      held.CheckSingleRetirement();
      CHECK(mask_backend->Close() == cudaSuccess);
      // The model-only profile stages changing source slots into fixed crop bindings.
      for (unsigned count : {1U, 3U}) {
        TensorRtGraphObservation replay;
        const std::array sources{torch::zeros_like(pixels), torch::ones_like(pixels)};
        std::vector<torch::Tensor> bindings;
        std::vector<std::shared_ptr<rfdetr::RfdetrRuntimeBackend>> lanes;
        for (unsigned i = 0; i < count; ++i) {
          bindings.push_back(torch::empty_like(pixels));
          if (!i)
            lanes.push_back(rfdetr::make_rfdetr_runtime_backend(options));
          else {
            const auto worker = c10::cuda::getStreamFromPool(false, pixels.get_device());
            lanes.push_back(
                lanes.front()->MakeLane({reinterpret_cast<std::uintptr_t>(worker.stream()), true}));
          }
        }
        for (unsigned source_index : {0U, 1U, 0U}) {
          for (auto& binding : bindings)
            binding.copy_(sources[source_index]);
          c10::cuda::getCurrentCUDAStream().synchronize();
          std::vector<runtime::RuntimeSubmission> pending;
          for (unsigned i = 0; i < count; ++i)
            pending.push_back(lanes[i]->Prime({bindings[i].data_ptr(), bindings[i].nbytes(), shape,
                                               runtime::RuntimeElementType::Float32}));
          for (unsigned i = 0; i < count; ++i)
            lanes[i]->ReleaseAfterCompletion(std::move(pending[i]));
        }
        CHECK(replay.begins == count);
        CHECK(replay.launches == 2 * count);
        CHECK(replay.destroys == 0);
        for (auto& lane : lanes)
          REQUIRE(lane->Close() == cudaSuccess);
        CHECK(replay.destroys == count);
      }
      {
        TensorRtGraphObservation ordinary;
        const c10::cuda::CUDAStreamGuard default_stream(
            c10::cuda::getDefaultCUDAStream(static_cast<c10::DeviceIndex>(device)));
        auto borrowed = options;
        borrowed.lane.command_stream = {0, true};
        const auto installed = rfdetr::MakeRfdetrAnalysisProvider(borrowed);
        REQUIRE(installed->primed());
        AnalysisTestFrame on_default(nullptr);
        on_default.Reserve(region, admitted);
        auto result = on_default.Submit(*installed);
        REQUIRE(result.terminal() == runtime::AnalysisTerminal::Completed);
        CHECK(result.identity() == runtime::AnalysisIdentity{1, 1});
        CHECK(result.completion().producer_stream == 0);
        REQUIRE(installed->ReleaseAfterCompletion(std::move(result)));
        CHECK(on_default.output.count.value() == admitted.candidates);
        CHECK(on_default.Read(on_default.output.colors_rgb, at::kByte).ne(255).any().item<bool>());
        const auto independent = installed->MakeLane({0, true}, {});
        REQUIRE(independent);
        CHECK(independent->primed());
        CHECK(independent->catalog() == installed->catalog());
        CHECK(installed->Shutdown());
        // Closing the original context leaves the shared engine usable by its sibling.
        on_default.output.count.Reset();
        // CLEANUP-OFF: This sibling-after-shutdown assertion and the keypoint catalog case independently exercise the required Submit/Completed/Release protocol, with different providers and lifetimes.
        auto next_result = on_default.Submit(*independent);
        REQUIRE(next_result.terminal() == runtime::AnalysisTerminal::Completed);
        REQUIRE(independent->ReleaseAfterCompletion(std::move(next_result)));
        // CLEANUP-ON
        CHECK(on_default.output.count.value() == admitted.candidates);
        CHECK(independent->Shutdown());
        CHECK(ordinary.begins == 0);
        CHECK(ordinary.launches == 0);
      }
      for (const auto status : {cudaErrorMemoryAllocation, cudaErrorInvalidResourceHandle}) {
        TensorRtGraphObservation refused;
        auto admission = options;
        admission.selection.proof =
            std::make_shared<const rfdetr::ClassArtifactAdmission>(artifact.path);
        const std::weak_ptr<const rfdetr::ClassArtifactAdmission> storage =
            admission.selection.proof;
        if (status == cudaErrorMemoryAllocation) {
          refused.instantiate_failure = status;
          CHECK_CUDA_FAILURE(status, "instantiate TensorRT inference graph",
                             rfdetr::MakeRfdetrAnalysisProvider(admission));
        } else {
          refused.begin_failure = status;
          const auto failed = rfdetr::MakeRfdetrAnalysisProvider(admission);
          CHECK_FALSE(failed->primed());
          CHECK(failed->physical_status() == status);
          CHECK_FALSE(failed->Shutdown());
        }
        CHECK(refused.begins == 1);
        CHECK(refused.ends == static_cast<unsigned>(status == cudaErrorMemoryAllocation));
        CHECK(refused.launches == 0);
        admission.selection.proof.reset();
        CHECK(storage.expired() == (status == cudaErrorMemoryAllocation));
      }
    }
  }
  if (bgr) {
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
    frame.pixels = torch::Tensor{};
    bgr.Complete({.original = true, .visible = true, .valid_payload = false});
  }
}

TEST_CASE("Segmentation providers deliver the requested planes at crop and model sizes",
          "[model][rfdetr][analysis][gpu]") {
  check_provider_inputs(std::nullopt);
}

TEST_CASE(
    "Segmentation providers retain one BGR grant through receipts and shutdown on physical storage",
    "[rfdetr][analysis][dma_inputs]") {
  SECTION("authorized file") {
    check_provider_inputs(false);
  }
  SECTION("enrolled raw") {
    check_provider_inputs(true);
  }
}

TEST_CASE("Native provider retains partial model custody until initialization work is settled",
          "[model][rfdetr][analysis][gpu]") {
  const auto device_count = test::checked_cuda_device_count();
  if (!device_count)
    SKIP("CUDA unavailable");
  const test::ScopedTempDir root("native-provider-custody");
  rfdetr::ModelArtifactRequest artifact;
  artifact.weights_path = root / "model.native.pt";
  auto config = rfdetr::native_config_from_preset(rfdetr::model_presets().front());
  config.resolution = config.patch_size * config.num_windows * 2;
  config.num_classes = 2;
  config.num_queries = config.num_select = 1;
  const auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog({"object"}));
  {
    rfdetr::NativeRfDetrModel model(config, layout);
    rfdetr::save_native_checkpoint(
        artifact.weights_path,
        native_checkpoint(rfdetr::collect_module_state(model), config, layout));
  }
  const test::ScopedTestStream stream(0);

  struct Scenario {
    cudaError_t event, settle, expected;
  };

  for (const auto [event, settle, expected] : std::array{
         Scenario{cudaErrorMemoryAllocation, cudaSuccess, cudaSuccess},
         Scenario{cudaErrorMemoryAllocation, cudaErrorIllegalAddress, cudaErrorIllegalAddress},
         Scenario{cudaErrorLaunchFailure, cudaErrorIllegalAddress, cudaErrorLaunchFailure}}) {
    CAPTURE(event, settle);
    rfdetr::RfdetrRuntimeBackendOptions options{
      .artifacts = artifact,
      .selection = {std::make_shared<const rfdetr::ClassArtifactAdmission>(artifact.weights_path)},
      .lane = {.command_stream = {reinterpret_cast<std::uintptr_t>(stream.get()), true},
               .maximum_detections = 1,
               .native_precision = rfdetr::ComputePrecision::Float32}};
    const std::weak_ptr<const rfdetr::ClassArtifactAdmission> backing = options.selection.proof;
    NativeInstallationFault fault{stream.get(), event, settle};
    ScopedObservation binding{fault};
    if (expected == cudaSuccess) {
      try {
        static_cast<void>(rfdetr::MakeRfdetrAnalysisProvider(options));
        FAIL("refused completion event unexpectedly produced a working provider");
      } catch (const gpu::CudaError& failure) {
        CHECK(failure.status() == event);
      }
    } else {
      auto provider = rfdetr::MakeRfdetrAnalysisProvider(options);
      REQUIRE(provider);
      CHECK(provider->physical_status() == expected);
      CHECK_FALSE(provider->Shutdown());
      CHECK(provider->physical_status() == expected);
    }
    REQUIRE(fault.injected);
    CHECK((fault.synchronizations > 0) == (event == cudaErrorMemoryAllocation));
    options.selection.proof.reset();
    CHECK(backing.expired() == (expected == cudaSuccess));
  }
  {
    REQUIRE(device_count <= std::numeric_limits<c10::DeviceIndex>::max());
    rfdetr::RfdetrRuntimeBackendOptions options{
      .artifacts = artifact,
      .selection = {std::make_shared<const rfdetr::ClassArtifactAdmission>(artifact.weights_path)},
      .lane = {.device = device_count,
               .command_stream = {reinterpret_cast<std::uintptr_t>(stream.get()), true},
               .maximum_detections = 1,
               .native_precision = rfdetr::ComputePrecision::Float32}};
    const std::weak_ptr<const rfdetr::ClassArtifactAdmission> backing = options.selection.proof;
    auto provider = rfdetr::MakeRfdetrAnalysisProvider(options);
    REQUIRE(provider);
    CHECK(provider->physical_status() == cudaErrorInvalidDevice);
    CHECK_FALSE(provider->Shutdown());
    provider.reset();
    options.selection.proof.reset();
    CHECK_FALSE(backing.expired());
  }
  {
    c10::cuda::CUDAStreamGuard guard(c10::cuda::getStreamFromExternal(stream.get(), 0));
    auto proof = std::make_shared<const rfdetr::ClassArtifactAdmission>(artifact.weights_path);
    rfdetr::NativeInferenceLane lane(0, {reinterpret_cast<std::uintptr_t>(stream.get()), true}, {},
                                     {}, proof);
    CHECK(lane.class_artifact() == proof);
    lane.Initialize(artifact.weights_path, artifact,
                    {1, 1, rfdetr::CompilationMode::kNone, rfdetr::ComputePrecision::Float32}, {});
    NativeInstallationFault fault{stream.get(), cudaSuccess, cudaErrorIllegalAddress, true};
    ScopedObservation binding{fault};
    CHECK(lane.Close() == cudaErrorIllegalAddress);
    CHECK(lane.class_artifact() == proof);
    fault.settle = cudaSuccess;
    CHECK(lane.Close() == cudaSuccess);
    CHECK(fault.synchronizations == 2);
    CHECK(lane.Close() == cudaSuccess);
    CHECK(fault.synchronizations == 2);
  }
}

TEST_CASE(
    "Native keypoint validation maps classes and named joints in both metric and sample directions",
    "[model][rfdetr][validation][keypoints][gpu]") {
  const bool renamed_outputs = GENERATE(false, true);
  REQUIRE(test::checked_cuda_device_count() > 0);
  const test::ScopedTempDir root("named-joint-validation");
  auto config = rfdetr::native_config_from_preset(
      *rfdetr::find_model_preset_by_weight_filename("rf-detr-keypoint-preview-xlarge.pth"));
  config.resolution = config.patch_size * config.num_windows * 2;
  config.num_queries = 4;
  config.num_select = 1;
  config.group_detr = 1;
  config.num_classes = 4;
  config.keypoints_per_class = {2, 17, 0, 0};
  const data_test::FixtureSpec fixture{.root_dir = root.path().string(),
                                       .width = config.resolution,
                                       .height = config.resolution,
                                       .num_images = 2,
                                       .background_images = 0};
  data_test::create_keypoint_dataset(fixture);
  data_test::compile_existing_fixture(fixture);
  auto source = data::CompiledDataset::open(data_test::compiled_bin_path(fixture));
  const auto original = source.class_catalog()->record();
  class_data::OrderedClassCatalog reordered;
  reordered.names = {original.names[1], original.names[0], original.names[2]};
  reordered.keypoints =
      std::vector{class_data::permute_keypoint_schema(original.keypoints->at(1),
                                                      std::array<class_data::JointIndex, 2>{1, 0}),
                  original.keypoints->at(0), original.keypoints->at(2)};
  const auto layout = rfdetr::native_training_class_layout(class_data::ClassCatalog(reordered));
  const auto weights = root / "named-joints.pt";
  {
    torch::manual_seed(71);
    rfdetr::NativeRfDetrModel model(config, layout);
    {
      torch::NoGradGuard guard;
      const auto parameters = model.named_parameters();
      parameters["class_embed.weight"].zero_();
      parameters["class_embed.bias"].fill_(-10);
      parameters["class_embed.bias"][0].fill_(10);
      parameters["keypoint_embed.layers.2.weight"].normal_(0, .01);
      // This fixture needs all twelve foreground query/class pairs before
      // thresholding. Keep joint-derived class boosts neutral and unused slots
      // below every bound class; coordinates retain their independent variation.
      constexpr auto class_channel = static_cast<std::int64_t>(
          rfdetr::KeypointPredictionPacket::index<^^rfdetr::KeypointPrediction::class_logit>());
      parameters["keypoint_embed.layers.2.weight"][class_channel].zero_();
      parameters["keypoint_embed.layers.2.bias"][class_channel].zero_();
      for (std::size_t slot = 0; slot < layout.slots.size(); ++slot)
        if (layout.slots[slot].role != rfdetr::ClassSlotRole::Foreground)
          parameters["class_embed.bias"][static_cast<std::int64_t>(slot)].fill_(-100);
    }
    auto checkpoint = native_checkpoint(rfdetr::collect_module_state(model), config, layout);
    rfdetr::save_native_checkpoint(weights, checkpoint);
  }
  const test::ScopedTestStream stream;
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.get()),
                                               true};
  rfdetr::PredictRequest predict;
  predict.weights_path = weights;
  predict.preset_name = config.preset_name;
  predict.resolution = config.resolution;
  predict.source_kind = rfdetr::PredictSourceKind::CompiledDataset;
  predict.compiled_path = data_test::compiled_bin_path(fixture);
  predict.backend = rfdetr::InferenceArtifactKind::Weights;
  predict.precision = rfdetr::ComputePrecision::Float32;
  predict.compilation_mode = rfdetr::CompilationMode::kNone;
  predict.include_masks = false;
  predict.max_dets_per_image = 1;
  predict.progress_bar = false;
  std::array<rfdetr::Prediction, 2> expected;
  {
    bool first_current = true;
    rfdetr::ArtifactEvidence first{std::make_shared<const rfdetr::ClassArtifactAdmission>(weights),
                                   [&](std::stop_token) {
                                     if (!first_current)
                                       throw std::runtime_error("old native selection changed");
                                   }};
    rfdetr::PredictionSession session;
    const auto result =
        session.Run(predict, command,
                    {.selection = first, .completed = [&](const auto& record, auto, const auto&) {
                       REQUIRE(record.detections.size() == 1);
                       REQUIRE(record.detections.front().class_reference == 0);
                       REQUIRE(record.detections.front().keypoints.size() == 2);
                       expected.at(record.dataset_index) = record.detections.front();
                     }});
    REQUIRE(result.processed_images == 2);
    first_current = false;
    std::stop_source withdraw;
    rfdetr::ArtifactEvidence fresh{first.proof, [&](std::stop_token token) {
                                     if (token == withdraw.get_token())
                                       withdraw.request_stop();
                                   }};
    REQUIRE(session.Run(predict, command, {.selection = fresh}).processed_images == 2);
    CHECK(session.Run(predict, command, {.stop = withdraw.get_token()}).cancelled);
    CHECK_THROWS_WITH(session.Run(predict, command, {.selection = first}),
                      "old native selection changed");
  }
  rfdetr::ExportOnnxRequest exported;
  exported.deployment.precision = rfdetr::DeploymentPrecision::Float32;
  exported.weights_path = weights;
  exported.output_path = root / "named-joints.onnx";
  exported.preset_name = config.preset_name;
  exported.resolution = config.resolution;
  rfdetr::export_onnx(exported);
  const auto inspected = rfdetr::load_onnx_model_info(exported.output_path);
  REQUIRE(inspected.output_contract);
  CHECK(inspected.output_contract->task == rfdetr::ModelTask::Keypoints);
  CHECK(inspected.output_contract->keypoints_per_class == config.keypoints_per_class);
  CHECK(inspected.class_layout == layout);
  REQUIRE(inspected.outputs.size() == 3);
  CHECK(inspected.outputs[0].name == "pred_logits");
  CHECK(inspected.outputs[1].name == "pred_boxes");
  CHECK(inspected.outputs[2].name == "pred_keypoints");
  if (renamed_outputs) {
    // Exercise embedded roles through the real ONNX and engine repeated-lane
    // comparisons below, alongside the original canonical-name case.
    auto renamed_model = read_fixture_graph(exported.output_path);
    rename_and_reverse_prediction_outputs(renamed_model);
    write_fixture_graph(exported.output_path, renamed_model);
    const auto renamed_info = rfdetr::load_onnx_model_info(exported.output_path);
    CHECK(renamed_info.output_contract == inspected.output_contract);
    CHECK(renamed_info.class_layout == inspected.class_layout);
    CHECK(renamed_info.outputs.front().name == "producer_pred_keypoints");
    CHECK(renamed_info.outputs.front().role == rfdetr::RfdetrOutputRole::Keypoints);
  }
  {
    c10::cuda::CUDAStreamGuard guard(c10::cuda::getStreamFromExternal(stream.get(), 0));
    const auto options = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kFloat);
    constexpr std::uint32_t candidates = 12, joints = 17;
    auto input = torch::zeros({1, 3, config.resolution, config.resolution}, options);
    auto boxes = torch::empty({candidates, 4}, options),
         scores = torch::empty({candidates}, options);
    auto classes = torch::empty({candidates}, options.dtype(torch::kInt)),
         counts = torch::empty({candidates}, options.dtype(torch::kInt));
    auto points = torch::empty({candidates, joints, runtime::kAnalysisKeypointChannels}, options);
    std::array<runtime::AnalysisAnnotationStorage, 1> annotations{
      {{.source_region = {.width = 32, .height = 32},
        .value_capacity = candidates,
        .boxes_xyxy = {reinterpret_cast<std::uintptr_t>(boxes.data_ptr()),
                       boxes.nbytes(),
                       {2, {candidates, 4}},
                       runtime::AnalysisElementType::Float32},
        .class_references = {reinterpret_cast<std::uintptr_t>(classes.data_ptr()),
                             classes.nbytes(),
                             {1, {candidates}},
                             runtime::AnalysisElementType::Int32},
        .confidences = {reinterpret_cast<std::uintptr_t>(scores.data_ptr()),
                        scores.nbytes(),
                        {1, {candidates}},
                        runtime::AnalysisElementType::Float32},
        .keypoint_capacity = joints,
        .keypoints = {reinterpret_cast<std::uintptr_t>(points.data_ptr()),
                      points.nbytes(),
                      {3,
                       {candidates, joints,
                        static_cast<std::uint32_t>(runtime::kAnalysisKeypointChannels)}},
                      runtime::AnalysisElementType::Float32},
        .keypoint_counts = {reinterpret_cast<std::uintptr_t>(counts.data_ptr()),
                            counts.nbytes(),
                            {1, {candidates}},
                            runtime::AnalysisElementType::Int32}}}};
    rfdetr::ModelArtifactRequest artifact;
    artifact.onnx_path = exported.output_path;
    auto backend = rfdetr::make_rfdetr_runtime_backend(
        {.artifacts = artifact,
         .backend = rfdetr::InferenceArtifactKind::Onnx,
         .lane = {.device = 0,
                  .command_stream = command,
                  .static_resolution = static_cast<std::uint32_t>(config.resolution),
                  .maximum_detections = candidates}});
    const runtime::RuntimeTensorBuffer input_buffer{
      input.data_ptr(),
      input.nbytes(),
      {4, {1, 3, config.resolution, config.resolution}},
      runtime::RuntimeElementType::Float32};
    torch::Tensor original_scores;
    cudaEvent_t completion{};
    for (const float threshold : {0.F, 1.F, 0.F}) {
      auto submitted = backend->Run(input_buffer, annotations, {}, false, threshold);
      completion = reinterpret_cast<cudaEvent_t>(submitted.completion_event());
      backend->ReleaseAfterCompletion(std::move(submitted));
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
      annotations[0].count.SettleAfterCompletion(candidates);
      CHECK(annotations[0].count.value() == (threshold == 1.F ? 0 : candidates));
      CHECK(annotations[0].keypoints_available);
      const auto host_counts = counts.to(torch::kCPU).contiguous();
      CHECK(std::set<std::int32_t>(host_counts.data_ptr<std::int32_t>(),
                                   host_counts.data_ptr<std::int32_t>() + candidates) ==
            std::set<std::int32_t>{0, 2, 17});
      if (!original_scores.defined())
        original_scores = scores.to(torch::kCPU).clone();
      else
        CHECK(torch::equal(original_scores, scores.to(torch::kCPU)));
    }
    std::array<rfdetr::RfdetrOutputSelection, 1> selections;
    NativeInstallationFault fault{.stream = stream.get(),
                                  .injected = true,
                                  .event = completion,
                                  .record = cudaErrorInvalidResourceHandle};
    ScopedObservation binding{fault};
    CHECK_CUDA_FAILURE(fault.record, "cudaEventRecord",
                       backend->Run(input_buffer, annotations, selections));
    CHECK(annotations[0].count.empty());
    CHECK_FALSE(annotations[0].keypoints_available);
    CHECK_FALSE(selections[0].keypoints);
    CHECK_FALSE(selections[0].keypoint_counts);
    CHECK_FALSE(selections[0].custody);
    binding.reset();
    auto retry = backend->Run(input_buffer, annotations, selections);
    backend->ReleaseAfterCompletion(std::move(retry));
    CHECK(annotations[0].keypoints_available);
    CHECK(selections[0].keypoints.has_value());
    CHECK(selections[0].keypoint_counts.has_value());
    CHECK(backend->Close() == runtime::kRuntimeSuccess);
  }
  rfdetr::BuildEngineRequest engine;
  engine.onnx_path = exported.output_path;
  engine.output_path = root / "named-joints.engine";
  engine.deployment.precision = rfdetr::DeploymentPrecision::Float32;
  rfdetr::build_tensorrt_engine(engine);
  CHECK(rfdetr::ClassArtifactAdmission(engine.output_path).output_contract() ==
        inspected.output_contract);
  // The Live provider consumes the same three immutable artifacts on its own lane.
  for (const auto kind :
       {rfdetr::InferenceArtifactKind::Weights, rfdetr::InferenceArtifactKind::Onnx,
        rfdetr::InferenceArtifactKind::TensorRt}) {
    CAPTURE(kind);
    c10::cuda::CUDAStreamGuard guard(c10::cuda::getStreamFromExternal(stream.get(), 0));
    rfdetr::ModelArtifactRequest selected = predict;
    if (kind != rfdetr::InferenceArtifactKind::Weights) {
      selected.weights_path.clear();
      if (kind == rfdetr::InferenceArtifactKind::Onnx)
        selected.onnx_path = exported.output_path;
      else
        selected.tensorrt_path = engine.output_path;
    }
    const auto path = rfdetr::resolve_inference_artifact(selected, {}).path;
    const auto descriptor = path.parent_path() / (path.filename().string() + ".selected.json");
    const auto primary_alias = root / (path.filename().string() + "-model-dir");
    const auto descriptor_alias = root / (path.filename().string() + "-descriptor-dir");
    const auto other = root / "empty-selection";
    std::filesystem::create_directory(other);
    std::filesystem::create_directory_symlink(path.parent_path(), primary_alias);
    std::filesystem::create_directory_symlink(descriptor.parent_path(), descriptor_alias);
    rfdetr::test_support::write_class_descriptor_fixture(
        descriptor, {1, io::sha256_hex(io::sha256_file(path)), layout});
    const auto proof = std::make_shared<const rfdetr::ClassArtifactAdmission>(path, descriptor);
    selected.class_layout_path = descriptor_alias / descriptor.filename();
    const auto alias = primary_alias / path.filename();
    if (kind == rfdetr::InferenceArtifactKind::Weights)
      selected.weights_path = alias;
    else if (kind == rfdetr::InferenceArtifactKind::Onnx)
      selected.onnx_path = alias;
    else
      selected.tensorrt_path = alias;
    rfdetr::RfdetrRuntimeBackendOptions backend_options{
      .artifacts = selected,
      .selection = {proof},
      .lane = {.command_stream = command,
               .maximum_detections = 12,
               .native_precision = rfdetr::ComputePrecision::Float32}};
    bool selection_current = true;
    std::size_t checks = 0;
    backend_options.selection.verify_sources = [&](std::stop_token) {
      ++checks;
      if (!selection_current)
        throw std::runtime_error("changed analysis selection");
    };
    auto provider = rfdetr::MakeRfdetrAnalysisProvider(backend_options);
    const auto installed_checks = checks;
    const runtime::AnalysisRegion region{.width = 32, .height = 32};
    const auto capacity = provider->capacity(region);
    REQUIRE(capacity.candidates > 0);
    REQUIRE(capacity.joints == 17);
    AnalysisTestFrame frame(stream.get());
    frame.Reserve(region, capacity);
    for (int pass = 0; pass < 2; ++pass) {
      auto result = frame.Submit(*provider);
      REQUIRE(result.terminal() == runtime::AnalysisTerminal::Completed);
      REQUIRE(provider->ReleaseAfterCompletion(std::move(result)));
      auto& output = frame.output;
      REQUIRE(output.keypoints_available);
      REQUIRE(output.class_catalog);
      CHECK(output.class_catalog->record() == reordered);
      CHECK(output.class_domain == class_data::ClassReferenceDomain::Foreground);
      REQUIRE(output.count.value() == capacity.candidates);
      const auto classes = frame.Read(output.class_references, at::kInt);
      const auto counts = frame.Read(output.keypoint_counts, at::kInt);
      const auto points = frame.Read(output.keypoints, at::kFloat);
      for (std::size_t row = 0; row < output.count.value(); ++row) {
        const auto reference = classes[row].item<int>();
        REQUIRE(reference >= 0);
        REQUIRE(static_cast<std::size_t>(reference) < reordered.names.size());
        const auto joints =
            static_cast<int>(output.class_catalog->keypoints(reference).names.size());
        CHECK(counts[row].item<int>() == joints);
        if (joints)
          CHECK(torch::isfinite(Product::select<^^runtime::AnalysisKeypoint::x>(points[row], -1)
                                    .narrow(0, 0, joints))
                    .all()
                    .item<bool>());
      }
      output.count.Reset();
    }
    CHECK(checks == installed_checks);
    selection_current = false;
    CHECK_THROWS_WITH(provider->VerifyAdmission({}), "changed analysis selection");
    selection_current = true;
    for (const auto& spelling : {descriptor_alias, primary_alias}) {
      std::filesystem::remove(spelling);
      std::filesystem::create_directory_symlink(other, spelling);
      proof->RequireUnchanged();
      CHECK_THROWS(provider->VerifyAdmission({}));
      std::filesystem::remove(spelling);
      std::filesystem::create_directory_symlink(path.parent_path(), spelling);
      provider->VerifyAdmission({});
    }
    CHECK(provider->Shutdown());
    for (const auto target : {std::optional<rfdetr::InferenceArtifactKind>{},
                              std::optional{kind == rfdetr::InferenceArtifactKind::TensorRt
                                                ? kind
                                                : rfdetr::InferenceArtifactKind::Onnx}}) {
      auto build = backend_options;
      build.backend = target;
      build.deployment = rfdetr::DeploymentBuild{.precision = rfdetr::DeploymentPrecision::Float32};
      if (kind == rfdetr::InferenceArtifactKind::TensorRt) {
        CHECK_THROWS_WITH(rfdetr::MakeRfdetrAnalysisProvider(build),
                          Catch::Matchers::ContainsSubstring("cannot be reconverted"));
        continue;
      }
      if (!target)
        build.lane.save_compiled_model_path = root / "provider.engine";
      auto converted = rfdetr::MakeRfdetrAnalysisProvider(build);
      const auto meaning = converted->catalog();
      REQUIRE(meaning.artifact);
      CHECK(meaning.artifact->path != proof->artifact_path());
      const rfdetr::ClassArtifactAdmission installed(meaning.artifact->path);
      CHECK(meaning.artifact->file->snapshot == installed.file()->snapshot);
      const auto fact = target ? rfdetr::load_onnx_model_info(meaning.artifact->path).deployment
                               : installed.deployment();
      REQUIRE(fact);
      CHECK(fact->precision == build.deployment->precision);
      if (!target)
        CHECK(meaning.artifact->path == build.lane.save_compiled_model_path);
      REQUIRE(meaning.catalog);
      CHECK(meaning.catalog->record() == reordered);
      CHECK(converted->Shutdown());
    }
    std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) - 1s);
    CHECK_THROWS(rfdetr::MakeRfdetrAnalysisProvider(backend_options));
  }
  const auto check_joint = [](const rfdetr::PredictedKeypoint& actual,
                              const rfdetr::PredictedKeypoint& reference) {
    CHECK(std::abs(actual.x - reference.x) < .03F);
    CHECK(std::abs(actual.y - reference.y) < .03F);
    CHECK(std::abs(actual.confidence - reference.confidence) < 1e-3F);
    for (std::size_t channel = 0; channel < reference.precision_cholesky.size(); ++channel)
      CHECK(std::abs(actual.precision_cholesky[channel] - reference.precision_cholesky[channel]) <
            1e-3F);
  };
  for (const bool tensorrt : {false, true}) {
    auto artifact = predict;
    artifact.weights_path.clear();
    artifact.onnx_path = tensorrt ? std::filesystem::path{} : exported.output_path;
    artifact.tensorrt_path = tensorrt ? engine.output_path : std::filesystem::path{};
    artifact.backend =
        tensorrt ? rfdetr::InferenceArtifactKind::TensorRt : rfdetr::InferenceArtifactKind::Onnx;
    artifact.lanes = 2;
    rfdetr::PredictionSession session;
    for (int pass = 0; pass < 2; ++pass) {
      std::size_t delivered = 0;
      const auto actual =
          session.Run(artifact, command, {.completed = [&](const auto& record, auto, const auto&) {
                        CHECK(record.dataset_index == static_cast<std::int64_t>(delivered++));
                        REQUIRE(record.detections.size() == 1);
                        const auto& reference = expected.at(record.dataset_index);
                        const auto& value = record.detections.front();
                        CHECK(value.class_reference == reference.class_reference);
                        CHECK(std::abs(value.score - reference.score) < 1e-3F);
                        REQUIRE(value.keypoints.size() == reference.keypoints.size());
                        for (std::size_t joint = 0; joint < value.keypoints.size(); ++joint)
                          check_joint(value.keypoints[joint], reference.keypoints[joint]);
                      }});
      CHECK(delivered == 2);
      CHECK(actual.processed_images == 2);
    }
  }
  // The native output becomes exact ground truth in the dataset's original
  // left/right order. Evaluation must reverse it back from model right/left.
  for (std::size_t image = 0; image < expected.size(); ++image) {
    const auto& joints = expected[image].keypoints;
    REQUIRE((joints[0].x != joints[1].x || joints[0].y != joints[1].y));
    nlohmann::json annotation{
      {"class", "marker"},
      {"bbox_xyxy", expected[image].bbox_xyxy},
      {"keypoints", {joints[1].x, joints[1].y, 2, joints[0].x, joints[0].y, 1}},
      {"image_size_wh", {config.resolution, config.resolution}}};
    std::ofstream output(std::filesystem::path(data_test::dataset_dir(fixture)) / fixture.split /
                         ("00000" + std::to_string(image + 1) + ".jsonl"));
    output << annotation.dump() << '\n';
  }
  data_test::compile_existing_fixture(fixture);
  rfdetr::ValidateRequest request;
  static_cast<rfdetr::ModelArtifactRequest&>(request) = predict;
  static_cast<rfdetr::InferenceExecutionConfig&>(request) = predict;
  request.compiled_path = predict.compiled_path;
  request.onnx_path = exported.output_path;
  request.tensorrt_path = engine.output_path;
  request.eval_order = "weights,onnx,tensorrt";
  request.candidate_count = request.eval_max_dets = 1;
  request.batch_size = 2;
  request.write_report_json = false;
  request.log_mode = rfdetr::ValidationLogMode::Quiet;
  std::size_t samples = 0;
  rfdetr::ValidationSession validator;
  const auto result = validator.Run(
      request, command, {.sample = [&](rfdetr::ValidationSampleView sample) {
        CHECK(sample.prediction.dataset_index ==
              static_cast<std::int64_t>(samples++ % expected.size()));
        REQUIRE(sample.prediction.detections.size() == 1);
        const auto& delivered = sample.prediction.detections.front();
        CHECK(delivered.class_reference == 0);
        REQUIRE(delivered.keypoints.size() == 2);
        REQUIRE(sample.ground_truth.size() == 1);
        const auto& truth = sample.ground_truth.front();
        const auto& prediction = expected.at(sample.prediction.dataset_index);
        CHECK(truth.class_reference == 0);
        REQUIRE(truth.keypoints.size() == 2);
        CHECK(std::ranges::equal(truth.keypoint_visibility,
                                 std::array{class_data::KeypointVisibility::Occluded,
                                            class_data::KeypointVisibility::Visible}));
        for (std::size_t joint = 0; joint < 2; ++joint) {
          check_joint(delivered.keypoints[joint], prediction.keypoints[joint]);
          CHECK(std::abs(truth.keypoints[joint].x - prediction.keypoints[joint].x) < .001F);
          CHECK(std::abs(truth.keypoints[joint].y - prediction.keypoints[joint].y) < .001F);
        }
      }});
  REQUIRE(result.eval_order == std::vector<std::string>{"weights", "onnx", "tensorrt"});
  CHECK(samples == expected.size() * result.eval_order.size());
  CHECK(result.processed_images == samples);
  const auto& baseline = result.backends.at("weights");
  const auto width = original.names.size() + 1U;
  for (const auto& backend : result.eval_order) {
    CAPTURE(backend);
    const auto& measured = result.backends.at(backend);
    CHECK(measured.timing.images == expected.size());
    REQUIRE(measured.class_catalog);
    CHECK(measured.class_catalog->record() == original);
    REQUIRE(measured.summary.keypoint);
    CHECK(measured.summary.keypoint->available);
    CHECK(std::abs(measured.summary.keypoint->ap - 1) < 1e-9);
    CHECK(std::abs(measured.summary.bbox.ap - 1) < 1e-9);
    REQUIRE(measured.details.size() == 2U * rfdetr::kEvaluationAreaCount * width);
    REQUIRE(measured.details.size() == baseline.details.size());
    for (std::size_t index = 0; index < measured.details.size(); ++index) {
      const auto& row = measured.details[index];
      const auto column = index % width;
      const auto keypoints = index >= rfdetr::kEvaluationAreaCount * width;
      const auto area =
          static_cast<rfdetr::EvaluationArea>((index / width) % rfdetr::kEvaluationAreaCount);
      CHECK(row.kind == (keypoints ? rfdetr::EvaluationMetricKind::Keypoint
                                   : rfdetr::EvaluationMetricKind::Box));
      CHECK(row.area == area);
      CHECK(row.category ==
            (column ? std::optional{static_cast<std::uint32_t>(column - 1)} : std::nullopt));
      const std::uint32_t cap = keypoints ? 20U : 1U;
      CHECK(row.detection_limits == std::array{cap, cap, cap});
      if (area == rfdetr::EvaluationArea::All) {
        const bool present = !row.category || original.names[*row.category].value == "marker";
        CHECK(row.ground_truth_count == (present ? expected.size() : 0U));
        CHECK(row.available == present);
        if (present) {
          const auto perfect = [](double value) {
            return std::abs(value - 1) < 1e-9;
          };
          CHECK(std::ranges::all_of(row.average_precision, perfect));
          for (const auto& recall : row.average_recall)
            CHECK(std::ranges::all_of(recall, perfect));
          for (const auto& curve : row.precision_curve)
            CHECK(std::ranges::all_of(curve, perfect));
        }
      }
      const auto& reference = baseline.details[index];
      mmltk::frameworks::reflection::visit_materialized_members<rfdetr::EvaluationMetricDetail>(
          [&]<class Declaration>(const auto& field) {
            CAPTURE(field.member_name);
            CHECK(row.*Declaration::pointer == reference.*Declaration::pointer);
          });
    }
  }
}

#undef CHECK_CUDA_FAILURE

TEST_CASE("Caller-owned selected planes preserve coordinates covariance query order and reuse",
          "[model][rfdetr][analysis][keypoints][gpu]") {
  REQUIRE(test::checked_cuda_device_count() > 0);
  const tensor_fixture::GuardedTestStream stream(0);
  const auto options = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kFloat);
  auto points = torch::zeros(
      {1, 2, 2, static_cast<int64_t>(rfdetr::KeypointPredictionPacket::size)}, options);
  rfdetr::KeypointPredictionPacket::select<^^rfdetr::KeypointPrediction::x>(points, -1).fill_(20);
  rfdetr::KeypointPredictionPacket::select<^^rfdetr::KeypointPrediction::y>(points, -1).fill_(30);
  rfdetr::PostprocessedSelection selected;
  selected.keypoints = points;
  selected.keypoint_counts = torch::tensor({{2, 0}}, options.dtype(torch::kInt));
  auto product =
      torch::empty({2, 2, static_cast<int64_t>(runtime::kAnalysisKeypointChannels)}, options);
  auto counts = torch::empty({2}, options.dtype(torch::kInt));
  runtime::AnalysisAnnotationStorage output;
  output.source_region = {5, 7, 100, 100};
  output.value_capacity = 2;
  output.keypoint_capacity = 2;
  output.keypoints = {reinterpret_cast<std::uintptr_t>(product.data_ptr()),
                      product.nbytes(),
                      {3U, {2U, 2U, static_cast<uint32_t>(runtime::kAnalysisKeypointChannels)}},
                      runtime::AnalysisElementType::Float32};
  output.keypoint_counts = {reinterpret_cast<std::uintptr_t>(counts.data_ptr()),
                            counts.nbytes(),
                            {1U, {2U}},
                            runtime::AnalysisElementType::Int32};
  auto boxes = torch::empty({2, 4}, options);
  auto scores = torch::empty({2}, options);
  auto labels = torch::empty({2}, options.dtype(torch::kInt));
  using Storage = runtime::AnalysisAnnotationStorage;
  const runtime::AnalysisOutputCapacity capacity{2, 2};
  output.boxes_xyxy = runtime::analysis_plane_rule<^^Storage::boxes_xyxy>.describe(
      capacity, reinterpret_cast<std::uintptr_t>(boxes.data_ptr()));
  output.confidences = runtime::analysis_plane_rule<^^Storage::confidences>.describe(
      capacity, reinterpret_cast<std::uintptr_t>(scores.data_ptr()));
  output.class_references = runtime::analysis_plane_rule<^^Storage::class_references>.describe(
      capacity, reinterpret_cast<std::uintptr_t>(labels.data_ptr()));
  selected.boxes = torch::ones({1, 2, 4}, options);
  selected.scores = torch::ones({1, 2}, options);
  selected.labels = torch::zeros({1, 2}, options.dtype(at::kLong));
  selected.counts = torch::full({1}, 2, options.dtype(at::kLong));
  const rfdetr::ResolvedClassLayout layout(rfdetr::unresolved_class_layout(1));
  auto pinned = std::make_shared<rfdetr::PredictionCountStorage>(0, 1);
  const auto deliver = [&] {
    rfdetr::prepare_analysis_output(output, layout, capacity.candidates);
    rfdetr::deliver_analysis_output(
        selected, layout, output,
        {reinterpret_cast<std::uintptr_t>(c10::cuda::getCurrentCUDAStream().stream()), true},
        *pinned, 0, false, 0.0F);
  };
  for (int pass = 0; pass < 2; ++pass) {
    output.keypoints.shape.extents[0] = output.keypoint_counts.shape.extents[0] = 2 + pass;
    deliver();
    REQUIRE(output.keypoints_available);
    const auto host = product.cpu();
    CHECK(Product::select<^^runtime::AnalysisKeypoint::x>(host, -1)[0][0].item<float>() == 25.F);
    CHECK(Product::select<^^runtime::AnalysisKeypoint::y>(host, -1)[0][0].item<float>() == 37.F);
    CHECK(Product::select<^^runtime::AnalysisKeypoint::confidence>(host, -1)[0][0].item<float>() ==
          .5F);
    CHECK(
        Product::select<^^runtime::AnalysisKeypoint::covariance_xx>(host, -1)[0][0].item<float>() ==
        1.F);
    CHECK(Product::select<^^runtime::AnalysisKeypoint::confidence>(host, -1)[1][0].item<float>() ==
          0.F);
    CHECK(std::isnan(
        Product::select<^^runtime::AnalysisKeypoint::covariance_yy>(host, -1)[1][0].item<float>()));
    CHECK(counts.cpu().equal(torch::tensor({2, 0}, torch::kInt)));
    output.count.SettleAfterCompletion(2);
    CHECK(output.count.value() == 2);
  }
  --output.keypoints.capacity_bytes;
  CHECK_THROWS(deliver());
  CHECK_FALSE(output.keypoints_available);
  output.keypoints.capacity_bytes = product.nbytes();
  output.keypoint_capacity = 1;
  CHECK_THROWS(deliver());
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(c10::cuda::getCurrentCUDAStream().stream()));
  output.count.Reset();
  AnalysisTestFrame frame(c10::cuda::getCurrentCUDAStream().stream());
  frame.Reserve({0, 0, 5, 7}, {3, 0, 3, 2, runtime::AnalysisElementType::Float16});
  rfdetr::PostprocessedSelection masks;
  masks.boxes = torch::zeros({1, 3, 4}, options);
  masks.proposals = masks.boxes;
  masks.scores = torch::ones({1, 3}, options);
  masks.labels = torch::zeros({1, 3}, options.dtype(at::kLong));
  masks.counts = torch::full({1}, 3, options.dtype(at::kLong));
  masks.query_indices = torch::tensor({{1, 0, 1}}, options.dtype(at::kLong));
  masks.mask_logits = torch::arange(12, options).reshape({1, 2, 2, 3});
  rfdetr::prepare_analysis_output(frame.output, layout, 3);
  rfdetr::deliver_analysis_output(masks, layout, frame.output,
                                  {reinterpret_cast<std::uintptr_t>(frame.stream), true}, *pinned,
                                  0, false, 0.0F);
  CHECK(frame.output.proposals_available);
  CHECK(
      torch::equal(frame.Read(frame.output.proposals_xyxy, at::kFloat), masks.proposals[0].cpu()));
  CHECK(frame.output.masks_available);
  const auto expected_masks =
      torch::tensor({{{6, 7, 8}, {9, 10, 11}}, {{0, 1, 2}, {3, 4, 5}}, {{6, 7, 8}, {9, 10, 11}}},
                    torch::kFloat16);
  CHECK(torch::equal(frame.Read(frame.output.masks, at::kHalf), expected_masks));
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(frame.stream));
  frame.output.count.SettleAfterCompletion(3);
  CHECK(frame.output.count.value() == 3);
  frame.output.count.Reset();
  CHECK(pinned->ReleaseSettled() == CUDA_SUCCESS);
}

TEST_CASE("scratch training products predict and validate without their encoder source",
          "[model][rfdetr][prediction][validation][encoder_pretraining][gpu]") {
  const auto evidence = rfdetr::testsupport::encoder_training_evidence();
  if (!evidence)
    SKIP("real scratch inference requires explicit MMLTK_RFDETR_ENCODER_PRETRAINING_DIR");
  REQUIRE(test::checked_cuda_device_count() > 0);
  const test::ScopedTempDir root("scratch-inference");
  const auto training = rfdetr::testsupport::encoder_training_request(root.path(), *evidence);
  const auto trained = rfdetr::run_training(training);
  REQUIRE(trained.selected);
  std::filesystem::remove(training.encoder_weights_path);
  REQUIRE_FALSE(std::filesystem::exists(training.encoder_weights_path));
  const test::ScopedTestStream stream;
  const runtime::BorrowedCommandStream command{reinterpret_cast<std::uintptr_t>(stream.get()),
                                               true};
  rfdetr::PredictRequest predict;
  predict.weights_path = trained.selected->artifact.path;
  predict.preset_name = training.preset_name;
  predict.resolution = trained.artifacts.config.resolution;
  predict.compiled_path = training.train_compiled_path;
  predict.source_kind = rfdetr::PredictSourceKind::CompiledDataset;
  predict.backend = rfdetr::InferenceArtifactKind::Weights;
  predict.precision = rfdetr::ComputePrecision::Float32;
  predict.compilation_mode = rfdetr::CompilationMode::kNone;
  predict.progress_bar = false;
  rfdetr::PredictionSession prediction;
  CHECK(prediction.Run(predict, command).processed_images == 4);
  rfdetr::ValidateRequest validate;
  validate.weights_path = predict.weights_path;
  validate.preset_name = predict.preset_name;
  validate.resolution = predict.resolution;
  validate.compiled_path = predict.compiled_path;
  validate.eval_order = "weights";
  validate.precision = rfdetr::ComputePrecision::Float32;
  validate.compilation_mode = rfdetr::CompilationMode::kNone;
  validate.write_report_json = false;
  validate.log_mode = rfdetr::ValidationLogMode::Quiet;
  rfdetr::ValidationSession validation;
  const auto result = validation.Run(validate, command);
  CHECK(result.processed_images == 4);
  CHECK(result.backends.at("weights").artifacts.encoder_pretraining ==
        trained.artifacts.encoder_pretraining);
  CHECK(result.backends.at("weights").artifacts.class_layout == trained.artifacts.class_layout);
}
