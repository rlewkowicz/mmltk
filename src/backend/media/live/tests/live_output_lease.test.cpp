#include "test_support/gpu/cuda_test_gate.h"
#include "test_support/link_wrap.h"
#include <cuda.h>
#include "backend/imaging/raster/class_palette.h"
#include "backend/imaging/raster/training_sample_image.h"
#include "backend/data/catalog/keypoint_schema.h"
#include "backend/data/mask_run.h"
#include "backend/data/sample_geometry.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include "test_support/process/environment_test_utils.hpp"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "backend/media/capture/usb/usb_pixel_upload.h"
#include "backend/media/capture/detail/usb_video.h"
#include <stb_image_write.h>
#include "backend/media/capture/usb/usb_frame_storage.h"
#include "backend/media/capture/session/capture_frame_pages.h"
#include <cmath>
#include "support/uvc_metadata.h"
#include <format>
#include "test_support/image_test_utils.hpp"
#include "backend/media/live/live_types.h"
#include "backend/media/live/gpu/live_device_types.h"
#include "backend/media/live/samples/live_sample_collector.h"
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/media/live/live_sample_settings.h"
#include "backend/imaging/raster/image_assist.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/media/live/decision/live_class_routing.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/media/live/samples/live_training_sample.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "common/system/capture_placement_protocol.h"
#include "common/system/cpu_affinity.h"
#include "common/system/capture_worker_placement.h"
#include "common/system/numa_topology.h"
#include "common/system/numa_memory.h"
#include <latch>
#include "common/system/execution_policy.h"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include "backend/media/live/analysis/live_analyzer_worker.h"
#include "backend/media/live/timing/live_frame_pacer.h"
#include "backend/media/live/gpu/live_gpu_pipeline.h"
#include "backend/media/live/gpu/live_gpu_publication.h"
#include "backend/media/live/timing/live_performance.h"
#include "backend/media/live/live_dispatch.h"
#include "backend/media/live/timing/live_display_timing.h"
#include "backend/media/live/live_analysis_measurement.h"
#include "backend/ml/runtime/analysis_ranking.h"
#include "backend/ml/runtime/detector_execution.h"
#include "backend/ml/runtime/analysis_activity.h"
#include "backend/ml/runtime/analysis_capture.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"
#include <cuda_runtime_api.h>
#include "backend/media/live/ingress/live_video_ingress.h"
#include "backend/media/live/drawing/detail/live_compositor_owner.h"
#include "backend/media/live/drawing/detail/live_instance_drawing.h"
#include "backend/media/live/ingress/live_raw_frame_cache.h"
#include "support/live_release_fault.h"
#include "support/live_measurement_fixture.h"
#include "support/live_usb_overlap.h"
#include "backend/media/capture/tests/support/observed_screen.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "common/types/exception_message.h"
#include "common/io/file_digest.h"
#include "frameworks/gpu/tests/fake_image_backend.h"
#include "backend/media/live/detail/live_region.h"
#include "support/live_capture_fixture.h"
#include "backend/media/capture/tests/support/screen_capture_fixture.h"
#include "backend/media/live/drawing/live_held_renderer.h"
#include "common/system/time_utils.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/gpu/cuda_test_utils.hpp"
#include <condition_variable>
#include <array>
#include <source_location>
#include <string>
#include <string_view>
#include <vector>
#include <mutex>
#include "support/live_analysis_fixture.h"
#include <cstring>
#include <cerrno>
#include <linux/videodev2.h>
#include <sched.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/file.h>
#include <fcntl.h>
#include "common/io/scoped_fd.h"
#include <cstdlib>
#include <new>
#include <limits>
#include <numeric>
#include "backend/media/live/live_session_controller.h"
#include "backend/media/capture/detail/usb_capture.h"
#include "backend/media/capture/usb/usb_rgb_writers.h"
#include "backend/media/capture/usb/usb_frame_progress.h"
#include "backend/media/capture/session/capture_session_impl.hpp"
#include <sys/mman.h>
#include <unistd.h>
#include <linux/usb/video.h>
#include <linux/usb/ch9.h>
#include <linux/usbdevice_fs.h>
#include <linux/uvcvideo.h>
#include "backend/media/capture/capture_session.h"
#include "backend/media/capture/capture_types.h"
#include "backend/media/capture/status.h"
#include <algorithm>
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <future>
#include <functional>
#include <set>
#include <memory>
#include <meta>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <thread>
#include <utility>
#include "test_support/async/async_test_utils.hpp"
#include "dom/webgpu/WorkspacePresentationFrames.h"
#include "gfx/layers/WorkspacePresentationTexture.h"
#include "widget/gtk/WorkspacePresentationClock.h"
#include "backend/media/live/detail/live_output_callback_lifetime.h"
#include "backend/media/live/gpu/live_physical_retirement.h"
#include "backend/media/live/gpu/live_slot_state.h"
#include "backend/media/live/analysis/analysis_copy_batch.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "frameworks/gpu/cuda/resource_owner_command_authority.h"
import mmltk.backend.imaging.raster;
MMLTK_DECLARE_TEST_WRAP(cudaStreamSynchronize, decltype(cudaStreamSynchronize));
MMLTK_DECLARE_TEST_WRAP(cudaLaunchHostFunc, decltype(cudaLaunchHostFunc));
MMLTK_DECLARE_TEST_WRAP(cudaEventDestroy, decltype(cudaEventDestroy));
MMLTK_DECLARE_TEST_WRAP(cudaStreamDestroy, decltype(cudaStreamDestroy));
MMLTK_DECLARE_TEST_WRAP(cudaFree, decltype(cudaFree));
using mmltk::backend::media::live::test_support::LiveReleaseFault;

extern "C" cudaError_t __wrap_cudaEventDestroy(cudaEvent_t event) {
  return LiveReleaseFault::refuse(LiveReleaseFault::Operation::Event, event)
             ? LiveReleaseFault::failure
             : __real_cudaEventDestroy(event);
}

extern "C" cudaError_t __wrap_cudaStreamDestroy(cudaStream_t stream) {
  return LiveReleaseFault::refuse(LiveReleaseFault::Operation::Stream, stream)
             ? LiveReleaseFault::failure
             : __real_cudaStreamDestroy(stream);
}

extern "C" cudaError_t __wrap_cudaFree(void* allocation) {
  return LiveReleaseFault::refuse(LiveReleaseFault::Operation::Allocation, allocation)
             ? LiveReleaseFault::failure
             : __real_cudaFree(allocation);
}

namespace {
namespace test = mmltk::testsupport;
namespace runtime = mmltk::backend::ml::runtime;
using std::chrono_literals::operator""s;
thread_local bool observe_ingress_cuda{};

cudaError_t observed_ingress_cuda(const char* operation, auto call) {
  if (!observe_ingress_cuda)
    return call();
  const auto begin = std::chrono::steady_clock::now();
  const auto status = call();
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin)
          .count();
  if (elapsed > 1000000)
    std::cout << nlohmann::json{{"event", "test.usb_vram.ingress_cuda"},
                                {"operation", operation},
                                {"host_ns", elapsed},
                                {"status", static_cast<int>(status)}}
                     .dump()
              << '\n';
  return status;
}

// Interpose the callback receipt only. CUDA performs the actual copies and
// kernels. An optional synchronization refusal exercises unproved custody.
std::atomic<cudaError_t> partial_compact_failure{cudaSuccess};
thread_local cudaStream_t partial_compact_stream{};

struct {
  const void* source{};
  void* destination{};
} partial_compact_copy;

struct CameraSubmission {
  struct Copy {
    void* destination;
    const void* source;
    std::size_t pitch, source_pitch, width, rows;
  };

  static inline thread_local CameraSubmission* active{};
  std::array<Copy, 2> copies{};
  std::array<cudaEvent_t, USB_WRITER_COUNT> waited_events{};
  unsigned count{}, waits{}, kernels{}, callbacks{}, fail_copy{}, fail_callback{};
  cudaStream_t upload{}, conversion{};
  bool refuse_settlement{};
  CUdeviceptr gate{}, copy_gate{};

  CameraSubmission() { active = this; }

  ~CameraSubmission() { active = nullptr; }

  void next() { count = waits = kernels = callbacks = 0; }
};

struct DelayedLiveCallback {
  static inline std::mutex mutex;
  static inline DelayedLiveCallback* active{};
  std::condition_variable captured;
  bool refuse;
  bool synchronized{};
  cudaStream_t stream{};
  cudaHostFn_t callback{};
  void* data{};

  explicit DelayedLiveCallback(bool deny) : refuse(deny) {
    std::lock_guard lock(mutex);
    active = this;
  }

  ~DelayedLiveCallback() {
    std::lock_guard lock(mutex);
    active = nullptr;
  }

  bool wait() {
    std::unique_lock lock(mutex);
    return captured.wait_for(lock, 10s, [this] { return callback != nullptr; });
  }

  void complete() {
    REQUIRE(wait());
    REQUIRE(__real_cudaStreamSynchronize(stream) == cudaSuccess);
    callback(data);
  }
};
}  // namespace

MMLTK_DECLARE_TEST_WRAP(cudaMemcpy2DAsync, decltype(cudaMemcpy2DAsync));

extern "C" cudaError_t __wrap_cudaMemcpy2DAsync(void* dst, std::size_t pitch, const void* src,
                                                std::size_t source_pitch, std::size_t width,
                                                std::size_t rows, cudaMemcpyKind kind,
                                                cudaStream_t stream) {
  if (auto* trace = CameraSubmission::active; trace && kind == cudaMemcpyHostToDevice) {
    trace->upload = stream;
    if (trace->count < trace->copies.size())
      trace->copies[trace->count] = {dst, src, pitch, source_pitch, width, rows};
    if (++trace->count == trace->fail_copy)
      return cudaErrorInvalidValue;
    if (trace->copy_gate &&
        cuStreamWaitValue32(stream, trace->copy_gate, 1, CU_STREAM_WAIT_VALUE_EQ) != CUDA_SUCCESS)
      return cudaErrorUnknown;
  }
  return __real_cudaMemcpy2DAsync(dst, pitch, src, source_pitch, width, rows, kind, stream);
}

MMLTK_DECLARE_TEST_WRAP(cudaLaunchKernel,
                        cudaError_t(const void*, dim3, dim3, void**, std::size_t, cudaStream_t));

extern "C" cudaError_t __wrap_cudaLaunchKernel(const void* kernel, dim3 grid, dim3 block,
                                               void** args, std::size_t shared,
                                               cudaStream_t stream) {
  if (auto* trace = CameraSubmission::active) {
    ++trace->kernels;
    if (trace->gate && trace->conversion == stream) {
      // Lazy kernel loading may synchronize the context. Load before the test's
      // artificial conversion gate, which only the caller can release.
      cudaFuncAttributes attributes{};
      const auto loaded = cudaFuncGetAttributes(&attributes, kernel);
      if (loaded != cudaSuccess)
        return loaded;
      if (cuStreamWaitValue32(stream, trace->gate, 1, CU_STREAM_WAIT_VALUE_EQ) != CUDA_SUCCESS)
        return cudaErrorUnknown;
    }
  }
  return observed_ingress_cuda("launch_kernel", [&] {
    return __real_cudaLaunchKernel(kernel, grid, block, args, shared, stream);
  });
}

MMLTK_DECLARE_TEST_WRAP(cudaStreamWaitEvent, decltype(cudaStreamWaitEvent));

extern "C" cudaError_t __wrap_cudaStreamWaitEvent(cudaStream_t stream, cudaEvent_t event,
                                                  unsigned flags) {
  const auto waited = __real_cudaStreamWaitEvent(stream, event, flags);
  if (auto* trace = CameraSubmission::active; trace && waited == cudaSuccess) {
    if (trace->waits < trace->waited_events.size())
      trace->waited_events[trace->waits] = event;
    ++trace->waits;
    trace->conversion = stream;
  }
  return waited;
}

extern "C" cudaError_t __wrap_cudaLaunchHostFunc(cudaStream_t stream, cudaHostFn_t callback,
                                                 void* data) {
  if (auto* trace = CameraSubmission::active; trace && ++trace->callbacks == trace->fail_callback)
    return cudaErrorInvalidValue;
  {
    std::lock_guard lock(DelayedLiveCallback::mutex);
    auto* delay = DelayedLiveCallback::active;
    if (delay && !delay->callback) {
      delay->stream = stream;
      delay->callback = callback;
      delay->data = data;
      delay->captured.notify_all();
      return cudaSuccess;
    }
  }
  return observed_ingress_cuda("launch_host",
                               [&] { return __real_cudaLaunchHostFunc(stream, callback, data); });
}

extern "C" cudaError_t __wrap_cudaStreamSynchronize(cudaStream_t stream) {
  if (stream && stream == partial_compact_stream &&
      partial_compact_failure.exchange(cudaSuccess) != cudaSuccess)
    return cudaErrorInvalidResourceHandle;
  if (auto* trace = CameraSubmission::active;
      trace && trace->refuse_settlement && trace->upload == stream)
    return cudaErrorLaunchFailure;
  {
    std::lock_guard lock(DelayedLiveCallback::mutex);
    auto* delay = DelayedLiveCallback::active;
    if (delay && delay->refuse && stream && delay->stream == stream)
      return cudaErrorLaunchFailure;
  }
  const auto status = __real_cudaStreamSynchronize(stream);
  if (status == cudaSuccess) {
    std::lock_guard lock(DelayedLiveCallback::mutex);
    auto* delay = DelayedLiveCallback::active;
    if (delay && delay->stream == stream)
      delay->synchronized = true;
  }
  return status;
}

namespace {
enum class RefuseAllocation {
  None,
  Graph,
  Transfer,
  PortableHost,
  CompactCopy
};
std::atomic<RefuseAllocation> refuse_allocation{};
std::atomic<test::TestGate*> registering_transfer{}, preparing_camera_crop{}, sample_copy_gate{},
    decision_copy_gate{};
thread_local std::function<void(std::size_t)> refuse_publication;
thread_local const void* refuse_count_readback{};
}  // namespace

namespace {
struct HeldDrawingCounts final {
  static inline thread_local HeldDrawingCounts* active{};
  static inline thread_local CUcontext refused_restore_target{};
  std::size_t planes{}, direct_copies{}, downloads{}, uploads{}, geometry_uploads{};
  bool fail_second_copy{};
  CUstream receiver_stream{};
  CUDA_MEMCPY3D_PEER submitted_copy{};
  CUcontext restore_target{};
  unsigned refused_settlements{}, refused_restores{};

  HeldDrawingCounts() { active = this; }

  ~HeldDrawingCounts() { active = nullptr; }

  void CheckImageCopies(int destination) const {
    CHECK(direct_copies + downloads == (destination == 0 ? 0 : 2));
    CHECK(uploads == downloads);
  }
};
}  // namespace

MMLTK_DECLARE_TEST_WRAP(cuMemAllocPitch_v2, decltype(cuMemAllocPitch));

extern "C" CUresult __wrap_cuMemAllocPitch_v2(CUdeviceptr* ptr, std::size_t* pitch,
                                              std::size_t width, std::size_t height,
                                              unsigned element) {
  if (HeldDrawingCounts::active)
    ++HeldDrawingCounts::active->planes;
  return __real_cuMemAllocPitch_v2(ptr, pitch, width, height, element);
}

MMLTK_DECLARE_TEST_WRAP(cuMemcpy3DPeerAsync, decltype(cuMemcpy3DPeerAsync));
MMLTK_DECLARE_TEST_WRAP(cuMemcpy3DPeerAsync_ptsz, decltype(cuMemcpy3DPeerAsync));

namespace {
CUresult observe_peer_copy(const CUDA_MEMCPY3D_PEER* copy, CUstream stream, auto&& submit) {
  if (auto* trace = HeldDrawingCounts::active) {
    ++trace->direct_copies;
    if (trace->fail_second_copy && trace->direct_copies == 2)
      return CUDA_ERROR_OUT_OF_MEMORY;
    const auto status = submit(copy, stream);
    if (status == CUDA_SUCCESS && trace->fail_second_copy) {
      trace->receiver_stream = stream;
      trace->submitted_copy = *copy;
    }
    return status;
  }
  return submit(copy, stream);
}
}  // namespace

extern "C" CUresult __wrap_cuMemcpy3DPeerAsync(const CUDA_MEMCPY3D_PEER* copy, CUstream stream) {
  return observe_peer_copy(copy, stream, __real_cuMemcpy3DPeerAsync);
}

extern "C" CUresult __wrap_cuMemcpy3DPeerAsync_ptsz(const CUDA_MEMCPY3D_PEER* copy,
                                                    CUstream stream) {
  return observe_peer_copy(copy, stream, __real_cuMemcpy3DPeerAsync_ptsz);
}

MMLTK_DECLARE_TEST_WRAP(cuStreamSynchronize, decltype(cuStreamSynchronize));
MMLTK_DECLARE_TEST_WRAP(cuStreamSynchronize_ptsz, decltype(cuStreamSynchronize));

namespace {
CUresult observe_held_settlement(CUstream stream, auto&& settle) {
  if (auto* trace = HeldDrawingCounts::active;
      trace && stream && trace->receiver_stream == stream) {
    ++trace->refused_settlements;
    HeldDrawingCounts::refused_restore_target = trace->restore_target;
    return CUDA_ERROR_INVALID_HANDLE;
  }
  return settle(stream);
}
}  // namespace

extern "C" CUresult __wrap_cuStreamSynchronize(CUstream stream) {
  return observe_held_settlement(stream, __real_cuStreamSynchronize);
}

extern "C" CUresult __wrap_cuStreamSynchronize_ptsz(CUstream stream) {
  return observe_held_settlement(stream, __real_cuStreamSynchronize_ptsz);
}

MMLTK_DECLARE_TEST_WRAP(cuCtxSetCurrent, decltype(cuCtxSetCurrent));

extern "C" CUresult __wrap_cuCtxSetCurrent(CUcontext context) {
  if (auto* trace = HeldDrawingCounts::active;
      trace && context && context == HeldDrawingCounts::refused_restore_target) {
    HeldDrawingCounts::refused_restore_target = nullptr;
    ++trace->refused_restores;
    return CUDA_ERROR_CONTEXT_IS_DESTROYED;
  }
  return __real_cuCtxSetCurrent(context);
}

MMLTK_DECLARE_TEST_WRAP(cuMemcpy2D_v2, decltype(cuMemcpy2D));
MMLTK_DECLARE_TEST_WRAP(cuMemcpy2D_v2_ptds, decltype(cuMemcpy2D));

namespace {
CUresult observe_download(const CUDA_MEMCPY2D* copy, auto&& submit) {
  if (HeldDrawingCounts::active && copy->dstMemoryType == CU_MEMORYTYPE_HOST)
    ++HeldDrawingCounts::active->downloads;
  return submit(copy);
}
}  // namespace

extern "C" CUresult __wrap_cuMemcpy2D_v2(const CUDA_MEMCPY2D* copy) {
  return observe_download(copy, __real_cuMemcpy2D_v2);
}

extern "C" CUresult __wrap_cuMemcpy2D_v2_ptds(const CUDA_MEMCPY2D* copy) {
  return observe_download(copy, __real_cuMemcpy2D_v2_ptds);
}

MMLTK_DECLARE_TEST_WRAP(cuMemcpy2DAsync_v2, decltype(cuMemcpy2DAsync));
MMLTK_DECLARE_TEST_WRAP(cuMemcpy2DAsync_v2_ptsz, decltype(cuMemcpy2DAsync));

namespace {
CUresult observe_upload(const CUDA_MEMCPY2D* copy, CUstream stream, auto&& submit) {
  if (HeldDrawingCounts::active && copy->srcMemoryType == CU_MEMORYTYPE_HOST)
    ++HeldDrawingCounts::active->uploads;
  return submit(copy, stream);
}
}  // namespace

extern "C" CUresult __wrap_cuMemcpy2DAsync_v2(const CUDA_MEMCPY2D* copy, CUstream stream) {
  return observe_upload(copy, stream, __real_cuMemcpy2DAsync_v2);
}

extern "C" CUresult __wrap_cuMemcpy2DAsync_v2_ptsz(const CUDA_MEMCPY2D* copy, CUstream stream) {
  return observe_upload(copy, stream, __real_cuMemcpy2DAsync_v2_ptsz);
}

MMLTK_DECLARE_TEST_WRAP(cudaMemcpyAsync, ::mmltk::testsupport::AsyncCopy);

extern "C" cudaError_t __wrap_cudaMemcpyAsync(void* destination, const void* source,
                                              std::size_t bytes, cudaMemcpyKind kind,
                                              cudaStream_t stream) {
  if (kind == cudaMemcpyDeviceToHost && refuse_count_readback && source == refuse_count_readback)
    return cudaErrorInvalidResourceHandle;
  if (kind == cudaMemcpyHostToDevice && refuse_publication) {
    std::exchange(refuse_publication, {})(bytes);
    return cudaErrorInvalidValue;
  }
  if (kind == cudaMemcpyHostToDevice && HeldDrawingCounts::active)
    ++HeldDrawingCounts::active->geometry_uploads;
  if (kind == cudaMemcpyDeviceToHost &&
      (decision_copy_gate.load() || refuse_allocation.load() == RefuseAllocation::CompactCopy ||
       partial_compact_failure.load() != cudaSuccess)) {
    char name[16]{};
    if (pthread_getname_np(pthread_self(), name, sizeof(name)) == 0 &&
        std::string_view(name) == "live-decision") {
      if (auto* gate = decision_copy_gate.exchange(nullptr))
        gate->ArriveAndWait();
      auto expected = RefuseAllocation::CompactCopy;
      if (refuse_allocation.compare_exchange_strong(expected, RefuseAllocation::None))
        return cudaErrorMemoryAllocation;
      if (const auto failure = partial_compact_failure.load(); failure != cudaSuccess) {
        if (stream == partial_compact_stream)
          return failure;
        partial_compact_stream = stream;
        partial_compact_copy = {source, destination};
      }
    }
  }
  if (kind == cudaMemcpyDeviceToHost && sample_copy_gate.load()) {
    char thread_name[16]{};
    if (pthread_getname_np(pthread_self(), thread_name, sizeof(thread_name)) == 0 &&
        std::string_view(thread_name).starts_with("live-sample")) {
      if (auto* gate = sample_copy_gate.exchange(nullptr)) {
        const auto status = __real_cudaLaunchHostFunc(stream, test::TestGate::WaitCallback<>, gate);
        if (status != cudaSuccess)
          return status;
      }
    }
  }
  return __real_cudaMemcpyAsync(destination, source, bytes, kind, stream);
}

MMLTK_DECLARE_TEST_WRAP(cudaMemcpyBatchAsync,
                        cudaError_t(void* const*, const void* const*, const std::size_t*,
                                    std::size_t, cudaMemcpyAttributes*, std::size_t*, std::size_t,
                                    cudaStream_t));

extern "C" cudaError_t __wrap_cudaMemcpyBatchAsync(
    void* const* destinations, const void* const* sources, const std::size_t* sizes,
    std::size_t count, cudaMemcpyAttributes* attributes, std::size_t* attribute_indices,
    std::size_t attribute_count, cudaStream_t stream) {
  // Keep the same physical fault-injection boundary after consolidating the
  // production submission. A partial batch failure may have queued work.
  if (decision_copy_gate.load() || refuse_allocation.load() == RefuseAllocation::CompactCopy ||
      partial_compact_failure.load() != cudaSuccess || refuse_count_readback) {
    for (std::size_t i = 0; i < count; ++i) {
      const auto status = __wrap_cudaMemcpyAsync(destinations[i], sources[i], sizes[i],
                                                 cudaMemcpyDeviceToHost, stream);
      if (status != cudaSuccess)
        return status;
    }
    return cudaSuccess;
  }
  return __real_cudaMemcpyBatchAsync(destinations, sources, sizes, count, attributes,
                                     attribute_indices, attribute_count, stream);
}

MMLTK_DECLARE_TEST_WRAP(cudaMallocPitch,
                        cudaError_t(void**, std::size_t*, std::size_t, std::size_t));

extern "C" cudaError_t __wrap_cudaMallocPitch(void** address, std::size_t* pitch, std::size_t width,
                                              std::size_t height) {
  if (auto* gate = preparing_camera_crop.exchange(nullptr))
    gate->ArriveAndWait();
  auto expected = RefuseAllocation::Graph;
  if (refuse_allocation.compare_exchange_strong(expected, RefuseAllocation::None))
    return cudaErrorMemoryAllocation;
  return __real_cudaMallocPitch(address, pitch, width, height);
}

MMLTK_DECLARE_TEST_WRAP(cuMemSetAccess, decltype(cuMemSetAccess));

extern "C" CUresult __wrap_cuMemSetAccess(CUdeviceptr address, std::size_t bytes,
                                          const CUmemAccessDesc* access, std::size_t count) {
  auto expected = RefuseAllocation::Graph;
  if (refuse_allocation.compare_exchange_strong(expected, RefuseAllocation::None))
    return CUDA_ERROR_OUT_OF_MEMORY;
  return __real_cuMemSetAccess(address, bytes, access, count);
}

MMLTK_DECLARE_TEST_WRAP(cuMemHostRegister_v2, decltype(cuMemHostRegister));

extern "C" CUresult __wrap_cuMemHostRegister_v2(void* address, std::size_t bytes, unsigned flags) {
  if (!(flags & CU_MEMHOSTREGISTER_PORTABLE)) {
    if (auto* gate = registering_transfer.exchange(nullptr))
      gate->ArriveAndWait();
  }
  auto expected = flags & CU_MEMHOSTREGISTER_PORTABLE ? RefuseAllocation::PortableHost
                                                      : RefuseAllocation::Transfer;
  if (refuse_allocation.compare_exchange_strong(expected, RefuseAllocation::None))
    return CUDA_ERROR_OUT_OF_MEMORY;
  return __real_cuMemHostRegister_v2(address, bytes, flags);
}

namespace mmltk::backend::media::live {
namespace {
using test_support::LiveAnalysisFixture;
using Fixture = test_support::LiveAnalysisFixture;
using Operation = LiveReleaseFault::Operation;
using data::catalog::ClassReferenceDomain;

TEST_CASE("Desktop DMA eligibility follows the actual transferred source through replacement",
          "[live][dma_capture]") {
  DeviceFrameMetadata selected{};
  selected.capture.identity = {2, 1};
  selected.arrival = {2, 1};
  selected.desktop_transfer(true, true);
  CHECK_FALSE(selected.physical_capture);
  selected.arrival.ordinal = 2;
  selected.desktop_transfer(true, false);
  REQUIRE(selected.physical_capture);
  selected.arrival.ordinal = 3;
  selected.desktop_transfer(true, true);
  CHECK_FALSE(selected.physical_capture);
  selected.arrival.ordinal = 4;
  selected.desktop_transfer(true, false);
  DeviceFrameView view{};
  static_cast<DeviceFrameMetadata&>(view) = selected;
  CHECK(DeviceFrameMetadata::From(view).physical_capture);
  selected.capture.preview = true;
  selected.desktop_transfer(true, false);
  CHECK_FALSE(selected.physical_capture);
  selected = {};
  CHECK_FALSE(selected.physical_capture);
  selected.desktop_transfer(false, false);
  CHECK_FALSE(selected.physical_capture);
}

std::vector<LiveAssistLayer> ordered_layers() {
  std::vector<LiveAssistLayer> layers(kLiveLayerCapacity);
  for (std::uint32_t i = 0; i < layers.size(); ++i)
    layers[i].id = {100 + i};
  return layers;
}

LiveAssistLayer additive_color_layer(LiveAssistLayer layer) {
  layer.mask_operation = imaging::AssistMaskOperation::Add;
  auto& color = layer.recipe.color;
  color.enabled = true;
  color.core_minus = color.outer_minus = {360, 1, 1};
  color.core_plus = color.outer_plus = {360, 1, 1};
  return layer;
}

std::vector<std::uint8_t> read_mask(const imaging::raster::AssistRefinement& mask) {
  std::vector<std::uint8_t> pixels(mask.mask_bytes);
  MMLTK_REQUIRE_CUDA(cudaMemcpy(pixels.data(), mask.mask, pixels.size(), cudaMemcpyDeviceToHost));
  return pixels;
}

struct AnalysisAllocationProbe final {
  static inline std::size_t allocations = 0;
  static inline bool fail = false;
  static inline std::size_t copied_bytes = 0;

  static cudaError_t Copy(void* target, const void* source, std::size_t bytes,
                          std::uintptr_t stream) noexcept {
    copied_bytes += bytes;
    return LiveAnalysisFixture::Copy(target, source, bytes, stream);
  }

  static std::shared_ptr<void> Allocate(std::size_t bytes, LiveAnalysisProduct::Storage) {
    ++allocations;
    if (fail)
      throw std::bad_alloc{};
    return {::operator new(bytes), [](void* address) { ::operator delete(address); }};
  }
};

// Use a fresh thread for a known empty driver stack. Inspect every entry before
// propagating a render failure back to the test thread.
void on_held_caller_stack(CUcontext lower, CUcontext upper, auto&& work) {
  std::exception_ptr failure;
  auto* counts = HeldDrawingCounts::active;
  const auto prior_refusals = counts ? counts->refused_restores : 0U;
  const auto observed =
      test::launch_async([&] {
        for (const auto entry : {lower, upper})
          if (entry)
            gpu::ensure_cuda_driver_ok(cuCtxPushCurrent(entry), "push test caller context");
        HeldDrawingCounts::active = counts;
        try {
          work();
        } catch (...) {
          failure = std::current_exception();
        }
        HeldDrawingCounts::active = nullptr;
        HeldDrawingCounts::refused_restore_target = nullptr;
        std::array<CUcontext, 3> stack{};
        for (auto& entry : stack) {
          gpu::ensure_cuda_driver_ok(cuCtxGetCurrent(&entry), "inspect held caller stack");
          if (!entry)
            break;
          gpu::ensure_cuda_driver_ok(cuCtxPopCurrent(&entry), "pop held caller stack");
        }
        return stack;
      }).get();
  // The injected restore refusal leaves the receiver current on the worker.
  const auto expected_top = counts && counts->refused_restores != prior_refusals
                                ? counts->submitted_copy.dstContext
                                : upper;
  CHECK(observed == std::array<CUcontext, 3>{expected_top, lower, nullptr});
  if (failure)
    std::rethrow_exception(failure);
}

class HeldReceiverFixture final {
public:
  explicit HeldReceiverFixture(gpu::DeviceContextMode mode = gpu::DeviceContextMode::PrimaryInterop,
                               int device = 0, std::shared_ptr<gpu::ImageCopyBackend> backend = {})
      : receiver({.device = device,
                  .backend = std::move(backend),
                  .context_mode = mode,
                  .output_layout = gpu::ImageProductLayout::CleanAndSemantic,
                  .output_buffer_count = 3}) {}

  auto Render(const LiveAnalysisProduct& selected, LiveAnalysisProduct& result,
              std::shared_ptr<const LivePolicyRead> policy, LiveViewRequest request,
              LiveDisplaySettings display, std::stop_token stop,
              std::optional<std::array<CUcontext, 2>> caller_stack = {}) {
    auto candidate = receiver.AcquireOutput();
    const auto draw = [&] {
      renderer.Render(receiver, candidate, selected, result, std::move(policy), request, display,
                      stop);
    };
    if (caller_stack)
      on_held_caller_stack((*caller_stack)[0], (*caller_stack)[1], draw);
    else
      draw();
    return receiver.CommitFinalizedOutput(std::move(candidate)).Borrow();
  }

  std::vector<std::uint8_t> Pixels(gpu::ImagePlaneView plane) {
    receiver.BindContext();
    const auto row = plane.descriptor.row_bytes();
    std::vector<std::uint8_t> bytes(row * plane.descriptor.height);
    gpu::test_support::read_plane(plane, std::as_writable_bytes(std::span{bytes}));
    return bytes;
  }

  gpu::SystemImageRuntime receiver;
  LiveHeldRenderer renderer;
};

TEST_CASE(
    "Video discovery reads capture capabilities and formats without starting or configuring the "
    "camera") {
  using capture::VideoDeviceAvailability;

  struct Driver {
    std::uint32_t capabilities = V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
    std::uint32_t format = V4L2_PIX_FMT_BGR24;
    int denied{};
    unsigned queries{}, formats{}, unexpected{};

    static int Query(void* context, int, unsigned long op, void* data) noexcept {
      auto& driver = *static_cast<Driver*>(context);
      if (op == VIDIOC_QUERYCAP) {
        ++driver.queries;
        if (driver.denied) {
          errno = driver.denied;
          return -1;
        }
        auto& cap = *static_cast<v4l2_capability*>(data);
        cap.capabilities = V4L2_CAP_DEVICE_CAPS | V4L2_CAP_VIDEO_CAPTURE | V4L2_CAP_STREAMING;
        cap.device_caps = driver.capabilities;
        std::memcpy(cap.card, "Studio", 7);
        return 0;
      }
      if (op == VIDIOC_ENUM_FMT) {
        ++driver.formats;
        auto& fmt = *static_cast<v4l2_fmtdesc*>(data);
        if (fmt.type == V4L2_BUF_TYPE_VIDEO_CAPTURE && fmt.index == 0) {
          fmt.pixelformat = driver.format;
          return 0;
        }
        errno = EINVAL;
        return -1;
      }
      ++driver.unexpected;
      errno = EINVAL;
      return -1;
    }
  } driver;

  test::ScopedTempDir root{"capture-inventory"};
  test::write_text_file(root / "video7", "");
  test::write_text_file(root / "video7-meta", "");
  const auto scan = [&] {
    auto result =
        capture::discover_video_devices(root.path(), {&driver, Driver::Query, nullptr}, {});
    CHECK(driver.unexpected == 0);
    CHECK(result.error.empty());
    CHECK_FALSE(result.truncated);
    return result.devices;
  };
  const auto check = [&](VideoDeviceAvailability availability) {
    const auto devices = scan();
    REQUIRE(devices.size() == 1);
    CHECK(devices.front().path == (root / "video7").string());
    CHECK(devices.front().availability == availability);
  };
  const auto entries = scan();
  REQUIRE(entries.size() == 1);
  CHECK(entries.front().name == "Studio");
  CHECK(entries.front().link.usb_path.empty());
  CHECK_FALSE(entries.front().link.speed_mbps.has_value());
  CHECK(entries.front().availability == VideoDeviceAvailability::Available);
  CHECK(driver.queries == 1);
  CHECK(driver.formats == 1);
  driver.format = V4L2_PIX_FMT_NV12;
  check(VideoDeviceAvailability::Available);
  driver.format = V4L2_PIX_FMT_MJPEG;
  check(VideoDeviceAvailability::Available);
  driver.format = V4L2_PIX_FMT_YUYV;
  check(VideoDeviceAvailability::NoSupportedFormat);
  driver.capabilities = V4L2_CAP_VIDEO_CAPTURE;
  check(VideoDeviceAvailability::NoStreaming);
  driver.capabilities = V4L2_CAP_VIDEO_CAPTURE_MPLANE | V4L2_CAP_STREAMING;
  check(VideoDeviceAvailability::MultiplanarOnly);
  driver.capabilities = V4L2_CAP_META_CAPTURE;
  CHECK(scan().empty());
  driver.denied = EACCES;
  check(VideoDeviceAvailability::PermissionDenied);
  driver.denied = ENODEV;
  check(VideoDeviceAvailability::Unavailable);
}

TEST_CASE(
    "Live completed semantic copies retain named mixed joints independently of provider storage") {
  LiveAnalysisFixture source;
  auto catalog = source.catalog;
  const std::weak_ptr<const data::catalog::ClassCatalog> catalog_custody = catalog;
  const std::weak_ptr<std::int64_t> count_custody = source.count;
  LiveAnalysisProduct compositor{LiveAnalysisProduct::Storage::Pinned,
                                 &AnalysisAllocationProbe::Allocate};
  source.Deliver(compositor, {4, 5});
  REQUIRE(compositor.ready());
  REQUIRE(compositor.analyzed());
  REQUIRE(compositor.regions().size() == 1);
  const auto& region = compositor.regions()[0];
  CHECK(region.source_region == runtime::AnalysisRegion{1, 1, 2, 2});
  CHECK(region.class_domain == data::catalog::ClassReferenceDomain::Foreground);
  CHECK(region.class_catalog == catalog);
  CHECK(region.count == 2);
  REQUIRE(region.keypoint_counts.size() == 2);
  CHECK(region.keypoint_counts[0] == 2);
  CHECK(region.keypoint_counts[1] == 0);
  REQUIRE(region.keypoints.size() == 4);
  CHECK(region.keypoints[0].x == 1.25F);
  CHECK(region.keypoints[0].covariance_xy == -.5F);
  CHECK(region.class_catalog->keypoints(0).names[1] == "right");
  std::unique_ptr<gpu::PinnedHostBuffer> scratch;
  CHECK(region.masks.Read(0, scratch).contains(1, 1, 2, 2));
  CHECK_FALSE(region.masks.Read(0, scratch).contains(1, 0, 2, 2));
  source.joints[0] = {};
  source.count.reset();
  CHECK(count_custody.expired());
  LiveAnalysisProduct receiver;
  receiver.CopyFrom(compositor);
  compositor.Reset();
  source.catalog.reset();
  CHECK(receiver.frame() == LiveFrameId{4, 5});
  CHECK(receiver.regions()[0].keypoints[0].covariance_xy == -.5F);
  CHECK(receiver.regions()[0].class_catalog == catalog);
  CHECK_FALSE(compositor.ready());
  catalog.reset();
  CHECK_FALSE(catalog_custody.expired());
  receiver.Reset();
  CHECK(catalog_custody.expired());
}

TEST_CASE("Retained model-resolution masks materialize by object after frame replacement") {
  LiveAnalysisFixture source;
  auto annotation = source.Annotation(false);
  annotation.source_region = {0, 0, 4, 4};
  auto logits = std::make_shared<std::array<float, 4>>(std::array{-1.F, 1.F, 1.F, -1.F});
  annotation.masks =
      LiveAnalysisFixture::Buffer(*logits, {2, 1, 2}, LiveAnalysisFixture::Element::Float32);
  LiveAnalysisProduct compositor, receiver;
  LiveAnalysisFixture::DeliverAnnotations(compositor, {3, 8}, std::span{&annotation, 1}, logits);
  receiver.CopyFrom(compositor);
  const auto compact_bytes = compositor.capacity_bytes();
  annotation.masks_available = false;
  LiveAnalysisProduct without_masks;
  LiveAnalysisFixture::DeliverAnnotations(without_masks, {3, 9}, std::span{&annotation, 1});
  CHECK(without_masks.capacity_bytes() == compact_bytes);
  compositor.Reset();
  logits.reset();
  const auto& region = receiver.regions()[0];
  REQUIRE(receiver.frame() == LiveFrameId{3, 8});
  REQUIRE(region.class_catalog == source.catalog);
  std::unique_ptr<gpu::PinnedHostBuffer> scratch;
  auto first = region.masks.Read(0, scratch);
  REQUIRE(first.data);
  CHECK_FALSE(first.contains(1, 2, 4, 4));
  CHECK(first.contains(2, 2, 4, 4));
  auto second = region.masks.Read(1, scratch);
  CHECK(second.contains(1, 2, 4, 4));
  CHECK_FALSE(second.contains(2, 2, 4, 4));
  CHECK_FALSE(region.masks.Read(2, scratch).data);
}

TEST_CASE(
    "Live distinguishes no analysis from successful zero detections and clears stale values") {
  const bool pending = GENERATE(false, true);
  LiveAnalysisFixture source;
  LiveAnalysisProduct product;
  source.Deliver(product, {2, 1}, pending);
  const auto capacity = product.capacity_bytes();
  *source.count = 0;
  source.Deliver(product, {2, 2}, pending);
  REQUIRE(product.ready());
  REQUIRE(product.analyzed());
  REQUIRE(product.regions().size() == 1);
  CHECK(product.regions()[0].count == 0);
  CHECK(product.regions()[0].keypoints.empty());
  CHECK(product.regions()[0].boxes_xyxy.empty());
  CHECK(product.regions()[0].class_catalog == source.catalog);
  CHECK(product.capacity_bytes() == capacity);
  product.Reset({2, 3});
  CHECK(product.ready());
  CHECK_FALSE(product.analyzed());
  CHECK(product.regions().empty());
  CHECK(product.capacity_bytes() == capacity);
  product.Reset();
  CHECK_FALSE(product.ready());
}

TEST_CASE("Live joins model catalogs and admits crop classes without moving mask rows",
          "[live][multicrop][models]") {
  LiveAnalysisFixture first, second;
  second.catalog =
      std::make_shared<data::catalog::ClassCatalog>(std::vector<std::string>{"box", "car"});
  std::array<LiveModelSlotState, kLiveModelSlots> models{};
  const auto add = [&](std::size_t slot, const LiveAnalysisFixture& source) {
    models[slot].phase = LiveModelPhase::Ready;
    models[slot].catalog = {source.catalog, data::catalog::ClassReferenceDomain::Foreground, 2};
  };
  add(0, first);
  add(2, second);
  const std::array routes{LiveCropRoute{0, {"person"}}, LiveCropRoute{2}};
  const auto routing = std::make_shared<const LiveClassRouting>(models, routes);
  REQUIRE(routing->complete());
  REQUIRE(routing->catalog().catalog->size() == 3);
  CHECK(routing->catalog().catalog->resolve("car") == 2);
  auto outputs = std::array{first.Annotation(), second.Annotation()};
  outputs.back().keypoints_available = false;
  LiveCandidateProduct product;
  product.PrepareDevice({3, 1}, 4, 4, outputs, LiveAnalysisFixture::HostMasks(first.count),
                        {.admitted = {}, .routing = routing, .active = 0b0101});
  REQUIRE(product.EnqueueDeviceCopy(1, &LiveAnalysisFixture::Copy).status == cudaSuccess);
  CHECK_FALSE(product.ready());
  CHECK(product.regions().empty());
  const auto settled = product.CompleteDeviceCopy();
  REQUIRE(settled.failed == LiveCandidateProduct::SlotFailures{});
  const auto regions = product.regions();
  REQUIRE(regions.size() == 2);
  CHECK(regions[0].accepts(0));
  CHECK_FALSE(regions[0].accepts(1));
  CHECK(regions[1].accepts(0));
  CHECK(regions[1].model_slot == 2);
  CHECK(regions[1].class_references[0] == 1);
  CHECK(regions[1].class_references[1] == 2);
  CHECK(regions[0].colors_rgb[1] == regions[1].colors_rgb[0]);
  std::array<std::uint8_t, 3> car{};
  imaging::raster::color::class_color(2, 3, car[0], car[1], car[2]);
  CHECK(regions[1].colors_rgb[1] == car);
  CHECK(regions[1].masks.plane.address == outputs[1].masks.address);
  CHECK(regions[1].Instance(1).mask == second.masks.data() + 4);
  CHECK(second.classes[0] == 0);
  CHECK(regions[0].keypoints[1].x == first.joints[1].x);
  CHECK(regions[0].class_catalog == regions[1].class_catalog);
  CHECK_FALSE(LiveClassRouting(models, std::array{LiveCropRoute{2, {"person"}}}).complete());
  models[2].catalog = {};
  const LiveClassRouting raw(models, std::array{LiveCropRoute{2}});
  CHECK(raw.complete());
  CHECK(raw.catalog().domain == data::catalog::ClassReferenceDomain::RawOutputSlot);
  models[2].phase = LiveModelPhase::Failed;
  LiveClassRouting partial(models, routes);
  CHECK_FALSE(partial.complete());
  CHECK(partial.Valid(0));
  CHECK_FALSE(partial.Valid(1));
}

TEST_CASE(
    "Live catalog admission rolls back a conflicting or oversized model and isolates raw slots",
    "[live][multicrop][models]") {
  const bool conflict = GENERATE(true, false);
  std::array<LiveModelSlotState, kLiveModelSlots> models{};
  for (auto& model : models)
    model.phase = LiveModelPhase::Ready;
  const auto named = data::catalog::ClassReferenceDomain::Foreground;
  models[0].catalog = {LiveAnalysisFixture::MakeCatalog(), named, 2};
  std::vector<std::string> names{"uncommitted"};
  if (conflict)
    names.emplace_back("person");  // Missing the admitted joint schema.
  else
    while (names.size() < data::catalog::kClassCatalogCapacity)
      names.push_back(std::to_string(names.size()));
  models[1].catalog = {std::make_shared<data::catalog::ClassCatalog>(names), named,
                       static_cast<std::uint32_t>(names.size())};
  models[2].catalog = {
    std::make_shared<data::catalog::ClassCatalog>(std::vector<std::string>{"third"}), named, 1};
  const LiveClassRouting routing(
      models, std::array{LiveCropRoute{0}, LiveCropRoute{1}, LiveCropRoute{2}, LiveCropRoute{3}});
  REQUIRE_FALSE(routing.complete());
  CHECK(routing.Valid(0));
  CHECK_FALSE(routing.Valid(1));
  CHECK(routing.Valid(2));
  CHECK_FALSE(routing.Valid(3));
  CHECK(routing.indices(1).empty());
  CHECK_FALSE(routing.catalog().catalog->resolve("uncommitted"));
  CHECK(routing.catalog().catalog->resolve("third") == 2);
  models[2].catalog = {};
  const LiveClassRouting raw(models, std::array{LiveCropRoute{2}, LiveCropRoute{3}});
  CHECK(raw.Valid(0));
  CHECK_FALSE(raw.Valid(1));
}

TEST_CASE("Live discards all sibling crops of an invalid compact result",
          "[live][multicrop][models]") {
  LiveAnalysisFixture good, bad;
  const auto invalid = GENERATE(0, 1, 2, 3, 4);
  if (invalid == 0)
    *bad.count = 3;
  if (invalid == 1)
    bad.joint_counts[0] = 1;
  if (invalid == 2)
    bad.classes[1] = 2;
  std::array<LiveModelSlotState, 2> models{};
  for (auto& model : models) {
    model.phase = LiveModelPhase::Ready;
    model.catalog = {good.catalog, data::catalog::ClassReferenceDomain::Foreground, 2};
  }
  const auto routing = std::make_shared<const LiveClassRouting>(
      models, std::array{LiveCropRoute{0}, LiveCropRoute{1}, LiveCropRoute{0}});
  auto outputs = std::array{good.Annotation(), good.Annotation(), bad.Annotation()};
  if (invalid >= 3) {
    outputs.back().count.SetKnown(0, 2);
    outputs.back().keypoints_available = false;
    if (invalid == 3)
      outputs.back().class_domain = data::catalog::ClassReferenceDomain::RawOutputSlot;
    else {
      auto reordered = bad.catalog->record();
      std::ranges::reverse(reordered.names);
      std::ranges::reverse(*reordered.keypoints);
      outputs.back().class_catalog = std::make_shared<data::catalog::ClassCatalog>(reordered);
    }
  }
  LiveCandidateProduct product;
  const auto settled = LiveAnalysisFixture::DeliverAnnotations(
      product, {3, 1}, outputs, good.count, {4, 4},
      {.admitted = {}, .routing = routing, .active = 0b0011});
  REQUIRE(settled.failed[0]);
  CHECK(std::ranges::count(settled.failed, nullptr) == kLiveModelSlots - 1);
  REQUIRE(product.regions().size() == 3);
  for (std::size_t i = 0; i < 3; ++i) {
    const auto& region = product.regions()[i];
    CHECK(region.executed == (i == 1));
    CHECK(region.count == (i == 1 ? 2U : 0U));
    CHECK(region.masks_available == (i == 1));
    CHECK(bool(region.masks.storage.custody) == (i == 1));
    CHECK(region.class_references.size() == region.count);
  }
}

TEST_CASE("Live distinguishes empty executions from inactive slots and invalid crop filters",
          "[live][multicrop][models]") {
  LiveAnalysisFixture good, empty;
  *empty.count = 0;
  const runtime::AnalysisCatalog catalog{good.catalog,
                                         data::catalog::ClassReferenceDomain::Foreground, 2};
  const LiveModelSlotState model{.phase = LiveModelPhase::Ready, .catalog = catalog};
  const auto routing = std::make_shared<const LiveClassRouting>(
      std::array{model, model},
      std::array{LiveCropRoute{0}, LiveCropRoute{1}, LiveCropRoute{0, {"unknown"}}});
  const LiveAnalysisFixture::RuntimeAnnotation unavailable{.source_region = {1, 1, 2, 2}};
  const auto outputs =
      std::array{empty.Annotation(GENERATE(false, true)), unavailable, unavailable};
  LiveCandidateProduct product;
  const auto settled =
      LiveAnalysisFixture::DeliverAnnotations(product, {3, 1}, outputs, good.count, {4, 4},
                                              {.admitted = {}, .routing = routing, .active = 1});
  REQUIRE(settled.failed == LiveCandidateProduct::SlotFailures{});
  REQUIRE(product.regions().size() == outputs.size());
  for (std::size_t i = 0; i < outputs.size(); ++i) {
    const auto& region = product.regions()[i];
    CHECK(region.executed == (i == 0));
    CHECK(region.count == 0);
    CHECK(region.model_slot == routing->assignment(i).slot);
    CHECK_FALSE(region.masks.storage.custody);
  }
  CHECK(product.regions().front().class_catalog == routing->catalog().catalog);
  const auto refused = LiveAnalysisFixture::DeliverAnnotations(
      product, {3, 2}, std::span{&unavailable, 1}, {}, {4, 4},
      {.admitted = catalog, .routing = {}, .active = {}});
  REQUIRE(refused.refusal);
  CHECK(std::string_view(refused.refusal) ==
        "Live candidate class meaning differs from the admitted model");
}

TEST_CASE("Live validates reserved detector storage but reads only initialized planes",
          "[live][planes]") {
  using runtime::AnalysisPlaneUse;
  const bool pending = GENERATE(false, true);
  LiveAnalysisFixture source;
  *source.count = 1;
  auto annotation = source.Annotation(pending);
  auto proposals = source.boxes;
  annotation.proposals_xyxy =
      LiveAnalysisFixture::Buffer(proposals, {2, 4}, LiveAnalysisFixture::Element::Float32);
  annotation.masks_available = annotation.keypoints_available = false;
  REQUIRE(annotation.valid_planes(AnalysisPlaneUse::Supplied));
  for (auto* reserved : {&annotation.proposals_xyxy, &annotation.masks, &annotation.keypoints,
                         &annotation.keypoint_counts}) {
    --reserved->capacity_bytes;
    CHECK_FALSE(annotation.valid_planes(AnalysisPlaneUse::Supplied));
    CHECK(annotation.valid_planes(AnalysisPlaneUse::Initialized));
    ++reserved->capacity_bytes;
  }
  LiveCandidateProduct product;
  product.PrepareDevice({3, 1}, 4, 4, std::span{&annotation, 1});
  AnalysisAllocationProbe::copied_bytes = 0;
  REQUIRE(product.EnqueueDeviceCopy(1, &AnalysisAllocationProbe::Copy).status == cudaSuccess);
  product.CompleteDeviceCopy();
  constexpr auto row = sizeof(source.boxes[0]) + sizeof(source.classes[0]) +
                       sizeof(source.scores[0]) + sizeof(source.colors[0]);
  CHECK(AnalysisAllocationProbe::copied_bytes == (pending ? 2 * row + sizeof(std::int64_t) : row));
  REQUIRE(product.regions().size() == 1);
  const auto& region = product.regions().front();
  REQUIRE(region.count == 1);
  REQUIRE(region.colors_rgb.size() == 1);
  CHECK(region.colors_rgb.front() == source.colors.front());
  CHECK(region.proposals_xyxy.empty());
  CHECK(region.keypoints.empty());
  CHECK(region.keypoint_counts.empty());
  CHECK_FALSE(region.masks.storage.custody);
}

TEST_CASE("Live semantic capacity is reusable and failed growth preserves receiver publication") {
  SECTION("metadata copies use the known prefix or the pending capacity, independently of masks") {
    LiveAnalysisFixture source;
    *source.count = GENERATE(0, 1);
    AnalysisAllocationProbe::allocations = 0;
    LiveCandidateProduct product{LiveCandidateProduct::Storage::Host,
                                 &AnalysisAllocationProbe::Allocate};
    auto proposals = source.boxes;
    proposals.front()[0] = .25F;
    auto masks = std::make_shared<decltype(source.masks)>(source.masks);
    const std::weak_ptr<const void> retained = masks;
    auto reserved = source.Annotation(false);
    reserved.proposals_xyxy =
        LiveAnalysisFixture::Buffer(proposals, {2, 4}, LiveAnalysisFixture::Element::Float32);
    reserved.masks_available = reserved.keypoints_available = false;
    reserved.masks = {};
    product.ReserveReadback(reserved);
    const auto high_water = product.capacity_bytes();
    reserved.masks =
        LiveAnalysisFixture::Buffer(*masks, {2, 2, 2}, LiveAnalysisFixture::Element::Uint8);
    REQUIRE(reserved.valid_planes(runtime::AnalysisPlaneUse::Supplied));
    product.ReserveReadback(reserved);
    CHECK(product.capacity_bytes() == high_water);
    LiveCandidateProduct relocated;
    const std::array<float, 4>* first_boxes{};
    const bool observe = GENERATE(false, true);
    for (const bool pending : {false, true}) {
      auto annotation = source.Annotation(pending);
      annotation.proposals_xyxy = reserved.proposals_xyxy;
      annotation.proposals_available = true;
      annotation.masks = reserved.masks;
      AnalysisAllocationProbe::copied_bytes = 0;
      product.PrepareDevice({3, 1}, 4, 4, std::span{&annotation, 1},
                            LiveAnalysisFixture::HostMasks(masks));
      performance::AnalysisReadbackTotals observation;
      const auto submission = product.EnqueueDeviceCopy(1, &AnalysisAllocationProbe::Copy,
                                                        observe ? &observation : nullptr);
      std::uint64_t observed_bytes = 0;
      for (const auto& plane : observation.submitted)
        observed_bytes += plane.bytes.load();
      CHECK(observed_bytes == (observe ? AnalysisAllocationProbe::copied_bytes : 0));
      constexpr auto count_slot =
          performance::AnalysisReadbackTotals::slot(^^runtime::AnalysisAnnotationStorage::count);
      static_assert(count_slot == 0);
      CHECK(observation.submitted[count_slot].count.load() ==
            static_cast<unsigned>(observe && pending));
      constexpr auto mask_slot =
          performance::AnalysisReadbackTotals::slot(^^runtime::AnalysisAnnotationStorage::masks);
      static_assert(mask_slot == 6);
      CHECK(observation.attempted[mask_slot].count.load() == 0);
      CHECK(observation.submitted[mask_slot].bytes.load() == 0);
      REQUIRE(submission.status == cudaSuccess);
      CHECK(submission.attempted == (pending || *source.count != 0));
      product.CompleteDeviceCopy();
      constexpr auto bytes_per_object =
          sizeof(source.boxes[0]) + sizeof(proposals[0]) + sizeof(source.classes[0]) +
          sizeof(source.scores[0]) + sizeof(source.colors[0]) +
          2 * sizeof(LiveAnalysisFixture::Joint) + sizeof(source.joint_counts[0]);
      CHECK(AnalysisAllocationProbe::copied_bytes ==
            (pending ? 2 * bytes_per_object + sizeof(std::int64_t)
                     : *source.count * bytes_per_object));
      relocated.CopyFrom(product);
      REQUIRE(relocated.regions().size() == 1);
      const auto& region = product.regions()[0];
      const auto& copy = relocated.regions().front();
      REQUIRE(region.count == static_cast<std::size_t>(*source.count));
      CHECK(copy.count == region.count);
      const auto check_span = [&](auto original, auto moved, const auto& values,
                                  std::size_t width = 1) {
        REQUIRE(original.size() == region.count * width);
        CHECK(std::ranges::equal(std::as_bytes(original),
                                 std::as_bytes(std::span{values}.first(original.size()))));
        CHECK(std::ranges::equal(std::as_bytes(moved), std::as_bytes(original)));
        if (!original.empty())
          CHECK(moved.data() != original.data());
      };
      check_span(region.boxes_xyxy, copy.boxes_xyxy, source.boxes);
      check_span(region.proposals_xyxy, copy.proposals_xyxy, proposals);
      check_span(region.class_references, copy.class_references, source.classes);
      check_span(region.confidences, copy.confidences, source.scores);
      check_span(region.colors_rgb, copy.colors_rgb, source.colors);
      check_span(region.keypoints, copy.keypoints, source.joints, 2);
      check_span(region.keypoint_counts, copy.keypoint_counts, source.joint_counts);
      if (region.count) {
        REQUIRE(region.masks.storage.custody == masks);
        CHECK(copy.masks.storage.custody == masks);
        CHECK(copy.masks.plane.address == annotation.masks.address);
        CHECK(region.masks.plane.address == annotation.masks.address);
      } else {
        CHECK_FALSE(copy.masks.storage.custody);
        CHECK_FALSE(region.masks.storage.custody);
      }
      CHECK(product.capacity_bytes() == high_water);
      CHECK(AnalysisAllocationProbe::allocations == 1);
      if (!first_boxes)
        first_boxes = product.regions()[0].boxes_xyxy.data();
      CHECK(first_boxes == product.regions()[0].boxes_xyxy.data());
    }
    product.Reset();
    masks.reset();
    if (*source.count) {
      REQUIRE_FALSE(retained.expired());
      std::unique_ptr<gpu::PinnedHostBuffer> scratch;
      CHECK(relocated.regions().front().masks.Read(0, scratch).contains(0, 0, 2, 2));
      relocated.Reset();
    }
    CHECK(retained.expired());
  }
  AnalysisAllocationProbe::allocations = 0;
  AnalysisAllocationProbe::fail = false;
  LiveAnalysisFixture source;
  LiveAnalysisProduct compositor,
      receiver{LiveAnalysisProduct::Storage::Host, &AnalysisAllocationProbe::Allocate};
  *source.count = 0;
  source.Deliver(compositor, {3, 1}, false);
  receiver.CopyFrom(compositor);
  const auto capacity = receiver.capacity_bytes();
  *source.count = 2;
  source.Deliver(compositor, {3, 2}, false);
  AnalysisAllocationProbe::fail = true;
  CHECK_THROWS_AS(receiver.CopyFrom(compositor), std::bad_alloc);
  AnalysisAllocationProbe::fail = false;
  CHECK(receiver.frame() == LiveFrameId{3, 1});
  CHECK(receiver.ready());
  CHECK(receiver.regions()[0].count == 0);
  CHECK(receiver.capacity_bytes() == capacity);
  const std::weak_ptr<const void> refused_masks =
      compositor.regions().front().masks.storage.custody;
  compositor.Reset();
  CHECK(refused_masks.expired());
  source.Deliver(compositor, {3, 2}, false);
  receiver.CopyFrom(compositor);
  const auto allocations = AnalysisAllocationProbe::allocations;
  receiver.CopyFrom(compositor);
  CHECK(AnalysisAllocationProbe::allocations == allocations);
  CHECK(receiver.regions()[0].keypoint_counts[1] == 0);
}

TEST_CASE(
    "Live semantic admission rejects invalid extents and never publishes invalid completed "
    "counts") {
  LiveAnalysisFixture source;
  LiveCandidateProduct product;
  auto annotation = source.Annotation();
  SECTION("region outside source") {
    annotation.source_region.x = 4;
  }
  SECTION("rank") {
    annotation.keypoints.shape.rank = 2;
  }
  SECTION("full plane bytes even with a known zero count") {
    annotation.count.SetKnown(0, 2);
    annotation.keypoints.capacity_bytes -= sizeof(float);
  }
  SECTION("initialized masks need their plane") {
    annotation.masks = {};
  }
  SECTION("initialized joints need their counts") {
    annotation.keypoint_counts = {};
  }
  SECTION("initialized heads need candidate capacity") {
    annotation.count.Reset();
    annotation.value_capacity = 0;
  }
  SECTION("candidate capacity is exact even when more rows are advertised") {
    ++annotation.boxes_xyxy.shape.extents[0];
  }
  SECTION("dense masks cover the source region") {
    --annotation.masks.shape.extents[1];
  }
  SECTION("model mask extent must be nonempty") {
    annotation.masks.element_type = LiveAnalysisFixture::Element::Float16;
    annotation.masks.shape.extents[2] = 0;
  }
  SECTION("task joint capacity") {
    annotation.keypoint_capacity = 257;
  }
  SECTION("named domain") {
    annotation.class_domain = data::catalog::ClassReferenceDomain::RawOutputSlot;
  }
  CHECK_THROWS_AS(product.PrepareDevice({1, 1}, 4, 4, std::span{&annotation, 1},
                                        LiveAnalysisFixture::HostMasks(source.count)),
                  std::invalid_argument);
  CHECK_FALSE(product.ready());
  CHECK(product.regions().empty());
}

TEST_CASE("Live semantic completion validates survivor and named joint counts before publication") {
  const int invalid = GENERATE(0, 1, 2);
  LiveAnalysisFixture source;
  if (invalid == 0)
    *source.count = 3;
  if (invalid == 1)
    source.joint_counts[0] = 1;
  if (invalid == 2)
    source.classes[1] = 2;
  LiveAnalysisProduct product;
  CHECK_THROWS_AS(source.Deliver(product, {1, 1}), std::invalid_argument);
  CHECK_FALSE(product.ready());
  CHECK(product.regions().empty());
}

TEST_CASE("Live retains raw detection products without inventing joint or catalog meaning") {
  LiveAnalysisFixture source;
  auto annotation = source.Annotation(false);
  annotation.class_domain = data::catalog::ClassReferenceDomain::RawOutputSlot;
  annotation.class_catalog.reset();
  annotation.keypoints_available = false;
  annotation.keypoint_capacity = 0;
  annotation.keypoints = annotation.keypoint_counts = {};
  annotation.masks_available = false;
  source.classes = {91, 365};
  LiveCandidateProduct product;
  product.PrepareDevice({1, 1}, 4, 4, std::span{&annotation, 1});
  REQUIRE(product.EnqueueDeviceCopy(1, &LiveAnalysisFixture::Copy).status == cudaSuccess);
  product.CompleteDeviceCopy();
  const auto& region = product.regions()[0];
  CHECK(region.class_references[1] == 365);
  CHECK_FALSE(region.class_catalog);
  CHECK_FALSE(region.keypoints_available);
  CHECK(region.keypoints.empty());
  CHECK_FALSE(region.masks_available);
  CHECK_FALSE(region.masks.storage.custody);
  CHECK(region.boxes_xyxy[1][2] == 3.F);
}

TEST_CASE("Live compact and paced transfer batches reject incomplete plans before issuing work") {
  detail::AnalysisCopyBatch<1> batch;
  std::uint32_t source = 1, destination = 0;
  CHECK(batch.Submit(nullptr) == cudaSuccess);
  batch.Stage(&source, sizeof(source));
  CHECK(batch.Submit(nullptr) == cudaErrorInvalidValue);
  batch.Bind(&destination);
  CHECK(batch.ready());
  batch.Stage(&source, sizeof(source));
  CHECK(batch.Submit(nullptr) == cudaErrorInvalidValue);
  CHECK(destination == 0);
}

struct AnalysisCopyFailure final {
  static inline std::size_t copies = 0;

  static cudaError_t Copy(void* target, const void* source, std::size_t bytes,
                          std::uintptr_t stream) noexcept {
    if (++copies == 3)
      return cudaErrorLaunchFailure;
    return LiveAnalysisFixture::Copy(target, source, bytes, stream);
  }
};

TEST_CASE(
    "Live partial semantic submission remains unpublished until its owner settles and resets") {
  LiveAnalysisFixture source;
  auto annotation = source.Annotation();
  LiveCandidateProduct product;
  product.PrepareDevice({1, 1}, 4, 4, std::span{&annotation, 1},
                        LiveAnalysisFixture::HostMasks(source.count));
  CHECK_THROWS_AS(product.CompleteDeviceCopy(), std::logic_error);
  AnalysisCopyFailure::copies = 0;
  const auto missing_stream = product.EnqueueDeviceCopy(0, &AnalysisCopyFailure::Copy);
  CHECK(missing_stream.status == cudaErrorInvalidValue);
  CHECK_FALSE(missing_stream.attempted);
  performance::AnalysisReadbackTotals observation;
  const auto failed = product.EnqueueDeviceCopy(1, &AnalysisCopyFailure::Copy, &observation);
  std::size_t attempted{}, submitted{};
  for (const auto& plane : observation.attempted)
    attempted += plane.count.load();
  for (const auto& plane : observation.submitted)
    submitted += plane.count.load();
  CHECK(attempted == 3);
  CHECK(submitted == 2);
  // The third physical submission is class references. The reserved proposal slot had no transfer.
  CHECK(observation.attempted[3].bytes.load() == 2 * sizeof(std::int32_t));
  CHECK(observation.submitted[3].count.load() == 0);
  CHECK(observation.attempted[2].count.load() == 0);
  CHECK(failed.status == cudaErrorLaunchFailure);
  CHECK(failed.attempted);
  CHECK(AnalysisCopyFailure::copies == 3);
  CHECK_FALSE(product.ready());
  CHECK(product.regions().empty());
  CHECK_THROWS_AS(product.CompleteDeviceCopy(), std::logic_error);
  CHECK_THROWS_AS(product.ReserveReadback(annotation), std::logic_error);
  // The injected copies have already settled. Production uses its slot stream.
  product.SettleDeviceCopy();
  product.Reset();
  source.Deliver(product, {1, 2});
  CHECK(product.ready());
  CHECK(product.regions()[0].keypoint_counts[0] == 2);
}

struct StartupOwner final {
  std::atomic_bool failed{false};

  [[nodiscard]] LiveDataPlaneConfig Configuration(
      test_support::LiveCaptureFixture* camera = nullptr) {
    LiveDataPlaneConfig config;
    config.source = LiveSource::VideoDevice;
    config.resource_worker = mmltk::frameworks::gpu::ResourceOwnerWorkerCapability{
      this, 1, [](const void*, std::uintptr_t) noexcept { return true; },
      [](const void* context, std::uintptr_t) noexcept {
        static_cast<StartupOwner*>(const_cast<void*>(context))->failed = true;
        return true;
      }};
    config.capture.cuda_device_index = 0;
    config.capture.width = config.capture.height = 32;
    config.capture.device_path = camera ? camera->path() : "/nonexistent-live-test-camera";
    if (camera)
      config.capture.device_api = camera->api();
    return config;
  }

  [[nodiscard]] LiveDataPlaneConfig AnalyzerConfiguration() {
    auto config = Configuration();
    config.capture.execution =
        gpu::resolve_device_execution(0, common::system::NumaTopology::Capture());
    const auto& cpus = config.capture.execution->placement.cpus;
    config.decision_cpu = cpus[1 % cpus.size()];
    return config;
  }
};

gpu::CudaDeviceOwner observed_cuda_device(std::atomic<cudaError_t>& physical, int device = 0) {
  return {device, &physical, [](void* context, cudaError_t status) noexcept {
            gpu::record_first_cuda_failure(*static_cast<std::atomic<cudaError_t>*>(context),
                                           status);
          }};
}

struct WhitePixelSourceFixture final {
  test::ScopedTestStream stream{0};
  const gpu::DeviceExecution execution =
      gpu::resolve_device_execution(0, common::system::NumaTopology::Capture());
  const std::shared_ptr<LivePolicyCompiler> compiler = std::make_shared<LivePolicyCompiler>();
  std::shared_ptr<LivePolicyRead> policy = std::make_shared<LivePolicyRead>();
};

struct TrackingFixture final {
  WhitePixelSourceFixture source;
  LiveDecisionWorker worker{0, source.execution,
                            std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0})};
  std::uint64_t sequence{};

  LiveAnalyzedInput Process(std::uint64_t generation, VisualExtent extent,
                            runtime::AnalysisCatalog catalog,
                            std::span<const LiveAnalysisFixture::RuntimeAnnotation> annotations,
                            LiveTrackingSettings settings) {
    ++sequence;
    LiveAnalyzedInput input{.completion = LiveAnalysisFixture::WhitePixelCompletion(
                                {1, sequence}, extent, source.stream.get(), source.execution,
                                source.compiler, source.policy, generation, std::move(catalog),
                                annotations, 0, sequence, false)};
    input.display.tracking = settings;
    worker.Evaluate(input, source.policy, {});
    return input;
  }
};

LiveAnalysisProviders single_model(LiveAnalysisProviderFactory create) {
  LiveAnalysisProviders models{};
  models.front().create = std::move(create);
  return models;
}

[[nodiscard]] auto start_scoped_plane(LiveMediaDataPlane& plane,
                                      test::TestNotification* notification = nullptr,
                                      LiveAnalysisProviderFactory factory = {},
                                      std::function<void()> before_stop = {}) {
  if (notification)
    plane.set_revision_listener({notification, &test::TestNotification::Notify});
  REQUIRE(plane.start(single_model(std::move(factory))).running());
  return test::ScopedTestCleanup([&plane, before_stop = std::move(before_stop)] {
    if (before_stop)
      before_stop();
    static_cast<void>(plane.stop());
  });
}

constexpr auto any_output = [](const auto&...) {
  return true;
};
constexpr auto analyzed_output = [](const auto&, const LiveOutputFrame& view) {
  return view.analysis->analyzed();
};

// A null destination inspects the selected frame without retaining a lease.
template <class Match = decltype(any_output), class Before = decltype(any_output)>
[[nodiscard]] bool wait_for_output(LiveMediaDataPlane& plane, test::TestNotification& changed,
                                   LiveCompositeOutputLease* retained, Match match = {},
                                   Before before = {}, std::chrono::seconds timeout = 10s) {
  LiveCompositeOutputLease inspected;
  auto& output = retained ? *retained : inspected;
  return changed.Wait(
      [&] {
        const auto revision = plane.newest_revision();
        if (!revision || !before(*revision) || !plane.try_acquire_output(*revision, &output))
          return false;
        const bool accepted = match(*revision, output.view());
        if (!accepted || !retained)
          std::move(output).Complete();
        return accepted;
      },
      timeout);
}

void read_output_rgba(const LiveOutputFrame& view, gpu::ImagePlaneKind kind, VisualExtent extent,
                      std::span<std::uint8_t> destination) {
  REQUIRE(VisualExtent{view.width, view.height} == extent);
  const auto row = std::size_t{extent.width} * 4U;
  REQUIRE(row > 0U);
  REQUIRE(extent.height <= destination.size() / row);
  const bool clean = kind == gpu::ImagePlaneKind::Clean;
  const auto address = clean ? view.clean : view.semantic;
  const auto pitch = clean ? view.clean_pitch_bytes : view.semantic_pitch_bytes;
  MMLTK_REQUIRE_CUDA(cudaMemcpy2D(destination.data(), row, reinterpret_cast<const void*>(address),
                                  pitch, row, extent.height, cudaMemcpyDeviceToHost));
}

void inspect_camera_output(LiveMediaDataPlane& plane, test::TestNotification& changed,
                           auto inspect) {
  LiveCompositeOutputLease frame;
  const test::ScopedTestCleanup release([&] {
    if (frame)
      std::move(frame).Complete();
  });
  const bool acquired = wait_for_output(plane, changed, &frame, {}, {}, 15s);
  INFO(plane.first_failure().message);
  REQUIRE(acquired);
  const auto& view = frame.view();
  REQUIRE(view.valid());
  MMLTK_REQUIRE_CUDA(cudaEventSynchronize(reinterpret_cast<cudaEvent_t>(view.ready_event)));
  std::array<std::uint8_t, 4> pixel{};
  MMLTK_REQUIRE_CUDA(cudaMemcpy(pixel.data(), reinterpret_cast<const void*>(view.clean),
                                pixel.size(), cudaMemcpyDeviceToHost));
  CHECK(pixel[3] == 255);
  inspect(frame, pixel);
}

struct CameraDataPlaneFixture final {
  test::ScopedTempDir directory;
  test_support::LiveCaptureFixture camera;
  StartupOwner owner;
  LiveDataPlaneConfig config;
  LiveMediaDataPlane plane;

  explicit CameraDataPlaneFixture(const char* name, std::uint64_t frame_limit = 0,
                                  LiveDetectionCallback observe = {})
      : directory(name),
        camera(directory / "capture.fifo", frame_limit),
        config(owner.Configuration(&camera)),
        plane([&] {
          config.detection_completed = std::move(observe);
          return config;
        }()) {}
};

struct PlaneInputs final {
  bool empty{};
  std::atomic_uint* calls{};
  bool fail_release{};
  std::function<void(LiveFrameId)> submitted{};
  std::function<void(runtime::AnalysisAnnotationStorage&)> allocation{};
  int category{};
  std::vector<std::string> names{"object"};
  std::vector<std::int32_t> categories{};
  std::vector<std::array<float, 4>> boxes{}, proposals{};
};

class PlaneTestProvider final : public runtime::AnalysisProvider {
  using Runtime = runtime::AnalysisRequest;
  cudaStream_t stream_;
  cudaEvent_t event_ = nullptr;
  PlaneInputs inputs_;

  cudaError_t settlement_status(cudaError_t status) const noexcept {
    return status == cudaSuccess && inputs_.fail_release ? cudaErrorIllegalAddress : status;
  }

  const std::array<float, 4> box_{4, 4, 26, 26};
  const std::array<std::uint8_t, 3> color_{255, 0, 0};
  const float confidence_ = .9F;
  std::shared_ptr<const data::catalog::ClassCatalog> catalog_;

public:
  explicit PlaneTestProvider(std::uintptr_t stream, PlaneInputs inputs = {})
      : stream_(reinterpret_cast<cudaStream_t>(stream)),
        inputs_(std::move(inputs)),
        catalog_(std::make_shared<const data::catalog::ClassCatalog>(std::move(inputs_.names))) {
    auto& categories = inputs_.categories;
    if (categories.empty()) {
      categories.resize(catalog_->size());
      std::iota(categories.begin(), categories.end(), inputs_.category);
    }
    for (const auto* coordinates : {&inputs_.boxes, &inputs_.proposals})
      if (!coordinates->empty() && coordinates->size() != categories.size())
        throw std::invalid_argument("fixture boxes and classes differ");
    if (cudaEventCreateWithFlags(&event_, cudaEventDisableTiming) != cudaSuccess)
      throw std::runtime_error("fixture event");
  }

  ~PlaneTestProvider() override {
    if (event_)
      static_cast<void>(cudaEventDestroy(event_));
  }

  runtime::AnalysisCatalog catalog() const noexcept override {
    return {catalog_, data::catalog::ClassReferenceDomain::Foreground,
            static_cast<std::uint32_t>(catalog_->size())};
  }

  runtime::AnalysisOutputCapacity capacity(runtime::AnalysisRegion region) const noexcept override {
    return {.candidates = static_cast<std::uint32_t>(inputs_.categories.size()),
            .mask_width = region.width,
            .mask_height = region.height};
  }

  ProviderWorkResult DoAnalyze(const Runtime& request) noexcept override {
    using namespace mmltk::backend::ml::runtime;
    if (inputs_.calls)
      ++*inputs_.calls;
    if (inputs_.submitted)
      inputs_.submitted({request.identity.source, request.identity.operation});
    if (fail_submission)
      return {.identity = request.identity, .terminal = AnalysisTerminal::ExecutionFailure};
    auto status =
        cudaStreamWaitEvent(stream_, reinterpret_cast<cudaEvent_t>(request.source_ready.event), 0);
    for (auto& output : request.annotations) {
      const auto copy = [&](std::uintptr_t destination, const void* source, std::size_t bytes) {
        if (status == cudaSuccess)
          status = cudaMemcpyAsync(reinterpret_cast<void*>(destination), source, bytes,
                                   cudaMemcpyHostToDevice, stream_);
      };
      for (std::size_t i = 0; i < inputs_.categories.size(); ++i) {
        const auto& box = inputs_.boxes.empty() ? box_ : inputs_.boxes[i];
        copy(output.boxes_xyxy.address + i * sizeof(box), box.data(), sizeof(box));
        const auto& proposal = inputs_.proposals.empty() ? box : inputs_.proposals[i];
        if (output.proposals_xyxy.address)
          copy(output.proposals_xyxy.address + i * sizeof(proposal), proposal.data(),
               sizeof(proposal));
        copy(output.colors_rgb.address + i * sizeof(color_), color_.data(), sizeof(color_));
        copy(output.confidences.address + i * sizeof(confidence_), &confidence_,
             sizeof(confidence_));
      }
      output.proposals_available = output.proposals_xyxy.address != 0;
      copy(output.class_references.address, inputs_.categories.data(),
           inputs_.categories.size() * sizeof(inputs_.categories[0]));
      if (status == cudaSuccess)
        status = cudaMemsetAsync(
            reinterpret_cast<void*>(output.masks.address), 1,
            inputs_.categories.size() * output.source_region.width * output.source_region.height,
            stream_);
      output.class_catalog = catalog_;
      output.class_domain = data::catalog::ClassReferenceDomain::Foreground;
      output.masks_available = true;
      output.count.SetKnown(inputs_.empty ? 0 : inputs_.categories.size(), output.value_capacity);
      if (inputs_.allocation)
        inputs_.allocation(output);
    }
    if (status == cudaSuccess)
      status = cudaEventRecord(event_, stream_);
    if (status != cudaSuccess)
      return {.identity = request.identity, .physical_status = status};
    return {.identity = request.identity,
            .terminal = AnalysisTerminal::Completed,
            .completed_ns = 1,
            .output_count = request.annotations.size(),
            .completion = {request.source.device, reinterpret_cast<std::uintptr_t>(event_),
                           reinterpret_cast<std::uintptr_t>(stream_)}};
  }

  runtime::AnalysisInput binding{};
  std::function<runtime::CapturedAnalysis(runtime::AnalysisAnnotationStorage)> capture;

  runtime::AnalysisInput AcquireInput(std::uintptr_t) override { return binding; }

  runtime::CapturedAnalysis Capture(const runtime::AnalysisInput&,
                                    runtime::AnalysisAnnotationStorage output) override {
    return capture(std::move(output));
  }

  std::function<void()> verify_selection;
  bool fail_submission{};
  bool startup_primed{};

  bool primed() const noexcept override { return startup_primed; }

  void VerifyAdmission(std::stop_token) const override {
    if (verify_selection)
      verify_selection();
  }

  std::function<void()> physical_completion;

  runtime::RuntimeStatus ObserveCompletion(const runtime::AnalysisCompletion&) noexcept override {
    const auto status = settlement_status(cudaEventSynchronize(event_));
    if (status == cudaSuccess && physical_completion)
      physical_completion();
    return status;
  }

  runtime::RuntimeStatus RetireIssuedWork(const ProviderWorkResult&) noexcept override {
    return settlement_status(cudaStreamSynchronize(stream_));
  }

  runtime::RuntimeStatus DoShutdown() noexcept override { return cudaSuccess; }
};

LiveAnalysisProviderFactory plane_factory(PlaneInputs inputs = {}) {
  return [inputs = std::move(inputs)](auto stream, std::stop_token) {
    return std::make_shared<PlaneTestProvider>(stream.native_handle, inputs);
  };
}

DeviceFrameLease single_pixel_input(std::shared_ptr<test::ScopedTestStream> producer = {},
                                    std::uint64_t sequence = 1,
                                    std::optional<std::array<std::uint8_t, 3>> bgr = {},
                                    capture::SourceArrival arrival = {},
                                    std::shared_ptr<detail::DeviceFrameAdmission> admission = {}) {
  struct Source {
    std::shared_ptr<std::array<std::uint8_t, 3>> pixels =
        test::allocate_cuda_test_object<std::array<std::uint8_t, 3>>();
    std::shared_ptr<test::ScopedTestStream> producer;
    std::shared_ptr<detail::DeviceFrameGeneration> publication;
    DeviceFrameView view;

    ~Source() {
      if (view.ready)
        static_cast<void>(cudaEventDestroy(view.ready));
    }
  };

  auto source = std::make_shared<Source>();
  source->producer = std::move(producer);
  auto& view = source->view;
  if (source->producer)
    view.stream = source->producer->get();
  view.frame = {1, sequence};
  view.arrival = arrival;
  view.produced_ns = common::system::steady_clock_now_ns();
  view.capture_identity = {1, 1};
  view.capture.identity = {1, 1};
  view.capture.sampled = {0, 0, 1, 1};
  view.capture.source_extent = {1, 1};
  view.width = view.height = view.region.width = view.region.height = 1;
  view.pitch_bytes = 3;
  view.allocation_extent = view.initialized_extent = {1, 1};
  view.allocation_bytes = 3;
  view.pixels = view.allocation_base = reinterpret_cast<CUdeviceptr>(source->pixels.get());
  if (bgr)
    for (std::size_t channel = 0; channel < 3; ++channel)
      MMLTK_REQUIRE_CUDA(cudaMemsetAsync(reinterpret_cast<void*>(view.pixels + channel),
                                         (*bgr)[channel], 1, view.stream));
  if (admission) {
    source->publication = test::allocate_cuda_test_object<detail::DeviceFrameGeneration>();
    view.publication = source->publication.get();
    view.admission = admission.get();
    view.admission_owner = std::move(admission);
    view.visibility_stamp = &view.publication->visible;
    REQUIRE(
        detail::produce_frame(source->publication.get(),
                              {view.admission, reinterpret_cast<const std::uint8_t*>(view.pixels),
                               arrival.session, arrival.ordinal},
                              false, view.stream) == cudaSuccess);
  }
  MMLTK_REQUIRE_CUDA(cudaEventCreateWithFlags(&view.ready, cudaEventDisableTiming));
  MMLTK_REQUIRE_CUDA(cudaEventRecord(view.ready, view.stream));
  return DeviceFrameLease{std::move(source), &view};
}

struct ScreenIngressFixture final {
  StartupOwner worker;
  gpu::ResourceOwnerCommandAuthority commands{worker.Configuration().resource_worker};
  cudaError_t physical = cudaSuccess;
  LivePhysicalCudaContext cuda;
  capture::test_support::ScreenCaptureFixture desktop;
  capture::test_support::ObservedScreen screen{desktop};
  gpu::TerminalCudaRetirementOwner retirement{1};
  ScreenFrameTransfer transfer{0, retirement, cuda.release_status()};
  LiveVideoIngress ingress{nullptr, {32, 32}, 1, cuda, &transfer};

  ScreenIngressFixture(bool stationary, void (*record_failure)(void*, cudaError_t) noexcept)
      : cuda(commands.binding(),
             {.device = 0, .context = &physical, .record_failure = record_failure},
             gpu::cuda_runtime_device_api()),
        desktop({.pattern = {.width = 32, .height = 32, .stationary = stationary}}) {}
};

// Keep the destination and promise alive through plane shutdown on timeout.
struct CameraReadback {
  std::array<std::uint8_t, 32 * 32 * 3> pixels{};
  std::promise<std::size_t> copied;

  const auto& Read(LiveMediaDataPlane& plane, LiveFrameId frame, std::string_view name,
                   std::chrono::milliseconds timeout) {
    REQUIRE(plane.request_raw_readback(
        {.frame = frame,
         .destination = pixels,
         .context = &copied,
         .complete = [](void* context, LiveFrameId, std::size_t bytes, bool completed) noexcept {
           try {
             static_cast<std::promise<std::size_t>*>(context)->set_value(completed ? bytes : 0);
           } catch (...) {
           }
         }}));
    REQUIRE(test::await_test_promise(copied, name, timeout) == pixels.size());
    return pixels;
  }
};

TEST_CASE("Camera source and cap changes preserve the driver's admitted fractional interval",
          "[live][cuda][cadence]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool start_capped = GENERATE(false, true);
  const capture::SourceRate source{60000, 1001}, cap{30000, 1001}, unreduced{60000, 2002};
  test::ScopedTempDir directory("live-camera-rate");
  test_support::LiveCaptureFixture camera(directory / "capture.fifo");
  std::atomic_uint sets{};
  std::atomic_uint64_t dequeues{};
  std::atomic<capture::SourceRate> requested{};
  StartupOwner owner;
  auto config = owner.Configuration(&camera);
  if (start_capped)
    config.capture.rate_cap = unreduced;
  test_support::LiveCaptureIntercept intercept(
      camera, [&](auto forward, int, unsigned long op, void* arg) noexcept {
        if (op == VIDIOC_S_PARM) {
          auto& interval = static_cast<v4l2_streamparm*>(arg)->parm.capture.timeperframe;
          requested = capture::SourceRate{interval.denominator, interval.numerator};
          ++sets;
          if (interval.numerator == 1 && interval.denominator == 30)
            interval = {1001, 30000};
        }
        const auto result = forward();
        if (op == VIDIOC_DQBUF && result == 0)
          ++dequeues;
        return result;
      });
  config.capture.device_api = intercept.api();
  test::TestNotification changed;
  CameraReadback readback;

  struct ShortRead {
    LiveMediaDataPlane* plane{};
    LiveRawFrameReadback request{};
    std::promise<bool> refused;
    unsigned deliveries{};
    std::array<std::uint8_t, 1> byte{77};
  } short_read;

  LiveMediaDataPlane plane(config);
  const auto stop = start_scoped_plane(plane, &changed);
  REQUIRE(plane.edit(CancelLiveCrop{}));
  const auto wait = [&](capture::SourceRate expected, unsigned expected_sets) {
    REQUIRE(changed.Wait(
        [&] {
          const auto cadence = plane.capture_facts().cadence;
          return sets >= expected_sets && cadence.source == source &&
                 cadence.negotiated == expected;
        },
        10s));
    CHECK(sets == expected_sets);
  };
  if (!start_capped) {
    wait(source, 0);
    plane.set_rate_cap(unreduced);
  }
  wait(cap, 1);
  CHECK(requested.load() == cap);
  LiveCompositeOutputLease held;
  REQUIRE(wait_for_output(plane, changed, &held));
  plane.set_rate_cap(cap);
  // Completion of this readback crosses the ingress worker's next cap handoff.
  const auto& pixels =
      readback.Read(plane, held.frame_revision().frame, "fractional camera frame", 10s);
  CHECK(pixels[0] == 96);
  // The device loop has reconsidered its request between these dequeues.
  const auto observed = dequeues.load();
  REQUIRE(changed.Wait(
      [&] {
        const auto next = plane.newest_revision();
        return dequeues >= observed + 2 && next &&
               next->frame.sequence > held.frame_revision().frame.sequence;
      },
      10s));
  const auto observed_timing = plane.model_state().performance.timing;
  CHECK(observed_timing.source_session == held.frame_revision().frame.session);
  CHECK(observed_timing.newest_ordinal > held.view().arrival.ordinal);
  CHECK(observed_timing.between.latest_ms.has_value());
  CHECK(sets == 1);
  // An undersized request settles without copying and retains admission
  // through its callback, even when that callback reenters the owner.
  short_read.plane = &plane;
  short_read.request = {
    held.frame_revision().frame, short_read.byte, &short_read,
    [](void* context, LiveFrameId id, std::size_t bytes, bool completed) noexcept {
      auto& read = *static_cast<ShortRead*>(context);
      if (++read.deliveries > 1)
        return;
      read.refused.set_value(id == read.request.frame && !completed && bytes == 0 &&
                             !read.plane->request_raw_readback(read.request));
    }};
  REQUIRE(plane.request_raw_readback(short_read.request));
  REQUIRE(test::await_test_promise(short_read.refused, "short Live readback", 10s));
  CHECK(short_read.byte[0] == 77);
  plane.set_rate_cap({30, 1});
  wait(cap, 2);
  CHECK(requested.load() == capture::SourceRate{30, 1});
  plane.set_rate_cap({});
  wait(source, 3);
  CHECK(requested.load() == source);
  REQUIRE(held.view().analysis);
  CHECK(held.view().analysis->frame() == held.frame_revision().frame);
  std::move(held).Complete();
}

TEST_CASE(
    "Live measurement retains immutable monotonic intervals after disarming and retains overflow "
    "counts",
    "[live][telemetry]") {
  using performance::CounterMetric;
  using performance::DurationMetric;
  auto probe = std::make_unique<performance::LiveMeasurement>();
  const auto capacity = static_cast<unsigned>(probe->windows.size());
  for (unsigned i = 0; i < capacity; ++i) {
    auto& window = probe->windows[i];
    window.begin_ns = 100 + 200 * i;
    window.end_ns = window.begin_ns + 101;
    window.instrumented = i != 1;
  }
  auto& first = probe->windows.front();
  auto& last = probe->windows.back();
  const auto losses = CounterMetric::overlapping_loss_reports;
  CHECK(probe->at(150) == nullptr);
  CHECK(probe->selected_window() == nullptr);
  probe->selected.store(1);
  CHECK(probe->selected_window() == nullptr);  // The first interval has not been published.
  probe->published.store(1);
  CHECK(probe->selected_window() == &first);
  probe->selected.store(capacity);
  CHECK(probe->selected_window() == nullptr);
  probe->published.store(capacity);
  CHECK(probe->selected_window() == &last);
  SECTION("published bounds and instrumentation govern selection") {
    probe->selected.store(2);
    CHECK(probe->selected_window() == nullptr);
    CHECK(probe->at(300) == nullptr);
    for (const auto index : {capacity + 1, std::numeric_limits<unsigned>::max()}) {
      probe->selected.store(index);
      CHECK(probe->selected_window() == nullptr);
      probe->published.store(index);
      probe->selected.store(1);
      CHECK(probe->selected_window() == nullptr);
      CHECK(probe->at(150) == nullptr);
      probe->lost(100, last.end_ns);
      CHECK(first.counters[losses].load() == 0);
      CHECK(last.counters[losses].load() == 0);
      probe->published.store(capacity);
    }
  }
  SECTION("completion timestamps retain their half-open interval after disarm") {
    probe->selected.store(0);
    CHECK(probe->selected_window() == nullptr);
    CHECK(probe->at(0) == nullptr);
    CHECK(probe->at(99) == nullptr);
    CHECK(probe->at(100) == &first);
    REQUIRE(probe->at(200) == &first);
    CHECK(probe->at(201) == nullptr);
    CHECK(probe->at(last.begin_ns) == &last);
    CHECK(probe->at(last.end_ns) == nullptr);
    probe->at(200)->durations[DurationMetric::complete_provider_wall].add(70);
    CHECK(first.durations[DurationMetric::complete_provider_wall].ns.front() == 70);
    CHECK(last.durations[DurationMetric::complete_provider_wall].count.load() == 0);
  }
  SECTION("loss reports cover precisely the intersecting instrumented windows") {
    probe->selected.store(0);
    probe->lost(0, last.end_ns);
    probe->lost(201, 200);
    probe->lost(201, 499);
    probe->lost(last.end_ns, last.end_ns);
    for (const auto& window : probe->windows)
      CHECK(window.counters[losses].load() == 0);
    probe->lost(99, 100);
    probe->lost(200, last.begin_ns);
    CHECK(first.counters[losses].load() == 2);
    CHECK(probe->windows[1].counters[losses].load() == 0);
    for (unsigned i = 2; i < capacity; ++i)
      CHECK(probe->windows[i].counters[losses].load() == 1);
  }
  SECTION("samples retain the first capacity entries and count subsequent submissions") {
    auto& samples = first.durations[DurationMetric::source_timestamp_to_gpu];
    for (std::size_t i = 0; i < samples.ns.size(); ++i)
      samples.add(i);
    CHECK(samples.count.load() == samples.ns.size());
    samples.add(42);
    CHECK(samples.count.load() == samples.ns.size() + 1);
    CHECK(samples.ns.front() == 0);
    CHECK(samples.ns.back() == samples.ns.size() - 1);
  }
}

TEST_CASE("TTD samples consecutive source arrivals and whole concurrent detector spans",
          "[live][telemetry]") {
  using mmltk::backend::ml::runtime::DetectorExecution;
  constexpr auto ms = 1'000'000ULL;
  constexpr auto boundary = performance::kTimingPeriodNs;
  performance::TimedMeasurement window;
  window.observe(100 * ms, 101 * ms, boundary - 1);
  window.observe(100 * ms, 103 * ms, boundary - 2);
  window.observe(100 * ms, 100 * ms, boundary);
  CHECK(window.snapshot(boundary).samples == 2);
  CHECK(window.snapshot(boundary).average_ms == 2);
  CHECK(window.snapshot(2 * boundary).samples == 1);
  CHECK(window.snapshot(2 * boundary).average_ms == 0);
  CHECK(window.snapshot(3 * boundary).samples == 0);
  CHECK(window.snapshot(3 * boundary).latest_ms == 0);
  // A detector or compositor timestamp before the boundary can settle after it.
  performance::TimedMeasurement late;
  CHECK(late.snapshot(boundary).samples == 0);
  late.observe(boundary - 3 * ms, boundary - ms, boundary + ms);
  CHECK(late.snapshot(boundary).samples == 0);
  CHECK(late.snapshot(2 * boundary).samples == 1);
  CHECK(late.snapshot(2 * boundary).average_ms == 2);
  CHECK(late.snapshot(3 * boundary).samples == 0);
  window.observe(0, 1, 3 * boundary);
  CHECK(window.snapshot(4 * boundary).samples == 0);
  LivePerformanceTracker tracker;
  for (unsigned i = 1; i <= 3; ++i)
    tracker.available({4, i, i * ms});
  tracker.available({4, 3, 9 * ms});
  DetectorExecution all{};
  REQUIRE(all.include({8 * ms, 12 * ms}));
  REQUIRE(all.include({7 * ms, 10 * ms}));
  CHECK_FALSE(all.include({}));
  CHECK_FALSE(all.include({11 * ms, 9 * ms}));
  tracker.detector({4, 3, 3 * ms}, all);
  auto current = tracker.snapshot().timing;
  CHECK(current.between.latest_ms == 1);
  CHECK(current.mean_interval_ms == 1);
  CHECK(current.before.latest_ms == 4);
  CHECK(current.detector.latest_ms == 5);
  CHECK(current.source_to_detector.latest_ms == 9);
  CHECK_FALSE(current.before.latest_estimated);
  CHECK_FALSE(current.detector.latest_estimated);
  CHECK_FALSE(current.source_to_detector.latest_estimated);
  tracker.available({5, 1, 14 * ms});
  CHECK_FALSE(tracker.snapshot().timing.between.latest_ms.has_value());
  CHECK_FALSE(tracker.snapshot().timing.detector.latest_ms.has_value());
  const auto forward = DetectorExecution::Correlate(20 * ms, 23 * ms, 24 * ms, 26 * ms);
  tracker.detector({5, 1, 14 * ms}, forward);
  auto projected = tracker.snapshot();
  auto& timing = projected.timing;
  CHECK(timing.before.latest_ms == 8);
  CHECK(timing.before.latest_estimated);
  CHECK(timing.detector.latest_ms == 3);
  CHECK_FALSE(timing.detector.latest_estimated);
  CHECK(timing.source_to_detector.latest_ms == 11);
  CHECK(timing.source_to_detector.latest_estimated);
  performance::DisplayTiming display;
  timing.window_end_ns = boundary;
  display.committed({{5, 1, 14 * ms}, 1, 30 * ms, 7}, {forward.end_ns, forward.end_estimated()});
  REQUIRE(display.presented(
      timing, {5, 1, 33 * ms, LivePresentationStatus::Presented, 0, 1, 0, 0, 1}, 34 * ms));
  display.merge(projected);
  CHECK(timing.post.latest_ms == 5);
  CHECK(timing.post.latest_estimated);
  CHECK(timing.source_to_product.latest_ms == 16);
  CHECK_FALSE(timing.source_to_product.latest_estimated);
  CHECK(timing.screen.latest_ms == 3);
  CHECK_FALSE(timing.screen.latest_estimated);
  CHECK_FALSE(timing.source_to_display.latest_estimated);
  timing.newest_ordinal = 2;
  display.committed({{5, 2, 35 * ms}, 2, 40 * ms, 7}, {39 * ms, false});
  REQUIRE(display.presented(
      timing, {5, 2, 42 * ms, LivePresentationStatus::Estimated, 0, 2, 0, 0, 1}, 44 * ms));
  display.merge(projected);
  CHECK(timing.post.latest_ms == 1);
  CHECK_FALSE(timing.post.latest_estimated);
  CHECK(timing.post.samples == 2);
  CHECK(timing.post.average_ms == 3);
  CHECK(timing.post.average_estimated);
  CHECK(timing.screen.latest_estimated);
  CHECK(timing.source_to_display.latest_estimated);
  CHECK_FALSE(timing.source_to_product.average_estimated);
  display.reset_processing();
  display.committed({{5, 3, 50 * ms}, 3, 55 * ms, 7});
  display.merge(projected);
  CHECK_FALSE(timing.post.latest_ms.has_value());
  CHECK(timing.post.samples == 0);
  CHECK(timing.source_to_product.latest_ms == 5);
}

TEST_CASE(
    "Settled RF-DETR treatment preserves transient changes and confirmed or estimated analyzed "
    "ages",
    "[live][telemetry]") {
  using Analysis = performance::AnalysisMeasurement;
  using D = performance::AnalysisDuration;
  runtime::AnalysisRankingWork work{.operation = "StableSort",
                                    .provider = "1234567890123456789012345678901",
                                    .input_scalar = "Half",
                                    .score_scalar = "BFloat16",
                                    .input_resolution = 384,
                                    .scores = {3, {1, 300, 91}},
                                    .selected_per_row = 17,
                                    .ordered_per_row = 27300,
                                    .key_storage_bytes = 1ULL << 33,
                                    .eager_key_bytes = 1ULL << 34,
                                    .captured_key_bytes = 1ULL << 35};
  Analysis::Crop crop{};
  const auto report = [](const auto& receipt) {
    nlohmann::json values = nlohmann::json::object();
    runtime::visit_analysis_ranking(receipt,
                                    [&](auto key, const auto& value) { values[key] = value; });
    return values;
  };
  for (unsigned head = 0; head < 5; ++head) {
    work.masks = head == 0;
    work.keypoints = head == 1;
    work.proposals = head == 2;
    work.admitted_masks = head == 3;
    work.admitted_keypoints = head == 4;
    REQUIRE(crop.record_ranking(work));
    const nlohmann::json expected{{"operation", "StableSort"},
                                  {"provider", "1234567890123456789012345678901"},
                                  {"input_scalar", "Half"},
                                  {"score_scalar", "BFloat16"},
                                  {"precision", nullptr},
                                  {"input_resolution", 384},
                                  {"scores", {1, 300, 91}},
                                  {"selected", 17},
                                  {"ordered", 27300},
                                  {"key_bytes", 8589934592ULL},
                                  {"eager_key_bytes", 17179869184ULL},
                                  {"captured_key_bytes", 34359738368ULL},
                                  {"masks", head == 0},
                                  {"keypoints", head == 1},
                                  {"proposals", head == 2},
                                  {"admitted_masks", head == 3},
                                  {"admitted_keypoints", head == 4}};
    CHECK(report(work) == expected);
    CHECK(report(crop) == expected);
  }
  CHECK(crop.provider.data() != work.provider.data());
  CHECK(crop.provider.back() == '\0');
  work.precision = "Float16";
  work.provider = "12345678901234567890123456789012";
  CHECK_FALSE(crop.record_ranking(work));
  CHECK(report(crop).at("provider") == "");
  CHECK(report(crop).at("input_scalar") == "");
  CHECK(report(crop).at("precision") == "Float16");
  CHECK(crop.captured_key_bytes == (1ULL << 35));
  work.provider = "weights";
  work.precision = "12345678901234567890123456789012";
  CHECK_FALSE(crop.record_ranking(work));
  CHECK(report(crop).at("precision").is_null());
  work.precision = {};
  work.scores = {4, {1, 2, 3, 4}};
  CHECK_FALSE(crop.record_ranking(work));
  CHECK(crop.scores == std::array<std::uint32_t, 3>{1, 2, 3});
  CHECK(work.scores.rank == 4);
  work.scores.rank = 3;
  work.input_resolution = 0;
  CHECK_FALSE(crop.record_ranking(work));
  auto owned_window = std::make_unique<Analysis::Window>();
  auto& w = *owned_window;
  Analysis::Treatment t{.model = 8, .installation = 6, .count = 1};
  w.observe(t, {4, 1, 10}, 14, 15, true);
  auto changed = t;
  changed.crops[0].source.x = 2;
  w.observe(changed, {4, 2, 15}, 20, 21, true);
  w.observe(t, {4, 3, 20}, 0, 29, false);
  CHECK(w.provider_frames == 3);
  CHECK(w.mismatched_frames == 1);
  CHECK(w.incomplete_frames == 1);
  w.presented({{4, 1, 10}, 8, 14}, 5, 20, 29, false);
  w.presented({{4, 2, 15}, 8, 20}, 0, 25, 32, true);
  w.presented({{4, 3, 20}, 9, 25}, 36, 35, 41, false);
  performance::MetricValues<D, std::vector<std::uint64_t>> ages;
  REQUIRE(w.commit_count == 3);
  for (const auto& row : std::span(w.commits).first(w.commit_count))
    row.visit_ages([&](D metric, auto age) { ages[metric].push_back(age); });
  CHECK(ages[D::arrival_to_analyzed_commit] == std::vector<std::uint64_t>{19, 21});
  CHECK(ages[D::source_timestamp_to_analyzed_commit] == std::vector<std::uint64_t>{24});
  CHECK(ages[D::estimated_arrival_to_analyzed_commit] == std::vector<std::uint64_t>{17});
  CHECK(ages[D::estimated_source_timestamp_to_analyzed_commit].empty());
  CHECK(w.display_changes == 1);
}

TEST_CASE(
    "TTD backlog follows confirmed source identity through holds, drops, catch-up and replacement",
    "[live][telemetry]") {
  constexpr auto ms = 1'000'000ULL;
  LivePerformance facts;
  auto& timing = facts.timing;
  timing.source_session = 8;
  timing.newest_ordinal = 1;
  timing.window_end_ns = performance::kTimingPeriodNs;
  performance::DisplayTiming display;
  const auto commit = [&](std::uint64_t ordinal, std::uint64_t revision, std::uint64_t at) {
    display.committed({{8, ordinal, at * ms}, revision, (at + 4) * ms}, {(at + 2) * ms, false});
  };
  const auto receipt = [&](std::uint64_t revision, std::uint64_t at,
                           LivePresentationStatus status) {
    const auto changed = display.presented(
        timing, {8, revision, at * ms, status, 1, revision, 99 * ms, 100 * ms, 1}, 100 * ms);
    display.merge(facts);
    return changed;
  };
  {  // Raw outputs do not consume an earlier initial detector result.
    performance::DisplayTiming raw;
    raw.committed({{8, 3, 3 * ms}, 15, 5 * ms});
    raw.committed({{8, 4, 4 * ms}, 16, 6 * ms});
    raw.committed({{8, 3, 3 * ms}, 17, 9 * ms}, {7 * ms, false});
    raw.committed({{8, 3, 3 * ms}, 18, 12 * ms});
    raw.merge(facts);
    CHECK(timing.post.samples == 1);
    CHECK(timing.post.average_ms == 2);
    CHECK(timing.source_to_product.samples == 2);
    // An initial analyzed product can arrive behind a newer analyzed source as well.
    raw.committed({{8, 5, 6 * ms}, 19, 14 * ms, 4}, {13 * ms, false});
    raw.committed({{8, 2, 2 * ms}, 20, 19 * ms, 4}, {15 * ms, false});
    raw.merge(facts);
    CHECK(timing.source_to_product.samples == 4);
    CHECK(timing.source_to_product.latest_ms == 17);
    CHECK(timing.post.samples == 3);
    CHECK(timing.post.latest_ms == 4);
    CHECK(timing.screen.samples == 0);
  }
  commit(1, 21, 1);
  display.merge(facts);
  CHECK_FALSE(timing.display_frames_behind);
  REQUIRE(receipt(21, 6, LivePresentationStatus::Presented));
  CHECK(timing.display_frames_behind == 0);
  CHECK(timing.screen.latest_ms == 1);
  CHECK(timing.source_to_display.latest_ms == 5);
  timing.newest_ordinal = 2;
  display.merge(facts);
  CHECK(timing.display_frames_behind == 1);
  timing.newest_ordinal = 5;
  display.merge(facts);
  CHECK(timing.display_frames_behind == 4);
  commit(1, 22, 1);
  CHECK_FALSE(receipt(22, 30, LivePresentationStatus::Presented));
  CHECK(timing.screen.samples == 1);
  CHECK(timing.source_to_product.samples == 1);
  commit(5, 23, 35);
  REQUIRE(receipt(23, 41, LivePresentationStatus::Estimated));
  CHECK(timing.display_frames_behind == 0);
  CHECK(timing.screen.average_estimated);
  CHECK(timing.screen.latest_estimated);
  CHECK(timing.screen.samples == 2);
  CHECK_FALSE(display.presented(
      timing, {9, 23, 44 * ms, LivePresentationStatus::Presented, 1, 23, 44 * ms, 45 * ms, 1},
      100 * ms));
  CHECK_FALSE(receipt(21, 0, LivePresentationStatus::Discarded));
  REQUIRE(receipt(23, 0, LivePresentationStatus::Hidden));
  CHECK_FALSE(timing.display_frames_behind);
  display = {};
  timing.source_session = 9;
  timing.newest_ordinal = 1;
  display.merge(facts);
  CHECK_FALSE(timing.display_frames_behind);
  CHECK_FALSE(timing.screen.latest_ms);
  display.committed({{9, 1, 40 * ms}, 1, 42 * ms});
  REQUIRE(display.presented(
      timing, {9, 1, 43 * ms, LivePresentationStatus::Presented, 2, 1, 43 * ms, 44 * ms, 1},
      45 * ms));
  display.merge(facts);
  CHECK(timing.source_to_product.samples == 1);
  CHECK(timing.post.samples == 0);
  CHECK(timing.screen.samples == 1);
  CHECK(timing.source_to_display.latest_ms == 3);
  CHECK(timing.display_frames_behind == 0);
}

TEST_CASE("TTD preserves delayed distinct sources, physical display order and surface lifetime",
          "[live][telemetry]") {
  constexpr auto ms = 1'000'000ULL;
  constexpr auto period = performance::kTimingPeriodNs;
  LivePerformance facts;
  facts.timing.source_session = 3;
  facts.timing.newest_ordinal = 9;
  facts.timing.window_end_ns = period;
  performance::DisplayTiming display;
  std::uint64_t interval = 0;
  const auto receive = [&](unsigned rev, unsigned texture, unsigned stamp_ms,
                           LivePresentationStatus status, unsigned surface = 1) {
    const auto stamp_ns = stamp_ms ? interval + stamp_ms * ms : 0;
    const auto changed = display.presented(
        facts.timing,
        {3, rev, stamp_ns, status, 2, texture, interval + 90 * ms, interval + 91 * ms, surface},
        interval + 100 * ms);
    display.merge(facts);
    return changed;
  };
  SECTION("Physical forwards retain their earliest displayed product") {
    if (!test_support::in_measurement_child()) {
      for (const bool enabled : {false, true}) {
        const auto child = test_support::run_measurement_child(
            "TTD preserves delayed distinct sources*",
            "Physical forwards retain their earliest displayed product", enabled);
        INFO(child.output_text);
        REQUIRE(child.exit_code == 0);
      }
    } else {
      using Status = LivePresentationStatus;
      using Counter = performance::CounterMetric;
      const auto* path = std::getenv("MMLTK_LIVE_MEASUREMENT");
      auto* probe = performance::LiveMeasurement::configured();
      REQUIRE(bool(probe) == bool(path && *path));
      auto* analysis = performance::AnalysisMeasurement::configured();
      REQUIRE(bool(analysis) == bool(probe));
      const capture::SourceArrival source{3, 9, ms};
      display.committed({source, 1, 3 * ms});
      REQUIRE(
          receive(1, 1, 4, Status::Presented));  // preview establishes the v2 first screen sample
      display.committed({source, 2, 8 * ms, 4, ms}, {6 * ms, false});
      REQUIRE(receive(2, 2, 0, Status::Discarded));
      display.committed({source, 3, 12 * ms, 4, 0}, {6 * ms, false},
                        false);  // selected recomposition, first actual presentation
      REQUIRE(receive(3, 3, 25, Status::Estimated));
      CHECK_FALSE(receive(3, 4, 27, Status::Estimated));
      if (probe)
        probe->selected = 0;  // delayed callbacks still belong to the published physical window
      display.committed({source, 4, 13 * ms, 4, 2 * ms}, {6 * ms, false}, false);
      CHECK_FALSE(receive(
          4, 2, 14,
          Status::
              Presented));  // earlier physical presentation replaces quality and clocks together
      display.committed({source, 5, 30 * ms, 4, 0}, {28 * ms, false});
      REQUIRE(receive(5, 5, 34, Status::Presented));
      display.committed({source, 6, 42 * ms, 4, 44 * ms}, {40 * ms, false});
      CHECK_FALSE(receive(6, 6, 45, Status::Presented));
      CHECK_FALSE(
          receive(6, 7, 44,
                  Status::Estimated));  // same forward, earlier estimate behind the displayed image
      display.committed({source, 7, 50 * ms, 4, ms}, {51 * ms, false});
      CHECK_FALSE(receive(7, 8, 56, Status::Presented));
      CHECK(facts.timing.post.samples == 1);
      CHECK(facts.timing.screen.samples == 1);
      CHECK(facts.timing.displayed_model_generation == 0);
      if (analysis) {
        const auto& w = analysis->windows.front();
        REQUIRE(analysis->coverage == performance::AnalysisCoverage::distinct_forward);
        REQUIRE(w.commit_count == 3);
        const auto& first = w.commits[0];
        CHECK(first.frame.arrival == source);
        CHECK(first.frame.detector_end == 6 * ms);
        CHECK(first.product == 13 * ms);
        CHECK(first.produced == 2 * ms);
        CHECK(first.stamp == 14 * ms);
        CHECK_FALSE(first.estimated);
        CHECK(w.commits[1].produced == 0);
        CHECK(w.commits[2].estimated);
        CHECK(w.commits[2].produced > w.commits[2].product);
        CHECK(probe->windows[0].counters[Counter::presented_analyzed_products] == 0);
        CHECK(probe->windows[0].counters[Counter::estimated_analyzed_products] == 0);
      }
      REQUIRE(receive(2, 2, 18,
                      Status::Estimated));  // old flagged revision keeps its independent v2 proof
      CHECK(facts.timing.displayed_model_generation == 4);
      if (probe)
        CHECK(probe->windows[0].counters[Counter::estimated_analyzed_products] == 1);
      display.reset_processing();
      CHECK_FALSE(receive(2, 3, 19, Status::Estimated));
      REQUIRE(receive(7, 9, 49, Status::Presented));  // invalid physical clock is loss
      CHECK(facts.timing.screen_window_incomplete);
      if (analysis) {
        CHECK(probe->windows[0].counters[Counter::invalid_display_clocks] == 1);
        CHECK(probe->windows[0].counters[Counter::overlapping_loss_reports] == 1);
        CHECK(analysis->windows[0].commit_count == 3);
      }
      // Fill the remaining table through real, matched revision slots. A redraw at capacity still fits.
      constexpr auto capacity = performance::AnalysisMeasurement::Window::capacity;
      for (unsigned ordinal = 10; ordinal < 10 + capacity - 3; ++ordinal) {
        display.committed({{3, ordinal, ms}, ordinal, 2 * ms, 4, ms}, {2 * ms, false});
        REQUIRE(receive(ordinal, ordinal, 70, Status::Presented));
      }
      const auto last = static_cast<unsigned>(10 + capacity - 4);
      CHECK_FALSE(receive(last, last, 71, Status::Presented));
      if (analysis)
        CHECK(analysis->windows[0].commit_count == capacity);
      display.committed({{3, last + 1, ms}, last + 1, 2 * ms, 4, ms}, {2 * ms, false});
      REQUIRE(receive(last + 1, last + 1, 72, Status::Presented));
      CHECK_FALSE(receive(last, last, 69, Status::Estimated));
      if (analysis) {
        CHECK(analysis->windows[0].commit_count == capacity + 1);
        CHECK(analysis->windows[0].commits.back().stamp == 69 * ms);
        CHECK(analysis->windows[0].commits.back().estimated);
      }
    }
  }
  SECTION(
      "Distinct late receipts, physical ordering, peer retirement and product revision expiry") {
    display.committed({{3, 8, ms}, 1, 3 * ms});
    display.committed({{3, 9, 2 * ms}, 2, 4 * ms});
    display.committed({{3, 7, ms}, 3, 6 * ms, 4}, {5 * ms, false});
    REQUIRE(receive(3, 43, 0, LivePresentationStatus::Discarded));
    REQUIRE(receive(2, 42, 8, LivePresentationStatus::Presented));
    CHECK(facts.timing.display_frames_behind == 0);
    REQUIRE(receive(1, 41, 7, LivePresentationStatus::Estimated));
    CHECK(facts.timing.screen.samples == 2);
    CHECK(facts.timing.display_frames_behind == 0);
    REQUIRE(receive(3, 44, 11, LivePresentationStatus::Presented));
    CHECK(facts.timing.display_frames_behind == 2);
    CHECK(facts.timing.displayed_model_generation == 4);
    REQUIRE(receive(3, 0, 0, LivePresentationStatus::Hidden, 2));
    CHECK_FALSE(facts.timing.display_frames_behind);
    CHECK_FALSE(receive(3, 45, 18, LivePresentationStatus::Presented));
    REQUIRE(receive(3, 46, 19, LivePresentationStatus::Presented, 3));
    CHECK(facts.timing.screen.samples == 3);
    CHECK(facts.timing.display_frames_behind == 2);
    REQUIRE(display.retire_peer(20 * ms));
    display.merge(facts);
    CHECK_FALSE(facts.timing.display_frames_behind);
    CHECK(facts.timing.screen.samples == 3);
    CHECK_FALSE(receive(3, 47, 19, LivePresentationStatus::Presented, 1));
    REQUIRE(receive(3, 48, 21, LivePresentationStatus::Presented, 1));
    display.committed({{3, 9, 2 * ms}, 129, 22 * ms});
    REQUIRE(receive(1, 49, 23, LivePresentationStatus::Presented));
    CHECK_FALSE(facts.timing.display_frames_behind);
    CHECK(facts.timing.screen_window_incomplete);
  }
  SECTION(
      "Raw and analyzed receipts span intervals and preserve the displayed source across a "
      "processing reset") {
    const auto check_post_only_sample = [&](double elapsed_ms) {
      CHECK(facts.timing.source_to_product.samples == 0);
      CHECK(facts.timing.post.samples == 1);
      CHECK(facts.timing.post.latest_ms == elapsed_ms);
    };
    const capture::SourceArrival source{3, 8, ms};
    display.committed({source, 1, 3 * ms});
    REQUIRE(receive(1, 41, 6, LivePresentationStatus::Estimated));
    CHECK(facts.timing.source_to_product.samples == 1);
    CHECK(facts.timing.post.samples == 0);
    CHECK(facts.timing.screen.samples == 1);
    CHECK(facts.timing.displayed_model_generation == 0);
    interval += period;
    facts.timing.window_end_ns = interval + period;
    display.committed({source, 2, interval + 7 * ms, 4}, {interval + 5 * ms, false});
    REQUIRE(receive(2, 42, 8, LivePresentationStatus::Presented));
    check_post_only_sample(2);
    CHECK(facts.timing.screen.samples == 0);
    CHECK(facts.timing.source_to_display.samples == 0);
    CHECK(facts.timing.displayed_model_generation == 4);
    CHECK(facts.timing.display_frames_behind == 1);
    CHECK(facts.timing.screen.latest_ms == 3);
    CHECK(facts.timing.screen.latest_estimated);
    CHECK(facts.timing.source_to_display.latest_ms == 5);
    interval += period;
    facts.timing.window_end_ns = interval + period;
    facts.timing.newest_ordinal = 12;
    // Both a redraw of the analyzed revision and a newly committed held view retain the source.
    CHECK_FALSE(receive(2, 43, 4, LivePresentationStatus::Presented));
    display.committed({source, 3, interval + 5 * ms, 4});
    CHECK_FALSE(receive(3, 44, 6, LivePresentationStatus::Presented));
    CHECK(facts.timing.post.samples == 0);
    CHECK(facts.timing.source_to_product.samples == 0);
    CHECK(facts.timing.screen.samples == 0);
    CHECK(facts.timing.displayed_model_generation == 0);
    CHECK(facts.timing.display_frames_behind == 4);
    CHECK(facts.timing.screen.latest_ms == 3);
    CHECK(facts.timing.source_to_display.latest_ms == 5);
    display.reset_processing();
    display.merge(facts);
    CHECK(facts.timing.display_frames_behind == 4);
    CHECK_FALSE(facts.timing.source_to_product.latest_ms);
    CHECK_FALSE(facts.timing.post.latest_ms);
    CHECK_FALSE(facts.timing.screen.latest_ms);
    CHECK_FALSE(facts.timing.source_to_display.latest_ms);
    CHECK_FALSE(receive(2, 45, 7, LivePresentationStatus::Presented));
    CHECK(facts.timing.screen.samples == 0);
    CHECK(facts.timing.displayed_model_generation == 0);
    // A new processing result for the same capture source can supply D1 and S again.
    display.committed({source, 4, interval + 9 * ms, 5}, {interval + 5 * ms, false});
    REQUIRE(receive(4, 46, 13, LivePresentationStatus::Presented));
    check_post_only_sample(4);
    CHECK(facts.timing.screen.samples == 1);
    CHECK(facts.timing.screen.latest_ms == 4);
    CHECK_FALSE(facts.timing.screen.latest_estimated);
    CHECK(facts.timing.source_to_display.latest_ms == interval / ms + 12);
    CHECK(facts.timing.displayed_model_generation == 5);
    CHECK(facts.timing.display_frames_behind == 4);
    receive(3, 47, 14, LivePresentationStatus::Presented);
    CHECK(facts.timing.screen.samples == 1);
    CHECK(facts.timing.display_frames_behind == 4);
    CHECK_FALSE(facts.timing.screen.latest_ms);
    CHECK_FALSE(facts.timing.source_to_display.latest_ms);
  }
  SECTION("An expired source slot cannot borrow its replacement's product or screen observations") {
    const capture::SourceArrival older{3, 8, ms}, newer{3, 136, 10 * ms};
    display.committed({older, 1, 3 * ms});
    REQUIRE(receive(1, 41, 5, LivePresentationStatus::Presented));
    facts.timing.newest_ordinal = newer.ordinal;
    display.committed({newer, 2, 14 * ms, 5}, {12 * ms, false});
    display.merge(facts);
    CHECK(facts.timing.display_frames_behind == 128);
    CHECK(facts.timing.screen.latest_ms == 2);
    // The older source now has neither a post sample nor a source slot for a new revision.
    display.committed({older, 3, 17 * ms, 4}, {15 * ms, false});
    REQUIRE(receive(2, 43, 21, LivePresentationStatus::Presented));
    CHECK(facts.timing.source_to_product.samples == 2);
    CHECK(facts.timing.post.samples == 1);
    CHECK(facts.timing.post.latest_ms == 2);
    CHECK(facts.timing.screen.samples == 2);
    CHECK(facts.timing.screen.latest_ms == 7);
    CHECK(facts.timing.source_to_display.latest_ms == 11);
    CHECK(facts.timing.displayed_model_generation == 5);
    REQUIRE(receive(3, 42, 19, LivePresentationStatus::Presented));
    CHECK(facts.timing.screen_window_incomplete);
    CHECK(facts.timing.display_frames_behind == 0);
    CHECK(facts.timing.screen.latest_ms == 7);
    REQUIRE(receive(1, 44, 24, LivePresentationStatus::Presented));
    CHECK(facts.timing.presentation == LivePresentationStatus::Lost);
    CHECK_FALSE(facts.timing.display_frames_behind);
    CHECK_FALSE(facts.timing.screen.latest_ms);
    CHECK_FALSE(facts.timing.source_to_display.latest_ms);
  }
  SECTION("Only ordered endpoints can consume a source observation") {
    const capture::SourceArrival source{3, 9, 8 * ms};
    display.committed({source, 1, 7 * ms, 5}, {6 * ms, false});
    display.committed({source, 2, 10 * ms, 5}, {7 * ms, false});
    display.committed({source, 3, 11 * ms, 5}, {12 * ms, false});
    display.merge(facts);
    CHECK(facts.timing.source_to_product.samples == 1);
    CHECK(facts.timing.source_to_product.latest_ms == 2);
    CHECK(facts.timing.post.samples == 0);
    display.committed({source, 4, 14 * ms, 5}, {14 * ms, false});
    REQUIRE(receive(4, 45, 14, LivePresentationStatus::Presented));
    CHECK(facts.timing.post.samples == 1);
    CHECK(facts.timing.post.latest_ms == 0);
    CHECK(facts.timing.screen.samples == 1);
    CHECK(facts.timing.source_to_display.latest_ms == 6);
    REQUIRE(receive(1, 46, 15, LivePresentationStatus::Presented));
    CHECK(facts.timing.presentation == LivePresentationStatus::Lost);
    CHECK_FALSE(facts.timing.source_to_display.latest_ms);
  }
}

TEST_CASE(
    "Wayland presentation timestamps retain their clock quality and reject ambiguous conversion",
    "[live][telemetry]") {
  using mozilla::widget::WorkspacePresentationTimestamp;
  constexpr std::uint64_t ms = 1'000'000;
  std::array<timespec, 3> reads{{{102, 20'000'000}, {100, 30'000'000}, {102, 20'002'000}}};
  std::size_t calls = 0;
  int failed = -1;
  const auto read = [&](clockid_t clock, timespec* result) {
    REQUIRE(calls < reads.size());
    CHECK(clock == (calls == 1 ? CLOCK_MONOTONIC_RAW : CLOCK_MONOTONIC));
    *result = reads[calls];
    return static_cast<int>(calls++) == failed ? -1 : 0;
  };
  SECTION("The capture clock preserves the exact compositor timestamp without extra reads") {
    const auto time = WorkspacePresentationTimestamp(CLOCK_MONOTONIC, 100, 10'000'000, read);
    REQUIRE(time);
    CHECK(time->ns == 100'010 * ms);
    CHECK_FALSE(time->estimated);
    CHECK(calls == 0);
  }
  SECTION("RAW presentation age is translated by a bounded paired observation") {
    const auto time = WorkspacePresentationTimestamp(CLOCK_MONOTONIC_RAW, 100, 10'000'000, read);
    REQUIRE(time);
    CHECK(time->ns == 102'000 * ms + 1000);
    CHECK(time->estimated);
    CHECK(calls == 3);
  }
  SECTION("Failed, reversed, delayed and invalid clock observations remain unavailable") {
    const auto defect = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
    if (defect < 3)
      failed = defect;
    if (defect == 3)
      reads[2].tv_sec = 101;
    if (defect == 4)
      reads[2].tv_nsec = 22'000'000;
    if (defect == 5)
      reads[1].tv_nsec = 1'000'000'000;
    if (defect == 6)
      reads[1].tv_sec = -1;
    if (defect == 7)
      reads[0].tv_sec = std::numeric_limits<time_t>::max();
    CHECK_FALSE(WorkspacePresentationTimestamp(CLOCK_MONOTONIC_RAW, 100, 10'000'000, read));
  }
  SECTION("An unobserved future timestamp cannot establish display proof") {
    CHECK_FALSE(WorkspacePresentationTimestamp(CLOCK_MONOTONIC_RAW, 101, 0, read));
  }
  SECTION("An age larger than the capture epoch cannot wrap around") {
    reads[1].tv_sec = 1000;
    CHECK_FALSE(WorkspacePresentationTimestamp(CLOCK_MONOTONIC_RAW, 100, 0, read));
  }
  SECTION("Unknown clocks and malformed protocol timestamps stay unavailable") {
    CHECK_FALSE(WorkspacePresentationTimestamp(CLOCK_REALTIME, 100, 0, read));
    CHECK_FALSE(WorkspacePresentationTimestamp(CLOCK_MONOTONIC, 100, 1'000'000'000, read));
    CHECK_FALSE(WorkspacePresentationTimestamp(CLOCK_MONOTONIC,
                                               std::numeric_limits<std::uint64_t>::max(), 0, read));
    CHECK(calls == 0);
  }
}

TEST_CASE(
    "Coalesced canvas candidates preserve measured presentation until an actual receipt loses its "
    "key",
    "[live][telemetry]") {
  using Frames = mozilla::webgpu::WorkspacePresentationFrames;
  constexpr std::uint64_t ms = 1'000'000;
  Frames frames;
  LivePerformance facts;
  auto& timing = facts.timing;
  timing.source_session = 4;
  timing.newest_ordinal = 1;
  timing.window_end_ns = performance::kTimingPeriodNs;
  performance::DisplayTiming display;
  display.committed({{4, 1, ms}, 8, 2 * ms, 3}, {ms, false});
  const auto physical = [&](std::uint64_t texture, std::uint64_t stamp) {
    const auto observation = frames.Observe(texture, stamp);
    REQUIRE(observation);
    const auto& frame = observation->frame;
    const auto status =
        observation->expired ? LivePresentationStatus::Lost : LivePresentationStatus::Presented;
    display.presented(timing,
                      {frame.session, frame.revision, stamp, status, frame.peer, frame.texture,
                       5 * ms, 6 * ms, frame.surface, frame.publication},
                      7 * ms);
    CHECK(frame.publication == (observation->expired ? 0U : texture + 1000U));
    display.merge(facts);
  };
  frames.Remember({1, 4, 8, 2, 1, 1001});
  physical(1, 3 * ms);
  CHECK(timing.display_frames_behind == 0);
  CHECK_FALSE(frames.Observe(1, 3 * ms));
  // Only the selected wrapper reaches Wayland. More than one table of ready
  // candidates can coalesce without producing a physical observation.
  for (std::uint64_t id = 2; id <= 140; ++id)
    frames.Remember({id, 4, 8, 2, 1, id + 1000});
  physical(140, 4 * ms);
  CHECK(timing.screen.samples == 1);
  CHECK_FALSE(timing.screen_window_incomplete);
  SECTION("Reattaching a retained DMA-BUF preserves its exact workspace texture") {
    using Texture = mozilla::layers::WorkspacePresentationTexture;
    constexpr Texture selected{42, 140};
    Texture retained;
    REQUIRE_FALSE(retained.AssociateExternalBuffer(true, selected));
    REQUIRE_FALSE(retained.AssociateExternalBuffer(false, selected));
    REQUIRE(retained == selected);
    // Reattaching the retained surface reports a new physical time for the
    // same canvas frame, without adding another source sample.
    physical(retained.mTextureId, 5 * ms);
    CHECK_FALSE(frames.Observe(selected.mTextureId, 5 * ms));
    CHECK(timing.screen.samples == 1);
    CHECK(timing.display_frames_behind == 0);
    constexpr Texture other_process{73, selected.mTextureId};
    SECTION("The same texture number in a different process is unmatched") {
      REQUIRE(retained.AssociateExternalBuffer(false, other_process) == other_process);
    }
    SECTION("A different texture number in the same process is unmatched") {
      constexpr Texture other_texture{selected.mProcessId, 141};
      REQUIRE(retained.AssociateExternalBuffer(false, other_texture) == other_texture);
    }
    SECTION("An unmarked wrapper clears the retained association") {
      REQUIRE_FALSE(retained.AssociateExternalBuffer(false, {}));
    }
    CHECK(retained == Texture{});
    CHECK_FALSE(frames.Observe(retained.mTextureId, 6 * ms));
    REQUIRE(retained.AssociateExternalBuffer(false, selected) == selected);
    CHECK(retained == Texture{});
    REQUIRE_FALSE(retained.AssociateExternalBuffer(true, other_process));
    CHECK(retained == other_process);
  }
  SECTION("Candidate-only teardown retires current proof while keeping history") {
    frames.Remember({141, 4, 8, 2, 1});
    const auto retired = frames.Retire();
    REQUIRE(retired.texture == 141);
    REQUIRE(display.presented(timing,
                              {retired.session, retired.revision, 0, LivePresentationStatus::Hidden,
                               retired.peer, retired.texture, 7 * ms, 7 * ms, retired.surface},
                              7 * ms));
    display.merge(facts);
    CHECK_FALSE(timing.display_frames_behind);
    CHECK_FALSE(timing.screen_window_incomplete);
    CHECK(timing.screen.samples == 1);
    CHECK_FALSE(frames.Observe(140, 4 * ms));
  }
  SECTION("A later physical result for an expired active key is measured loss") {
    physical(2, 3 * ms);
    CHECK(timing.screen_window_incomplete);
    CHECK(timing.screen.samples == 0);
    CHECK(timing.display_frames_behind == 0);
    physical(3, 5 * ms);
    CHECK_FALSE(timing.display_frames_behind);  // A newer physical time now has unknown content.
    physical(140, 6 * ms);
    CHECK(timing.display_frames_behind == 0);
    CHECK(timing.screen_window_incomplete);
  }
}

TEST_CASE(
    "Presentation loss covers each overlapping two-second interval while native and current "
    "measurements recover independently",
    "[live][telemetry]") {
  constexpr auto period = performance::kTimingPeriodNs;
  LivePerformance facts;
  auto& timing = facts.timing;
  timing.source_session = 6;
  timing.newest_ordinal = 4;
  performance::DisplayTiming display;
  const auto seen = [&](std::uint64_t id, std::uint64_t now) {
    display.committed({{6, id, now - 7}, id, now - 2, 5}, {now - 3, false});
    REQUIRE(display.presented(
        timing, {6, id, now - 1, LivePresentationStatus::Presented, 3, id, now - 1, now, 1}, now));
  };
  const auto loss = [&](std::uint64_t first, std::uint64_t last, std::uint64_t now,
                        std::uint64_t texture) {
    REQUIRE(display.presented(
        timing, {6, texture, 0, LivePresentationStatus::Lost, 3, texture, first, last, 1}, now));
  };
  seen(1, period - 20);
  seen(2, period + 20);
  loss(period - 5, period + 3, period + 25, 2);
  timing.window_end_ns = period;
  display.merge(facts);
  CHECK(timing.screen_window_incomplete);
  CHECK(timing.screen.samples == 0);
  CHECK(timing.post.samples == 1);
  loss(period + 8, 2 * period + 2, 2 * period + 8, 2);
  seen(3, 2 * period + 20);
  timing.window_end_ns = 2 * period;
  display.merge(facts);
  CHECK(timing.screen_window_incomplete);
  CHECK(timing.display_frames_behind == 1);
  REQUIRE(timing.screen.latest_ms);
  CHECK(timing.source_to_product.samples == 1);
  timing.window_end_ns = 3 * period;
  display.merge(facts);
  CHECK(timing.screen_window_incomplete);
  CHECK(timing.screen.samples == 0);
  seen(4, 3 * period + 20);
  timing.window_end_ns = 4 * period;
  display.merge(facts);
  CHECK_FALSE(timing.screen_window_incomplete);
  CHECK(timing.display_frames_behind == 0);
  CHECK(timing.screen.samples == 1);
  CHECK(timing.displayed_model_generation == 5);
}

TEST_CASE("Live telemetry averages the last fifteen frames and separates consumer drops",
          "[live][telemetry]") {
  performance::CompletionWindow producer;
  LivePerformance facts;
  const auto observe = [&](std::uint64_t sequence, std::uint64_t age) {
    const auto completed = 1'000'000'000ULL + sequence * 8'000'000;
    producer.add(age ? completed - age : 0, completed);
    producer.merge_producer(facts);
  };
  producer.merge_producer(facts);
  CHECK(facts.producer_samples == 0);
  CHECK(facts.producer_fps == 0);
  observe(1, 5'000'000);
  CHECK(facts.producer_ms == 5);
  CHECK(facts.producer_fps == 0);
  observe(2, 0);
  CHECK(facts.producer_samples == 1);
  CHECK(facts.producer_fps == 125);
  for (std::uint64_t i = 3; i <= 20; ++i)
    observe(i, i * 1'000'000);
  CHECK(facts.producer_samples == 15);
  CHECK(facts.producer_ms == 13);
  CHECK(facts.producer_fps == 125);
  producer.add(UINT64_MAX, 1'168'000'000);
  producer.merge_producer(facts);
  CHECK(facts.producer_samples == 14);
  CHECK(facts.producer_ms == 13.5);
  CHECK(facts.producer_fps == 125);
  LivePerformanceTracker metrics;
  for (std::uint64_t i = 1; i <= 20; ++i) {
    metrics.captured(1, 1 + i * 400'000, 1 + i * 1'000'000);
    metrics.inferred(1 + i * 1'000'000, 1 + i * 3'000'000);
    metrics.detected(1, 1 + i * 3'000'000);
  }
  metrics.capture_dropped(3);
  metrics.ingress_dropped();
  metrics.model_dropped();
  const auto measured = metrics.snapshot();
  CHECK(measured.window_size == 15);
  CHECK(measured.capture_samples == 15);
  CHECK(measured.inference_samples == 15);
  CHECK(measured.total_samples == 15);
  CHECK(measured.capture_ms == 13.0);
  CHECK(measured.source_ms == 5.2);
  CHECK(measured.upload_ms == 7.8);
  CHECK(measured.inference_ms == 26.0);
  CHECK(measured.total_ms == 39.0);
  CHECK(measured.capture_fps == 1000.0);
  CHECK(measured.detection_fps == 1'000.0 / 3.0);
  CHECK(measured.capture_dropped == 3);
  CHECK(measured.ingress_dropped == 1);
  CHECK(measured.model_dropped == 1);
  metrics.captured(0, 50, 100);
  CHECK(metrics.snapshot().capture_samples == 14);
  CHECK(metrics.snapshot().capture_ms == 13.5);
  metrics.reset_model();
  CHECK(metrics.snapshot().inference_samples == 0);
  CHECK(metrics.snapshot().total_samples == 0);
  CHECK(metrics.snapshot().capture_samples == 14);
  CHECK(metrics.snapshot().detection_fps == 0.0);
  CHECK(metrics.snapshot().capture_fps == 1000.0);
  metrics.reset();
  CHECK(metrics.snapshot() == LivePerformance{});
  metrics.inferred(1, 5);
  CHECK(metrics.snapshot().inference_samples == 1);
  CHECK(metrics.snapshot().total_samples == 0);
  metrics.inferred(7, 10);
  metrics.detected(6, 12);
  CHECK(metrics.snapshot().inference_samples == 2);
  CHECK(metrics.snapshot().total_samples == 1);
  CHECK(metrics.snapshot().detection_fps == 0);
  metrics.reset();
  // An overlapping pipeline can finish one frame every 8 ms with 16 ms latency.
  // The fifteen-completion window must exclude the earlier, faster cadence.
  for (std::uint64_t i = 1; i <= 20; ++i) {
    const auto ready =
        1'000'000'000ULL + (i <= 5 ? i * 1'000'000 : 5'000'000 + (i - 5) * 8'000'000);
    metrics.captured(ready - 8'000'000, ready - 1'000'000, ready);
    metrics.inferred(ready, ready + 8'000'000);
    metrics.detected(ready - 8'000'000, ready + 8'000'000);
  }
  CHECK(metrics.snapshot().total_ms == 16.0);
  CHECK(metrics.snapshot().capture_fps == 125.0);
  CHECK(metrics.snapshot().detection_fps == 125.0);
  CHECK(metrics.snapshot().model_dropped == 0);
}

TEST_CASE("Camera prefers full-color BGR when both BGR and NV12 are available",
          "[live][cuda][cadence]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto cap = GENERATE(0U, 240U);
  test::ScopedTempDir directory("live-color-preference");
  test_support::LiveCaptureFixture camera(directory / "capture.fifo");
  std::atomic<std::uint32_t> accepted{};
  StartupOwner owner;
  auto config = owner.Configuration(&camera);
  config.capture.selection.clean_order =
      GENERATE(gpu::SourceChannels::Bgr, gpu::SourceChannels::Rgb);
  config.capture.rate_cap = {cap, 1};
  test_support::LiveCaptureIntercept intercept(
      camera, [&](auto forward, int, unsigned long operation, void* argument) noexcept {
        if (operation == VIDIOC_TRY_FMT &&
            static_cast<v4l2_format*>(argument)->fmt.pix.pixelformat == V4L2_PIX_FMT_NV12) {
          auto& format = static_cast<v4l2_format*>(argument)->fmt.pix;
          format.bytesperline = format.width;
          format.sizeimage = format.width * format.height * 3 / 2;
          return 0;
        }
        const int result = forward();
        if (result == 0 && operation == VIDIOC_S_FMT)
          accepted = static_cast<v4l2_format*>(argument)->fmt.pix.pixelformat;
        return result;
      });
  config.capture.device_api = intercept.api();
  LiveMediaDataPlane plane(config);
  test::TestNotification changed;
  const auto stop = start_scoped_plane(plane, &changed);
  REQUIRE(changed.Wait([&] { return !plane.capture_facts().pixel_format.empty(); }, 10s));
  CHECK(accepted == V4L2_PIX_FMT_BGR24);
  CHECK(plane.capture_facts().pixel_format == "BGR3");
}

struct CameraUserPointers final {
  struct Slot {
    unsigned long address{};
    unsigned length{};
  };

  std::array<Slot, 16> slots{};
  std::atomic_bool stable{true}, pinned{true};
  std::atomic_uint reused{};

  void Observe(const v4l2_buffer& buffer, bool check_length) {
    auto& slot = slots.at(buffer.index);
    if (slot.address) {
      if (slot.address != buffer.m.userptr || (check_length && slot.length != buffer.length))
        stable = false;
      ++reused;
      return;
    }
    slot = {buffer.m.userptr, buffer.length};
    cudaPointerAttributes attributes{};
    if (cudaPointerGetAttributes(&attributes, reinterpret_cast<void*>(slot.address)) !=
            cudaSuccess ||
        attributes.type != cudaMemoryTypeHost)
      pinned = false;
  }
};

TEST_CASE(
    "NV12 capture negotiates the fastest mode and reuses pinned USERPTRs through GPU conversion",
    "[live][cuda][cadence]") {
  MMLTK_SKIP_IF_NO_CUDA();
  enum class CpuSet {
    Available,
    Single,
    Siblings
  };
  const auto cpus = GENERATE(CpuSet::Available, CpuSet::Single, CpuSet::Siblings);
  CAPTURE(static_cast<int>(cpus));
  test::ScopedTempDir directory("live-nv12");
  test_support::LiveCaptureFixture camera(directory / "capture.fifo", 16, V4L2_PIX_FMT_NV12);

  struct Driver {
    std::atomic<bool> realtime{true};
    std::atomic<unsigned> returned{}, provider_calls{};
    std::atomic<capture::SourceRate> rate{};
    std::vector<int> core{}, ordinary{}, decision{};
    int node = -1;
    std::atomic_bool capture_policy{}, ingress_policy{}, model_policy{}, decision_policy{},
        compose_policy{};
    std::atomic_bool decision_seen{};
    common::system::ExecutionPolicySnapshot decision_state{};

    bool placed(bool critical, std::optional<std::size_t> index,
                bool tracking = false) const noexcept {
      try {
        const auto state = common::system::capture_execution_policy_snapshot();
        const auto& cpus = critical ? core : tracking ? decision : ordinary;
        const bool affinity = index ? state.affinity.size() == 1 &&
                                          state.affinity.front() == cpus[*index % cpus.size()]
                                    : std::ranges::is_permutation(state.affinity, cpus);
        return affinity && state.numa_node == node && state.nice_value <= -10 &&
               state.scheduler_policy == (critical ? SCHED_RR : SCHED_OTHER) &&
               state.scheduler_priority == (critical ? 10 : 0);
      } catch (...) {
        return false;
      }
    }
  } driver;

  CameraUserPointers pointers;
  StartupOwner owner;
  auto config = owner.Configuration(&camera);
  config.capture.selection.clean_order =
      GENERATE(gpu::SourceChannels::Bgr, gpu::SourceChannels::Rgb);
  const auto topology = common::system::NumaTopology::Capture();
  config.capture.execution = gpu::resolve_device_execution(0, topology);
  if (cpus != CpuSet::Available) {
    auto& eligible = config.capture.execution->placement.cpus;
    eligible = common::system::performance_core_cpus(topology, eligible);
    if (cpus == CpuSet::Single)
      eligible.resize(1);
    if (cpus == CpuSet::Siblings && eligible.size() == 1)
      SKIP("Selected GPU has no eligible capture-core sibling");
  }
  auto ordinary = config.capture.execution->placement;
  driver.core = common::system::performance_core_cpus(topology, ordinary.cpus);
  common::system::exclude_reserved_cpus(ordinary, driver.core);
  driver.decision = common::system::performance_core_cpus(topology, ordinary.cpus);
  common::system::exclude_reserved_cpus(ordinary, driver.decision);
  driver.ordinary = ordinary.cpus;
  driver.node = ordinary.numa_node;
  config.device_api = {&driver,
                       [](void* context, int* device) noexcept {
                         auto& d = *static_cast<Driver*>(context);
                         if (!d.ingress_policy || !d.compose_policy) {
                           char name[16]{};
                           if (::pthread_getname_np(::pthread_self(), name, sizeof(name)) == 0) {
                             if (std::string_view(name) == "live-ingress")
                               d.ingress_policy = d.placed(true, 1);
                             if (std::string_view(name) == "live-compose")
                               d.compose_policy = d.placed(false, 2);
                           }
                         }
                         return cudaGetDevice(device);
                       },
                       [](void*, int device) noexcept { return cudaSetDevice(device); }};
  test_support::LiveCaptureIntercept intercept(
      camera,
      [&](auto forward, int, unsigned long op, void* arg) noexcept {
        if (op == VIDIOC_S_PARM) {
          const auto interval = static_cast<v4l2_streamparm*>(arg)->parm.capture.timeperframe;
          driver.rate = capture::SourceRate::from(interval.denominator, interval.numerator);
        }
        if (op == VIDIOC_QBUF) {
          const auto& buffer = *static_cast<v4l2_buffer*>(arg);
          if (buffer.index >= pointers.slots.size()) {
            errno = EINVAL;
            return -1;
          }
          pointers.Observe(buffer, true);
          if (!driver.capture_policy)
            driver.capture_policy = driver.placed(true, 0);
          sched_param priority{};
          if (::sched_getscheduler(0) != SCHED_RR || ::sched_getparam(0, &priority) != 0 ||
              priority.sched_priority != 10)
            driver.realtime = false;
        }
        return forward();
      },
      [&](std::uint32_t) noexcept { ++driver.returned; });
  config.capture.device_api = intercept.api();
  config.detection_completed = [&](auto) {
    if (driver.decision_seen.load())
      return;
    driver.decision_state = common::system::capture_execution_policy_snapshot();
    driver.decision_policy = driver.placed(false, 0, true);
    driver.decision_seen.store(true);
  };
  CameraReadback readback;
  LiveMediaDataPlane plane(config);
  test::TestNotification changed;
  const auto stop = start_scoped_plane(plane, &changed);
  REQUIRE(plane.edit(CancelLiveCrop{}));
  camera.emit();
  LiveCompositeOutputLease held;
  REQUIRE(
      wait_for_output(plane, changed, &held, {}, [&](const auto&) { return pointers.reused > 0; }));
  CHECK(driver.rate.load() == capture::SourceRate{120, 1});
  CHECK(plane.capture_facts().cadence.source == capture::SourceRate{120, 1});
  CHECK(plane.capture_facts().cadence.negotiated == capture::SourceRate{120, 1});
  CHECK(plane.capture_facts().pixel_format == "NV12");
  CHECK(pointers.stable);
  CHECK(pointers.pinned);
  CHECK(driver.realtime);
  CHECK(driver.capture_policy);
  CHECK(driver.ingress_policy);
  CHECK(driver.compose_policy);
  CHECK(driver.returned == 0);
  const auto metrics = plane.model_state().performance;
  CHECK(metrics.capture_samples > 0);
  CHECK(metrics.capture_samples <= 15);
  CHECK(metrics.capture_ms > 0);
  const auto& pixels =
      readback.Read(plane, held.frame_revision().frame, "NV12 BGR conversion", 10s);
  for (std::size_t pixel = 0; pixel < pixels.size(); pixel += 3) {
    CHECK(pixels[pixel] <= 2);
    CHECK(pixels[pixel + 1] <= 2);
    CHECK(pixels[pixel + 2] >= 253);
  }
  std::move(held).Complete();
  // Continue the unrestricted placement case at the negotiated camera cadence.
  // An unbounded immediately requeued FIFO generates hundreds of thousands of
  // synthetic arrivals per second and expires inputs before analysis can start.
  std::exception_ptr source_failure;
  std::atomic_uint paced_frames{};
  std::jthread source;
  if (cpus == CpuSet::Available) {
    const auto rate = driver.rate.load();
    REQUIRE(rate == capture::SourceRate{120, 1});
    const auto period =
        std::chrono::nanoseconds{1'000'000'000LL * rate.denominator / rate.numerator};
    source =
        std::jthread([&camera, &source_failure, &paced_frames, period](std::stop_token finish) {
          try {
            std::mutex mutex;
            std::condition_variable_any wait;
            std::unique_lock lock(mutex);
            while (!finish.stop_requested()) {
              wait.wait_until(lock, finish, std::chrono::steady_clock::now() + period,
                              [] { return false; });
              if (!finish.stop_requested()) {
                camera.emit();
                ++paced_frames;
              }
            }
          } catch (...) {
            source_failure = std::current_exception();
          }
        });
  }
  plane.replace_provider(single_model([&](auto stream, std::stop_token) {
    // Provider construction inherits the entire analysis group so it can start library workers.
    driver.model_policy = driver.placed(false, std::nullopt);
    return std::make_shared<PlaneTestProvider>(
        stream.native_handle, PlaneInputs{.empty = true, .calls = &driver.provider_calls});
  }));
  const bool decided = changed.Wait(
      [&] {
        return driver.decision_seen.load() &&
               (cpus != CpuSet::Available || (paced_frames >= 2 && driver.provider_calls >= 2));
      },
      10s);
  INFO(plane.model_state().error);
  CAPTURE(driver.provider_calls.load(), static_cast<int>(plane.model_state().phase),
          plane.model_state().performance.model_dropped);
  REQUIRE(decided);
  CAPTURE(driver.decision, driver.decision_state.affinity, driver.decision_state.numa_node,
          driver.decision_state.nice_value, driver.decision_state.scheduler_policy,
          driver.decision_state.scheduler_priority);
  CHECK(driver.decision_policy);
  CHECK(driver.model_policy);
  source.request_stop();
  if (source.joinable())
    source.join();
  if (source_failure)
    std::rethrow_exception(source_failure);
  REQUIRE(plane.stop().ok());
  CHECK(driver.returned == config.capture.v4l2_buffer_count);
}

TEST_CASE("Camera upload credits retire independently of conversion and retained BGR readers",
          "[live][camera][cuda][ingress]") {
  static_assert(capture::maximum_host_reads(0U) == 0U);
  const int devices = test::checked_cuda_device_count();
  if (!devices)
    SKIP("CUDA unavailable");
  const auto input = GENERATE(0, 1, 2);  // Limited NV12, full-range NV12, native BGR.
  const bool nv12 = input != 2;
  constexpr auto timeout = 10s;
  test::ScopedTempDir directory("live-camera-transfers");
  test_support::LiveCaptureFixture fixture(directory / "capture.fifo", 1,
                                           nv12 ? V4L2_PIX_FMT_NV12 : V4L2_PIX_FMT_BGR24);
  test::TestNotification changed;
  const auto wake = changed.sink();
  unsigned credits = 1;
  unsigned fail_copy = 0, fail_callback = 0, cutover_failure = 0;
  bool unconfirmed = false, graph_change = false, deny_upload_stream = false;
  SECTION("Single credit") {
  }
  SECTION("Independent double buffering") {
    credits = 2;
  }
  if (nv12) {
    SECTION(
        "A recorded last-plane event returns the page when the upload callback cannot be queued") {
      fail_callback = 1;
      deny_upload_stream = true;
    }
    SECTION("Graph and issue retirement return both pages before a blocked conversion") {
      credits = 2;
      graph_change = true;
      cutover_failure = GENERATE(
          0U, 1U, 2U);  // Graph change, partial chroma upload, destination callback failure.
    }
  }
  SECTION("Failed plane enqueue settles the partial upload") {
    fail_copy = nv12 ? 2 : 1;
  }
  SECTION("Unconfirmed partial upload quarantines its source and destination") {
    if (nv12)
      fail_copy = 2;
    else
      fail_callback = 1;
    unconfirmed = true;
  }
  SECTION("Failed output callback settles all issued reads") {
    fail_callback = nv12 ? 2 : 1;
  }

  struct Grant {
    unsigned pages, reads;
  };

  Grant direct{};
  bool smaller_receiver = false, check_returns = false, stop_before_quarantine = false,
       fail_displacement = false;
  if (!nv12) {
    SECTION("Direct BGR uploads use the configured credits and the granted host pages") {
      credits = 3;
      direct = GENERATE(Grant{1, 1}, Grant{2, 1}, Grant{3, 2}, Grant{4, 3});
      smaller_receiver = GENERATE(false, true);
    }
    SECTION("Displaced USERPTR requeue failure closes admission before the successor publishes") {
      direct = {3, 2};
      fail_displacement = true;
    }
    SECTION("A repeated return and a stale lease leave the active page with its reader") {
      direct = {1, 1};
      check_returns = true;
      stop_before_quarantine = GENERATE(false, true);
    }
  }
  test::TestGate startup_gate("camera format negotiation"),
      displacement_gate("displaced USERPTR QBUF");
  test::TestGate first_return("first confirmed capture QBUF");

  struct Driver {
    std::atomic<unsigned> queues{}, empty{}, released{};
    std::atomic<std::uint32_t> last_dequeued{}, last_queued{};
  } driver;

  StartupOwner worker;
  auto config = worker.Configuration(&fixture);
  const auto device = devices - 1;
  int previous{};
  MMLTK_REQUIRE_CUDA(cudaGetDevice(&previous));
  const test::ScopedTestCleanup restore([&] { static_cast<void>(cudaSetDevice(previous)); });
  MMLTK_REQUIRE_CUDA(cudaSetDevice(device));
  config.capture.cuda_device_index = device;
  if (direct.pages)
    config.capture.v4l2_buffer_count = 4;
  test_support::LiveCaptureIntercept intercept(
      fixture,
      [&](auto forward, int, unsigned long op, void* arg) noexcept {
        if (fail_displacement && op == VIDIOC_S_FMT)
          startup_gate.ArriveAndWait();
        if (fail_displacement && op == VIDIOC_QBUF && driver.queues == direct.pages) {
          displacement_gate.ArriveAndWait();
          errno = EIO;
          return -1;
        }
        if (op == VIDIOC_REQBUFS && direct.pages) {
          auto& requested = static_cast<v4l2_requestbuffers*>(arg)->count;
          requested = std::min(requested, direct.pages);
        }
        if (op == VIDIOC_QBUF && check_returns && driver.queues == 1)
          first_return.ArriveAndWait();
        const int result = forward();
        if (op == VIDIOC_S_FMT && result == 0 && input == 1)
          static_cast<v4l2_format*>(arg)->fmt.pix.quantization = V4L2_QUANTIZATION_FULL_RANGE;
        if (op == VIDIOC_DQBUF) {
          if (result == 0) {
            auto& buffer = *static_cast<v4l2_buffer*>(arg);
            driver.last_dequeued = buffer.index;
            if (direct.pages) {
              auto* bgr = reinterpret_cast<std::uint8_t*>(buffer.m.userptr);
              for (std::size_t green = 1; green < buffer.bytesused; green += 3)
                bgr[green] = static_cast<std::uint8_t>(buffer.sequence + 1);
            }
            buffer.timestamp = {};  // A MONOTONIC flag alone does not supply production time.
            buffer.index =
                UINT32_MAX;  // The driver-provided USERPTR and length still identify the slot.
          } else if (errno == EAGAIN) {
            ++driver.empty;
          }
        }
        if (op == VIDIOC_QBUF && result == 0) {
          driver.last_queued = static_cast<v4l2_buffer*>(arg)->index;
          ++driver.queues;
          changed.notify();
        }
        return result;
      },
      [&](std::uint32_t) noexcept { ++driver.released; });
  config.capture.device_api = intercept.api();
  capture::CaptureSession camera(config.capture);
  camera.set_filled_frame_listener(wake);
  camera.set_state_listener(wake);
  auto start = camera.start();
  REQUIRE(start.running());
  const test::ScopedTestCleanup stop([&] {
    startup_gate.Release();
    displacement_gate.Release();
    first_return.Release();
    if (!camera.request_stop(start.identity).ok())
      return;
    std::shared_ptr<const capture::CaptureStopTerminal> terminal;
    if (changed.Wait([&] { return bool(terminal = camera.try_take_stop_terminal()); }, timeout))
      static_cast<void>(camera.finalize_stop(terminal));
  });
  std::uint64_t arrivals = 0;
  const auto next = [&] {
    if (arrivals++)
      fixture.emit();
    REQUIRE(changed.Wait(
        [&] { return camera.snapshot_stats().filled_frames_published == arrivals; }, timeout));
  };
  if (fail_displacement) {
    capture::FilledCaptureSlotLease read;
    REQUIRE(startup_gate.WaitEntered(timeout));
    CHECK(camera.try_take_filled(&read).code == capture::StatusCode::kNotReady);
    startup_gate.Release();
    next();
    fixture.emit();
    REQUIRE(displacement_gate.WaitEntered(timeout));
    // The capture owner is inside QBUF. Checkout must finish while the ioctl is held.
    auto checkout = test::launch_async([&] { return camera.try_take_filled(&read); });
    const bool ready = checkout.wait_for(timeout) == std::future_status::ready;
    displacement_gate.Release();
    const auto taken = test::await_test_future(checkout, "checkout during displaced QBUF", timeout);
    CHECK(ready);
    CHECK(taken.code == capture::StatusCode::kNotReady);
    if (read.valid())
      REQUIRE(camera.return_after_h2d(std::move(read)).ok());
    std::shared_ptr<const capture::CaptureStopTerminal> terminal;
    REQUIRE(
        changed.Wait([&] { return bool(terminal = camera.try_take_stop_terminal()); }, timeout));
    CHECK(terminal->status.message.contains("VIDIOC_QBUF"));
    CHECK(terminal->final_stats.filled_frames_published == 1);
    CHECK(terminal->final_stats.dequeued_v4l2_buffers == 2);
    CHECK(terminal->final_stats.frames_dropped == 0);
    CHECK(terminal->final_stats.replaced_filled_frames == 0);
    CHECK(terminal->final_stats.requeue_failures == 1);
    CHECK(camera.try_take_filled(&read).code == capture::StatusCode::kNotReady);
    REQUIRE(camera.finalize_stop(terminal).ok());
    CHECK(camera.try_take_filled(&read).code == capture::StatusCode::kNotReady);
    return;
  }
  next();
  if (check_returns) {
    const auto accepted = camera.snapshot_stats();
    CHECK(accepted.running);
    CHECK(accepted.filled_frames_published == 1);
    CHECK(accepted.frames_dropped == 0);
    capture::FilledCaptureSlotLease read;
    const test::ScopedTestCleanup return_read([&] {
      first_return.Release();
      if (read.valid())
        static_cast<void>(camera.return_after_h2d(std::move(read)));
    });
    REQUIRE(camera.try_take_filled(&read).ok());
    const auto receipt = [&] {
      return capture::FilledCaptureSlotLeaseAuthority::Create(
          {.identity = read.identity(),
           .slot = read.slot(),
           .sequence = read.sequence(),
           .data = read.data(),
           .pixels = {read.bytes(), read.stride_bytes(), read.pixel_format()},
           .region = read.region(),
           .capture_ns = read.capture_ns(),
           .produced_ns = read.produced_ns(),
           .short_frame = read.short_frame()});
    };
    auto duplicate = receipt();
    auto stale = receipt();
    const test::ScopedTestCleanup discard_receipts([&] {
      capture::FilledCaptureSlotLeaseAuthority::Consume(duplicate);
      capture::FilledCaptureSlotLeaseAuthority::Consume(stale);
    });
    CHECK(read.data()[1] == 1);
    REQUIRE(camera.mark_h2d_completion_pending(read).ok());
    CHECK(camera.mark_h2d_completion_pending(read).code == capture::StatusCode::kNotReady);
    REQUIRE(camera.return_after_h2d(std::move(read)).ok());
    REQUIRE(first_return.WaitEntered(timeout));
    CHECK(camera.return_after_h2d(std::move(duplicate)).ok());
    CHECK_FALSE(duplicate.valid());
    CHECK(camera.snapshot_stats().h2d_frames_completed == 1);
    first_return.Release();
    REQUIRE(changed.Wait([&] { return driver.queues == 2; }, timeout));
    next();
    REQUIRE(camera.try_take_filled(&read).ok());
    CHECK(read.slot() == stale.slot());
    CHECK(read.sequence() != stale.sequence());
    CHECK(read.data()[1] == 2);
    CHECK(camera.return_after_h2d(std::move(stale)).code == capture::StatusCode::kInvalidArgument);
    CHECK(camera.retire_unconfirmed_h2d(std::move(stale), cudaErrorLaunchFailure).code ==
          capture::StatusCode::kInvalidArgument);
    CHECK(camera.mark_h2d_completion_pending(stale).code == capture::StatusCode::kInvalidArgument);
    CHECK(camera.retire_unconfirmed_h2d(std::move(read), cudaSuccess).code ==
          capture::StatusCode::kInvalidArgument);
    REQUIRE(camera.mark_h2d_completion_pending(read).ok());
    std::future<capture::Status> retiring;
    if (stop_before_quarantine) {
      REQUIRE(camera.request_stop(start.identity).ok());
      CHECK_FALSE(camera.try_take_stop_terminal());
      retiring = test::launch_async(
          [&] { return camera.retire_unconfirmed_h2d(std::move(read), cudaErrorLaunchFailure); });
    } else {
      REQUIRE(camera.retire_unconfirmed_h2d(std::move(read), cudaErrorLaunchFailure).ok());
    }
    const auto await_terminal = [&] {
      std::shared_ptr<const capture::CaptureStopTerminal> result;
      REQUIRE(
          changed.Wait([&] { return bool(result = camera.try_take_stop_terminal()); }, timeout));
      CHECK(result->identity == start.identity);
      return result;
    };
    const auto terminal = await_terminal();
    CHECK(terminal->kind == capture::CaptureStopKind::kOwnerFailure);
    CHECK(terminal->status.code == capture::StatusCode::kCudaError);
    CHECK(terminal->status.message == std::string("unconfirmed camera H2D failed: ") +
                                          cudaGetErrorString(cudaErrorLaunchFailure));
    CHECK(terminal->final_stats.h2d_frames_admitted == 2);
    CHECK(terminal->final_stats.h2d_frames_completed == 1);
    CHECK(terminal->final_stats.queued_v4l2_buffers == 2);
    CHECK(driver.released == 0);
    REQUIRE(camera.finalize_stop(terminal).ok());
    start = camera.start();
    REQUIRE(start.running());
    if (retiring.valid())
      REQUIRE(test::await_test_future(retiring, "old camera read retirement", timeout).ok());
    arrivals = 0;
    next();
    const auto fresh = camera.snapshot_stats();
    CHECK(fresh.running);
    CHECK(fresh.queued_v4l2_buffers == 1);
    CHECK(fresh.dequeued_v4l2_buffers == 1);
    CHECK(fresh.bytes_captured == accepted.bytes_captured);
    CHECK(fresh.h2d_frames_admitted == 0);
    CHECK(fresh.h2d_frames_completed == 0);
    REQUIRE(camera.try_take_filled(&read).ok());
    CHECK(read.identity().generation != stale.identity().generation);
    CHECK(read.sequence() == stale.sequence());
    CHECK(read.data() != stale.data());
    CHECK(read.data()[1] == 3);
    CHECK(camera.return_after_h2d(std::move(stale)).code == capture::StatusCode::kInvalidArgument);
    REQUIRE(camera.return_after_h2d(std::move(read)).ok());
    REQUIRE(changed.Wait([&] { return driver.queues == 4; }, timeout));
    CHECK(camera.snapshot_stats().h2d_frames_admitted == 1);
    CHECK(camera.snapshot_stats().h2d_frames_completed == 1);
    REQUIRE(camera.request_stop(start.identity).ok());
    const auto restarted_terminal = await_terminal();
    CHECK(restarted_terminal->kind == capture::CaptureStopKind::kRequested);
    CHECK(restarted_terminal->status.ok());
    CHECK_FALSE(restarted_terminal->final_stats.running);
    CHECK(restarted_terminal->final_stats.h2d_frames_admitted == 1);
    CHECK(restarted_terminal->final_stats.h2d_frames_completed == 1);
    CHECK_FALSE(terminal->final_stats.running);
    CHECK(terminal->final_stats.h2d_frames_admitted == 2);
    CHECK(terminal->final_stats.filled_frames_published == 2);
    CHECK(terminal->final_stats.bytes_captured == 2 * accepted.bytes_captured);
    CHECK(driver.released == 1);
    REQUIRE(camera.finalize_stop(restarted_terminal).ok());
    return;
  }
  gpu::ResourceOwnerCommandAuthority commands(config.resource_worker);
  cudaError_t physical = cudaSuccess;
  LivePhysicalCudaContext cuda(
      commands.binding(),
      {device, &physical,
       [](void* p, cudaError_t status) noexcept { *static_cast<cudaError_t*>(p) = status; }},
      gpu::cuda_runtime_device_api());
  const VisualExtent bounds{32, 32};
  LiveVideoIngress::CameraTransfers transfers(
      camera, cuda, credits, smaller_receiver ? VisualExtent{16, 16} : bounds, wake);
  CHECK(transfers.format.registered_bytes_per_slot >= transfers.format.size_image);
  CHECK(transfers.format.host_slots ==
        (direct.pages ? direct.pages : config.capture.v4l2_buffer_count));
  LivePerformanceTracker metrics;
  LiveVideoIngress ingress(&transfers, bounds, direct.pages ? 3 : 2, cuda, nullptr, &metrics);
  ingress.set_ready_listener(wake);
  ingress.start();
  const auto geometry = [&](VisualRegion crop) -> LiveOutputGeometry {
    return {{crop.width, crop.height},
            {LiveSource::VideoDevice,
             {start.identity.session, start.identity.generation},
             bounds,
             crop,
             false}};
  };
  const auto acquire = [&](LiveVideoIngress& graph) {
    DeviceFrameLease frame;
    REQUIRE(changed.Wait(
        [&] {
          graph.complete_camera();
          frame = graph.take_latest();
          return bool(frame);
        },
        timeout));
    CHECK(frame->valid());
    CHECK(frame->produced_ns == 0);
    return frame;
  };
  CameraSubmission trace;
  const auto submit_next = [&](LiveVideoIngress& target, const LiveOutputGeometry& region) {
    next();
    trace.next();
    REQUIRE(target.ingest_camera(region));
  };
  const auto start_replacement = [&](LiveVideoIngress& target, const LiveOutputGeometry& region) {
    target.set_ready_listener(wake);
    target.start();
    submit_next(target, region);
  };
  if (fail_copy || fail_callback) {
    trace.fail_copy = fail_copy;
    trace.fail_callback = fail_callback;
    trace.refuse_settlement = unconfirmed || deny_upload_stream;
    REQUIRE_FALSE(ingress.ingest_camera(geometry({25, 27, 7, 5})));
    CHECK(physical == cudaErrorInvalidValue);
    CHECK_FALSE(ingress.take_latest());
    CHECK(trace.count == unsigned(nv12 ? 2 : 1));
    if (unconfirmed) {
      CHECK(camera.snapshot_stats().h2d_frames_completed == 0);
      CHECK(driver.queues == transfers.format.host_slots);
      CHECK_FALSE(ingress.ingest_camera(geometry({0, 0, 32, 32})));
    } else {
      CHECK(changed.Wait([&] { return driver.queues > transfers.format.host_slots; }, timeout));
      CHECK(camera.snapshot_stats().h2d_frames_completed == 1);
    }
    return;
  }
  // Release from mapped host control memory, independently of the deliberately
  // blocked CUDA queues. A queued GPU write can be scheduled behind their waits.
  auto gates = gpu::PinnedHostBuffer::ForCurrentDevice(
      false, {}, {}, +[](void* address, std::size_t bytes, unsigned flags) {
        return cuMemHostRegister(address, bytes, flags | CU_MEMHOSTREGISTER_DEVICEMAP);
      });
  gates->ensure_bytes(sizeof(std::array<unsigned, 2>));
  auto& words = *std::construct_at(static_cast<std::array<unsigned, 2>*>(gates->data()));
  CUdeviceptr gate{};
  REQUIRE(cuMemHostGetDevicePointer(&gate, gates->data(), 0) == CUDA_SUCCESS);
  const auto first_copy_gate = gate + sizeof(unsigned);
  const auto release_word = [&](unsigned index) {
    std::atomic_ref(words[index]).store(1U, std::memory_order_release);
  };
  const auto unblock = [&] {
    trace.gate = trace.copy_gate = 0;
    release_word(1);
    release_word(0);
  };
  const test::ScopedTestCleanup release(unblock);
  if (nv12)
    trace.gate = gate;
  const auto full = geometry({0, 0, 32, 32});
  if (direct.pages) {
    CAPTURE(direct.pages, direct.reads, smaller_receiver);
    const auto region = smaller_receiver ? geometry({13, 14, 16, 16}) : full;
    std::set<void*> destinations;
    std::set<const void*> sources;
    for (unsigned frame = 0; frame < direct.reads; ++frame) {
      if (frame)
        next();
      trace.copy_gate = frame == 0 ? first_copy_gate : gate;
      trace.next();
      REQUIRE(ingress.ingest_camera(region));
      REQUIRE(trace.count == 1);
      CHECK(trace.kernels == 0);
      CHECK(trace.waits == 0);
      CHECK(trace.copies.front().width == region.extent.width * 3);
      CHECK(trace.copies.front().rows == region.extent.height);
      CHECK(cudaStreamQuery(trace.upload) == cudaErrorNotReady);
      destinations.insert(trace.copies.front().destination);
      sources.insert(trace.copies.front().source);
    }
    CHECK(destinations.size() == direct.reads);
    CHECK(sources.size() == direct.reads);
    CHECK(driver.queues == direct.pages);
    CHECK(camera.snapshot_stats().h2d_frames_admitted == direct.reads);
    CHECK(camera.snapshot_stats().h2d_frames_completed == 0);
    CHECK(camera.snapshot_stats().active_occupancy_drops == 0);
    CHECK(metrics.snapshot().ingress_dropped == 0);
    CHECK_FALSE(ingress.take_latest());
    if (direct.pages > 1) {
      fixture.emit();  // The capture owner retains its one standing hardware page.
      REQUIRE(changed.Wait([&] { return driver.queues == direct.pages + 1; }, timeout));
      CHECK(driver.last_queued.load() == driver.last_dequeued.load());
      const auto occupied = camera.snapshot_stats();
      CHECK(occupied.active_occupancy_drops == 1);
      CHECK(occupied.frames_dropped == 1);
      CHECK(occupied.replaced_filled_frames == 0);
      CHECK(occupied.filled_frames_published == arrivals);
      CHECK_FALSE(ingress.ingest_camera(region));
    }
    const auto before_return = driver.queues.load();
    release_word(1);
    auto first = acquire(ingress);
    CHECK(first->frame.sequence == 1);
    CHECK(first->capture.sampled == region.capture.sampled);
    REQUIRE(changed.Wait([&] { return driver.queues == before_return + 1; }, timeout));
    CHECK(driver.last_queued.load() == first->capture_slot);
    first.reset();
    CHECK(camera.snapshot_stats().h2d_frames_completed == 1);
    next();  // The sole page, or one credit with the remaining original reads still blocked.
    if (direct.pages > 1) {
      const auto unclaimed = driver.last_dequeued.load();
      next();  // Replace the unclaimed filled frame before the next host read.
      CHECK(driver.queues == before_return + 2);
      CHECK(driver.last_queued.load() == unclaimed);
      const auto replaced = camera.snapshot_stats();
      CHECK(replaced.filled_frames_published == arrivals);
      CHECK(replaced.frames_dropped == 2);
      CHECK(replaced.replaced_filled_frames == 1);
    }
    trace.next();
    trace.copy_gate = gate;
    REQUIRE(ingress.ingest_camera(region));
    REQUIRE(trace.count == 1);
    CHECK(camera.snapshot_stats().h2d_frames_admitted == direct.reads + 1);
    CHECK(camera.snapshot_stats().h2d_frames_completed == 1);
    const auto queued = driver.queues.load();
    unblock();
    MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
    auto newest = acquire(ingress);
    CHECK(newest->frame.sequence == arrivals);
    CHECK(newest->pixels == reinterpret_cast<CUdeviceptr>(trace.copies.front().destination));
    CHECK(newest->capture.sampled == region.capture.sampled);
    std::array<std::uint8_t, 3> pixel{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(pixel.data(), reinterpret_cast<const void*>(newest->pixels),
                                  pixel.size(), cudaMemcpyDeviceToHost));
    const auto stamp = static_cast<std::uint8_t>(direct.pages == 1 ? 2 : direct.reads + 3);
    CHECK(pixel == std::array<std::uint8_t, 3>{96, stamp, 16});
    const auto stats = camera.snapshot_stats();
    CHECK(stats.h2d_frames_completed == direct.reads + 1);
    CHECK(stats.empty_frames_dropped == 0);
    CHECK(stats.active_occupancy_drops == (direct.pages > 1 ? 1 : 0));
    CHECK(stats.replaced_filled_frames == (direct.pages > 1 ? 1 : 0));
    CHECK(stats.frames_dropped == (direct.pages > 1 ? 2 : 0));
    CHECK(changed.Wait([&] { return driver.queues == queued + direct.reads; }, timeout));
    CHECK(physical == cudaSuccess);
    return;
  }
  REQUIRE(ingress.ingest_camera(full));
  REQUIRE(trace.count == 1);
  const auto first_copy = trace.copies.front();
  CHECK(first_copy.width == (nv12 ? 32 : 96));
  CHECK(first_copy.rows == (nv12 ? 48 : 32));
  CHECK(first_copy.source_pitch == (nv12 ? 48 : 96));
  CHECK(trace.waits == unsigned(nv12));
  CHECK(trace.kernels == unsigned(nv12));
  cudaPointerAttributes attributes{};
  MMLTK_REQUIRE_CUDA(cudaPointerGetAttributes(&attributes, first_copy.destination));
  CHECK(attributes.type == cudaMemoryTypeDevice);
  CHECK(attributes.device == device);
  if (graph_change) {
    const auto blocked_conversion = trace.conversion;
    next();
    trace.next();
    if (cutover_failure == 1)
      trace.fail_copy = 2;
    if (cutover_failure == 2)
      trace.fail_callback = 2;
    // The graph owner handles settlement. The observer releases both conversions
    // only after seeing both physical QBUFs, or after its failure deadline.
    auto observed = test::launch_async([&] {
      const bool both_returned =
          changed.Wait([&] { return driver.queues == transfers.format.host_slots + 2; }, timeout);
      const auto selected = cudaSetDevice(device);
      const auto pending = cudaStreamQuery(blocked_conversion);
      release_word(0);
      return both_returned && selected == cudaSuccess && pending == cudaErrorNotReady;
    });
    CHECK(ingress.ingest_camera(geometry({25, 27, 7, 5})) == (cutover_failure == 0));
    CHECK(trace.count == 2);
    CHECK(trace.copies.front().destination != first_copy.destination);
    CHECK_FALSE(ingress.take_latest());
    ingress.settle();
    REQUIRE(observed.get());
    CHECK(camera.snapshot_stats().h2d_frames_completed == 2);
    trace.gate = 0;
    if (cutover_failure) {
      CHECK(physical == cudaErrorInvalidValue);
      return;
    }
    LiveVideoIngress replacement(&transfers, bounds, 1, cuda, nullptr, &metrics);
    start_replacement(replacement, full);
    REQUIRE(trace.count == 1);
    CHECK(trace.copies.front().destination == first_copy.destination);
    auto product = acquire(replacement);
    CHECK(product->frame.sequence == arrivals);
    CHECK(product->initialized_extent == bounds);
    CHECK(physical == cudaSuccess);
    return;
  }
  // Real owner-thread QBUF after the H2D, with the CUDA conversion still held.
  if (nv12) {
    REQUIRE(changed.Wait(
        [&] {
          ingress.complete_camera();
          return driver.queues > transfers.format.host_slots;
        },
        timeout));
    CHECK_FALSE(ingress.take_latest());
    submit_next(ingress, full);
    CHECK(trace.count == (credits == 2 ? 1 : 0));
    CHECK(trace.kernels == trace.count);
    if (credits == 2) {
      CHECK(trace.copies.front().destination != first_copy.destination);
      REQUIRE(changed.Wait(
          [&] {
            ingress.complete_camera();
            return driver.queues >= transfers.format.host_slots + 2;
          },
          timeout));
      CHECK_FALSE(ingress.take_latest());
      submit_next(ingress, full);
      CHECK(trace.count == 0);
    }
    unblock();
    // Both ready products may complete in either order; fanout acquires the newest.
    MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
  }
  auto first = acquire(ingress);
  CHECK(first->initialized_extent == bounds);
  const auto edge = geometry({25, 27, 7, 5});
  auto cropped = edge.capture;
  cropped.crop_regions.push_back(cropped.sampled);
  auto roi = crop_device_frame(first, cropped);
  REQUIRE(roi);
  CHECK(roi->valid());
  CHECK(roi->capture == cropped);
  CHECK_FALSE(roi->publication);
  CHECK(roi->visibility_stamp == first->visibility_stamp);
  CHECK(roi->admission_owner == first->admission_owner);
  {
    auto replacement = cropped;
    replacement.crop_regions = {{25, 27, 2, 5}, {27, 27, 3, 5}, {30, 27, 2, 5}};
    auto revised = crop_device_frame(roi, replacement);
    REQUIRE(revised);
    CHECK(revised->pixels == roi->pixels);
    CHECK(revised->capture == replacement);
    CHECK(roi->capture == cropped);
    std::swap(replacement.crop_regions[0], replacement.crop_regions[1]);
    auto reordered = crop_device_frame(revised, replacement);
    REQUIRE(reordered);
    CHECK(reordered->capture == replacement);
    CHECK(reordered->source == roi->source);
  }
  CHECK(roi->pixels == first->pixels + 27 * first->pitch_bytes + 25 * 3);
  CHECK(roi->remaining_bytes() == first->allocation_bytes - (roi->pixels - first->pixels));
  CHECK_FALSE(crop_device_frame(roi, geometry({24, 27, 8, 5}).capture));
  auto exact = *roi;
  exact.allocation_bytes = exact.pixels - exact.allocation_base + 4 * exact.pitch_bytes + 21;
  CHECK(exact.valid());
  --exact.allocation_bytes;
  CHECK_FALSE(exact.valid());
  next();
  trace.next();
  REQUIRE(ingress.ingest_camera(edge));
  REQUIRE(trace.count == (nv12 ? 2 : 1));
  CHECK(trace.waits == unsigned(nv12));
  CHECK(trace.kernels == unsigned(nv12));
  if (nv12) {
    CHECK(trace.copies[0].width == 8);
    CHECK(trace.copies[0].rows == 6);
    CHECK(trace.copies[1].width == 8);
    CHECK(trace.copies[1].rows == 3);
    CHECK(trace.copies[0].destination == first_copy.destination);
    CHECK(static_cast<const std::uint8_t*>(trace.copies[1].source) -
              static_cast<const std::uint8_t*>(trace.copies[0].source) ==
          (32 + 13 - 26) * 48);
  } else {
    CHECK(trace.copies[0].width == 21);
    CHECK(trace.copies[0].rows == 5);
  }
  auto second = acquire(ingress);
  CHECK(second->pixels != first->pixels);
  CHECK(second->capture.sampled == edge.capture.sampled);
  CHECK_FALSE(crop_device_frame(second, geometry({24, 27, 8, 5}).capture));
  std::array<std::uint8_t, 3> full_pixel{}, crop_pixel{};
  MMLTK_REQUIRE_CUDA(cudaMemcpy(full_pixel.data(), reinterpret_cast<const void*>(roi->pixels), 3,
                                cudaMemcpyDeviceToHost));
  const auto check_crop_pixel = [&](CUdeviceptr address) {
    MMLTK_REQUIRE_CUDA(cudaMemcpy(crop_pixel.data(), reinterpret_cast<const void*>(address), 3,
                                  cudaMemcpyDeviceToHost));
    CHECK(crop_pixel == full_pixel);
  };
  check_crop_pixel(second->pixels);
  if (input == 0)
    CHECK(crop_pixel == std::array<std::uint8_t, 3>{0, 1, 255});
  if (input == 1)
    CHECK(crop_pixel == std::array<std::uint8_t, 3>{15, 15, 239});
  next();
  trace.next();
  REQUIRE(ingress.ingest_camera(edge));
  CHECK(trace.count == 0);
  CHECK_FALSE(ingress.take_latest());
  second.reset();
  next();
  trace.next();
  REQUIRE(ingress.ingest_camera(edge));
  auto recycled = acquire(ingress);
  CHECK(recycled->pixels != first->pixels);
  const auto stats = metrics.snapshot();
  CHECK(stats.capture_samples == 0);
  CHECK(stats.source_samples == 0);
  CHECK(stats.upload_samples > 0);
  CHECK(stats.ingress_dropped > 0);
  CHECK(driver.empty > 0);
  ingress.settle();
  LiveVideoIngress replacement(&transfers, {7, 5}, 1, cuda, nullptr, &metrics);
  start_replacement(replacement, edge);
  auto replaced = acquire(replacement);
  if (nv12)
    CHECK(trace.copies[0].destination == first_copy.destination);
  CHECK(replaced->allocation_extent == VisualExtent{7, 5});
  CHECK(replaced->pixels != first->pixels);
  check_crop_pixel(roi->pixels);
  CHECK(physical == cudaSuccess);
}

TEST_CASE("A finite camera frame displays the whole source at receiver capacity",
          "[live][camera][cuda][crop]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto format = GENERATE(V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_BGR24);
  const bool reduced = GENERATE(false, true);
  const bool bottom_up_bgr = GENERATE(false, true);
  std::optional<DelayedLiveCallback> pending;
  if (!reduced && format == V4L2_PIX_FMT_BGR24) {
    SECTION("The full preview has already reached a reader") {
    }
    SECTION("The sole full camera completion arrives while Apply prepares its graph") {
      pending.emplace(false);
    }
  }
  test::ScopedTempDir directory("live-finite-preview");
  test_support::LiveCaptureFixture camera(directory / "capture.fifo", 1, format, false,
                                          bottom_up_bgr);
  StartupOwner owner;
  auto config = owner.Configuration(&camera);
  config.capture.height = 24;
  config.output_capacity = reduced ? VisualExtent{8, 6} : VisualExtent{32, 24};
  LiveMediaDataPlane plane(config);
  test::TestNotification changed;
  const auto stop = start_scoped_plane(plane, &changed);
  const auto acquire = [&](bool editing) {
    LiveCompositeOutputLease output;
    REQUIRE(wait_for_output(plane, changed, &output, [&](const auto&, const auto& view) {
      return view.capture.preview == editing;
    }));
    return output;
  };
  if (pending) {
    REQUIRE(pending->wait());
    const auto facts = plane.capture_facts();
    REQUIRE(facts.source_extent == VisualExtent{32, 24});
    REQUIRE_FALSE(plane.newest_revision());
    const VisualRegion crop{14, 13, 7, 5};
    test::TestGate preparing("camera crop destination preparation");
    preparing_camera_crop = &preparing;
    const test::ScopedTestCleanup disarm([&] {
      preparing_camera_crop = nullptr;
      preparing.Release();
    });
    auto applied = test::launch_async([&] { return plane.edit(LiveCrop{facts.identity, {crop}}); });
    {
      const test::AwaitedTestGate arrived(preparing, 10s);
      pending->complete();
    }
    REQUIRE(test::await_test_future(applied, "camera crop", 10s).ok());
    auto committed = acquire(false);
    CHECK(committed.frame_revision().frame == LiveFrameId{facts.identity.session, 1});
    const auto& cropped = committed.view();
    CHECK(cropped.capture.identity == facts.identity);
    CHECK(cropped.capture.sampled == crop);
    REQUIRE(VisualExtent{cropped.width, cropped.height} == VisualExtent{7, 5});
    std::array<std::uint8_t, 7 * 5 * 4> pixels{};
    read_output_rgba(cropped, gpu::ImagePlaneKind::Clean, {7, 5}, pixels);
    for (unsigned y = 0; y < 5; ++y)
      for (unsigned x = 0; x < 7; ++x)
        CHECK(pixels[(y * 7 + x) * 4 + 2] ==
              ((((crop.x + x) / 16 + (crop.y + y) / 16) % 2) ? 48 : 96));
    std::move(committed).Complete();
    CHECK(plane.stop().ok());
    return;
  }
  auto preview = acquire(true);
  const auto& view = preview.view();
  REQUIRE(view.capture.sampled == VisualRegion{0, 0, 32, 24});
  REQUIRE(VisualExtent{view.width, view.height} == config.output_capacity);
  std::vector<std::uint8_t> rgba(view.width * view.height * 4);
  read_output_rgba(view, gpu::ImagePlaneKind::Clean, {view.width, view.height}, rgba);
  for (unsigned y = 0; y < view.height; ++y)
    for (unsigned x = 0; x < view.width; ++x) {
      const auto pixel = (y * view.width + x) * 4;
      if (format == V4L2_PIX_FMT_BGR24) {
        const auto sx = x * 32 / view.width, sy = y * 24 / view.height;
        CHECK(rgba[pixel + 2] == (((sx / 16 + sy / 16) % 2) ? 48 : 96));
      } else {
        CHECK(rgba[pixel] == 255);
        CHECK(rgba[pixel + 1] <= 2);
        CHECK(rgba[pixel + 2] == 0);
      }
    }
  if (!reduced) {
    // The camera has stopped supplying new frames. Its full, initialized BGR
    // allocation supplies a bottom-right subview to the newly admitted graph.
    const VisualRegion crop{25, 19, 7, 5};
    REQUIRE(plane.edit(LiveCrop{view.capture.identity, {crop}}));
    auto committed = acquire(false);
    CHECK(committed.frame_revision().frame == preview.frame_revision().frame);
    CHECK(committed.view().capture.sampled == crop);
    CHECK(committed.view().width == 7);
    CHECK(committed.view().height == 5);
    std::array<std::uint8_t, 7 * 5 * 4> pixels{};
    read_output_rgba(committed.view(), gpu::ImagePlaneKind::Clean, {7, 5}, pixels);
    for (unsigned y = 0; y < 5; ++y) {
      const auto begin = rgba.begin() + ((19 + y) * 32 + 25) * 4;
      CHECK(std::equal(begin, begin + 28, pixels.begin() + y * 28));
    }
    std::move(committed).Complete();
  }
  std::move(preview).Complete();
  CHECK(plane.stop().ok());
}

// The physical fixture exercises the writer admission contract using disjoint
// channels of an actual completed GPU read. Production V4L2 owns readiness only.
void check_capture_worker_admission(int fd, const gpu::DeviceExecution& execution,
                                    const LiveCompositeOutputLease& frame) {
  namespace sys = mmltk::common::system;
  std::array<std::uint8_t, 4 * 32> pixels{};
  MMLTK_REQUIRE_CUDA(cudaMemcpy(pixels.data(), reinterpret_cast<const void*>(frame.view().clean),
                                pixels.size(), cudaMemcpyDeviceToHost));
  constexpr auto roles = sys::capture_writer_roles;
  std::latch installed(roles.size());
  std::atomic_bool release{};
  std::array<std::future<std::uint64_t>, roles.size()> workers;
  test::ScopedTestCleanup wake([&] {
    release.store(true);
    release.notify_all();
  });
  for (std::size_t channel = 0; channel < roles.size(); ++channel) {
    workers[channel] = test::launch_async([&, channel] {
      bool reported = false;
      try {
        sys::CaptureWorkerPlacement worker(roles[channel], execution.placement.numa_node, fd,
                                           execution.pci_identity);
        sys::NumaMemory range(execution.placement.numa_node, sys::NumaMemory::Lock::Pages);
        auto storage = range.ensure_storage(pixels.size() / 4);
        for (std::size_t i = 0; i < pixels.size() / 4; ++i)
          storage[i] = static_cast<std::byte>(pixels[4 * i + channel]);
        worker.ready(storage.size());
        installed.count_down();
        reported = true;
        release.wait(false);
        std::uint64_t sum{};
        for (std::size_t i = 0; i < pixels.size() / 4; ++i)
          sum += std::to_integer<unsigned>(storage[i]);
        return sum;
      } catch (...) {
        if (!reported)
          installed.count_down();
        throw;
      }
    });
  }
  installed.wait();
  const auto directory = std::getenv(sys::capture_evidence_variable);
  REQUIRE(directory != nullptr);
  const auto facts =
      nlohmann::json::parse(std::ifstream(std::filesystem::path(directory) / "observed.json"));
  CHECK(facts.at("all_four_active") == true);
  CHECK(facts.at("active_workers").size() == sys::capture_worker_roles.size());
  release.store(true);
  release.notify_all();
  for (std::size_t channel = 0; channel < roles.size(); ++channel) {
    std::uint64_t expected{};
    for (std::size_t i = channel; i < pixels.size(); i += 4)
      expected += pixels[i];
    REQUIRE(workers[channel].get() == expected);
  }
}

TEST_CASE(
    "V4L2 MJPEG publishes only complete negotiated frames and retires pinned pages across restart",
    "[live][camera][cuda][ingress]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto jpeg = [](int height) {
    std::vector<std::uint8_t> encoded;
    std::vector<std::array<std::uint8_t, 3>> pixels(32 * height, {199, 35, 13});
    REQUIRE(stbi_write_jpg_to_func(test::append_bytes, &encoded, 32, height, 3, pixels.data(), 95));
    return encoded;
  };
  test::ScopedTempDir directory("live-v4l2-mjpeg");
  test_support::LiveCaptureFixture camera(directory / "capture.fifo", 7, V4L2_PIX_FMT_MJPEG);
  camera.set_jpeg(jpeg(32));
  const auto smaller = jpeg(16);
  const bool fixed = GENERATE(false, true);
  unsigned dequeued{}, released{};
  StartupOwner owner;
  auto config = owner.Configuration(&camera);
  config.capture.selection.camera = capture::CaptureTransport::V4l2;
  config.capture.rate_cap = {120, 1};
  capture::CaptureFormatInfo admitted;
  config.capture.observe_admission = [&](const auto& format) {
    admitted = format;
  };
  test_support::LiveCaptureIntercept intercept(
      camera,
      [&](auto forward, int, unsigned long op, void* arg) noexcept {
        if (op == VIDIOC_TRY_FMT) {
          if (fixed) {
            errno = ENOTTY;
            return -1;
          }
          auto& pixels = static_cast<v4l2_format*>(arg)->fmt.pix;
          if (pixels.pixelformat != V4L2_PIX_FMT_MJPEG) {
            pixels.width = pixels.height = 16;
            return 0;
          }
        }
        const int result = forward();
        if (result || op != VIDIOC_DQBUF)
          return result;
        auto& frame = *static_cast<v4l2_buffer*>(arg);
        switch (++dequeued) {
          case 1:
            frame.bytesused /= 2;
            break;  // The unreported suffix still contains valid data.
          case 2:
            frame.bytesused = frame.length + 1;
            break;
          case 3:
            frame.bytesused = static_cast<unsigned>(smaller.size());
            std::memcpy(reinterpret_cast<void*>(frame.m.userptr), smaller.data(), frame.bytesused);
            break;
          case 4:
            frame.flags |= V4L2_BUF_FLAG_ERROR;
            break;
          case 5:
            frame.bytesused = 0;
            break;
          case 6:
            frame.bytesused -= 2;
            break;  // Complete header and scan, missing JPEG end marker.
          default:
            break;
        }
        return 0;
      },
      [&](std::uint32_t) noexcept { ++released; });
  config.capture.device_api = intercept.api();
  test::TestNotification changed;
  LiveMediaDataPlane plane(config);
  plane.set_revision_listener({&changed, &test::TestNotification::Notify});
  for (unsigned run = 0; run < 2; ++run) {
    dequeued = released = 0;
    const auto stop = start_scoped_plane(plane);
    inspect_camera_output(plane, changed, [&](const auto& frame, const auto& pixel) {
      CHECK(frame.view().arrival.ordinal == 1);
      CHECK(std::abs(int(pixel[0]) - 199) <= 3);
      CHECK(std::abs(int(pixel[1]) - 35) <= 3);
      CHECK(std::abs(int(pixel[2]) - 13) <= 3);
      const auto facts = plane.capture_facts();
      CHECK(facts.source_extent == VisualExtent{32, 32});
      CHECK(facts.pixel_format == "MJPG");
      CHECK(facts.transport == capture::CaptureTransport::V4l2);
      CHECK(facts.cadence.negotiated == capture::SourceRate{120, 1});
    });
    REQUIRE(plane.stop().ok());
    CHECK(dequeued == 7);
    const auto terminal = plane.admitted_run_terminal();
    REQUIRE(terminal);
    const auto& stats = terminal->capture_terminal().final_stats;
    CHECK(stats.filled_frames_published == 1);
    CHECK(stats.empty_frames_dropped == 1);
    CHECK(stats.short_frames == 0);
    CHECK(stats.frames_dropped == 6);
    REQUIRE(admitted.host_slots > 0);
    CHECK(released == admitted.host_slots);
    CHECK(admitted.pixel_format == V4L2_PIX_FMT_MJPEG);
    CHECK(admitted.bytes_per_line == 0);
    CHECK(admitted.pixels().format == V4L2_PIX_FMT_BGR24);
    CHECK(admitted.pixels().stride == 32 * 3);
    CHECK(admitted.pixels().bytes == 32 * 32 * 3);
    CHECK(admitted.registered_bytes_per_slot >= admitted.size_image + admitted.pixels().bytes);
  }
}

TEST_CASE("Live hardware camera delivers negotiated V4L2 pixels through restart",
          "[.hardware][live][cuda][camera][camera_restart_physical]") {
  const auto* path = std::getenv("MMLTK_LIVE_CAMERA_PATH");
  REQUIRE((path && *path));
  REQUIRE(::access(path, R_OK | W_OK) == 0);
  REQUIRE(test::checked_cuda_device_count());
  StartupOwner owner;
  auto config = owner.Configuration();
  config.capture.device_path = path;
  config.capture.selection.camera = capture::CaptureTransport::V4l2;
  config.capture.width = 1920;
  config.capture.height = 1080;
  config.capture.rate_cap = {120, 1};
  std::uint32_t preferred{};
  {
    common::io::ScopedFd probe(::open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC));
    REQUIRE(probe.get() >= 0);
    for (const auto fourcc : {V4L2_PIX_FMT_BGR24, V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_MJPEG}) {
      v4l2_format trial{};
      trial.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      auto& p = trial.fmt.pix;
      p.width = config.capture.width;
      p.height = config.capture.height;
      p.pixelformat = fourcc;
      p.field = V4L2_FIELD_NONE;
      if (::ioctl(probe.get(), VIDIOC_TRY_FMT, &trial) < 0) {
        REQUIRE((errno == EINVAL || errno == ENOTTY));
        continue;
      }
      if (p.width == config.capture.width && p.height == config.capture.height &&
          p.pixelformat == fourcc) {
        preferred = fourcc;
        break;
      }
    }
  }
  const char* metadata_output = std::getenv("MMLTK_CAMERA_UVCH_OUTPUT");

  struct Driver {
    std::atomic<int> fd{-1};
    std::array<test_support::UvcMetadata::CaptureRecord, 1024> video{};
    std::size_t count{}, overflow{};
    bool correlate{};
  } driver;

  driver.correlate = metadata_output && *metadata_output;
  config.capture.device_api = {&driver,
                               [](void* context, int fd, unsigned long op, void* arg) noexcept {
                                 auto& state = *static_cast<Driver*>(context);
                                 state.fd.store(fd);
                                 int result;
                                 do {
                                   result = ::ioctl(fd, op, arg);
                                 } while (result < 0 && errno == EINTR);
                                 if (!result && op == VIDIOC_DQBUF && state.correlate) {
                                   const auto& frame = *static_cast<v4l2_buffer*>(arg);
                                   if (state.count < state.video.size())
                                     state.video[state.count++] =
                                         test_support::UvcMetadata::CaptureRecord{frame};
                                   else
                                     ++state.overflow;
                                 }
                                 return result;
                               },
                               nullptr};
  nlohmann::json correlation = nlohmann::json::array();
  std::optional<LiveCaptureFacts> previous;
  LiveMediaDataPlane plane(config);
  test::TestNotification changed;
  plane.set_revision_listener({&changed, &test::TestNotification::Notify});
  for (int run = 0; run < 2; ++run) {
    test_support::UvcMetadata metadata;
    driver.count = driver.overflow = 0;
    auto evidence = nlohmann::json::object();
    if (driver.correlate) {
      const auto reason = metadata.start(path);
      if (!reason.empty())
        evidence["unavailable"] = reason;
    }
    const auto stop = start_scoped_plane(plane);
    inspect_camera_output(plane, changed, [&](const auto& frame, const auto&) {
      const auto fd = driver.fd.load();
      v4l2_format format{};
      format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      REQUIRE(::ioctl(fd, VIDIOC_G_FMT, &format) == 0);
      v4l2_streamparm rate{};
      rate.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
      REQUIRE(::ioctl(fd, VIDIOC_G_PARM, &rate) == 0);
      const auto& pixels = format.fmt.pix;
      const auto interval = rate.parm.capture.timeperframe;
      const auto facts = plane.capture_facts();
      REQUIRE(facts.transport == capture::CaptureTransport::V4l2);
      REQUIRE((facts.pixel_format == "BGR3" || facts.pixel_format == "NV12" ||
               facts.pixel_format == "MJPG"));
      CHECK(facts.pixel_format ==
            std::string_view(reinterpret_cast<const char*>(&pixels.pixelformat), 4));
      CHECK(facts.source_extent == VisualExtent{pixels.width, pixels.height});
      if (preferred) {
        CHECK(pixels.pixelformat == preferred);
        CHECK(facts.source_extent == VisualExtent{config.capture.width, config.capture.height});
      }
      REQUIRE(interval.numerator);
      REQUIRE(interval.denominator);
      CHECK(facts.cadence.negotiated ==
            capture::SourceRate::from(interval.denominator, interval.numerator));
      if (previous) {
        CHECK(previous->pixel_format == facts.pixel_format);
        CHECK(previous->source_extent == facts.source_extent);
        CHECK(previous->cadence.negotiated == facts.cadence.negotiated);
      }
      previous = facts;
      if (common::system::capture_partition_requested()) {
        const auto execution = gpu::resolve_device_execution(
            config.capture.cuda_device_index, common::system::NumaTopology::Capture());
        check_capture_worker_admission(fd, execution, frame);
      }
    });
    if (driver.correlate && !evidence.contains("unavailable"))
      evidence = metadata.read();
    REQUIRE(plane.stop().ok());
    if (common::system::capture_partition_requested()) {
      const auto root =
          std::filesystem::path(std::getenv(common::system::capture_evidence_variable));
      CHECK(nlohmann::json::parse(std::ifstream(root / "observed.json"))
                .at("active_workers")
                .empty());
    }
    if (driver.correlate) {
      test_support::UvcMetadata::correlate(evidence, std::span(driver.video).first(driver.count),
                                           driver.overflow, run);
      correlation.push_back(std::move(evidence));
    }
  }
  if (driver.correlate) {
    std::ofstream report(metadata_output);
    report.exceptions(std::ios::failbit | std::ios::badbit);
    report << correlation.dump(2) << '\n';
    report.close();
    for (const auto& epoch : correlation) {
      if (epoch.value("video_overflow", 0U) || epoch.value("malformed_metadata", 0U))
        FAIL("Invalid bounded UVCH measurement; see " << metadata_output);
      if (epoch.contains("unavailable"))
        SKIP("UVCH measurement unavailable in restart " << epoch.at("run") << ": "
                                                        << epoch.at("unavailable"));
    }
  }
}

TEST_CASE("Camera crop edits preserve pinned capture and exact GPU pixels",
          "[live][cuda][camera][crop]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto format = GENERATE(V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_BGR24);
  const bool bottom_up_bgr = GENERATE(false, true);
  test::ScopedTempDir directory("live-camera-crop");
  // Deliver bounded frames so crop checks do not race an unpaced synthetic source.
  test_support::LiveCaptureFixture camera(directory / "capture.fifo", 1, format, false,
                                          bottom_up_bgr);
  CameraUserPointers pointers;
  std::atomic_uint starts{};
  StartupOwner owner;
  auto config = owner.Configuration(&camera);
  config.capture.width = 80;
  config.capture.height = 64;
  test_support::LiveCaptureIntercept intercept(
      camera, [&](auto forward, int, unsigned long op, void* arg) noexcept {
        if (op == VIDIOC_STREAMON)
          ++starts;
        if (op == VIDIOC_QBUF)
          pointers.Observe(*static_cast<v4l2_buffer*>(arg), false);
        const auto result = forward();
        if (result == 0 && op == VIDIOC_DQBUF && format == V4L2_PIX_FMT_NV12) {
          auto* pixels = reinterpret_cast<std::uint8_t*>(static_cast<v4l2_buffer*>(arg)->m.userptr);
          constexpr std::size_t pitch = 96;
          for (unsigned y = 0; y < 64; ++y)
            for (unsigned x = 0; x < 80; ++x)
              pixels[y * pitch + x] = static_cast<std::uint8_t>(40 + (x + y * 3) % 160);
          for (unsigned y = 0; y < 32; ++y)
            for (unsigned x = 0; x < 80; x += 2) {
              pixels[(64 + y) * pitch + x] = static_cast<std::uint8_t>(80 + (x + y * 2) % 96);
              pixels[(64 + y) * pitch + x + 1] = static_cast<std::uint8_t>(80 + (x * 2 + y) % 96);
            }
        }
        return result;
      });
  config.capture.device_api = intercept.api();
  LiveMediaDataPlane plane(config);
  test::TestNotification changed;
  std::atomic_uint installations{}, calls{};
  std::atomic_uint64_t analyzed{};
  const auto stop = start_scoped_plane(plane, &changed, [&](auto stream, std::stop_token) {
    ++installations;
    return std::make_shared<PlaneTestProvider>(
        stream.native_handle, PlaneInputs{.calls = &calls, .submitted = [&](LiveFrameId frame) {
                                            analyzed = frame.sequence;
                                          }});
  });
  unsigned output_number{};
  const auto output = [&] {
    // The first output proves asynchronous camera startup has opened the FIFO.
    if (output_number++)
      camera.emit();
    LiveCompositeOutputLease lease;
    const bool ready = wait_for_output(plane, changed, &lease, [&](const auto&, const auto& view) {
      const auto facts = plane.capture_facts();
      const bool preview = facts.mode == LiveCaptureMode::Editing;
      return view.capture.identity == facts.identity && view.capture.preview == preview &&
             (preview || (view.capture.sampled == facts.committed && view.analysis->analyzed()));
    });
    const auto state = plane.model_state();
    CAPTURE(format, output_number, std::to_underlying(plane.capture_facts().mode), calls.load(),
            analyzed.load(), state.error, state.progress->latest().ordinal,
            state.performance.model_dropped, state.performance.ingress_dropped);
    REQUIRE(ready);
    return lease;
  };
  const auto pixels = [](const LiveCompositeOutputLease& frame) {
    const auto& view = frame.view();
    MMLTK_REQUIRE_CUDA(cudaEventSynchronize(reinterpret_cast<cudaEvent_t>(view.ready_event)));
    std::vector<std::uint8_t> rgba(std::size_t{view.width} * view.height * 4);
    read_output_rgba(view, gpu::ImagePlaneKind::Clean, {view.width, view.height}, rgba);
    return rgba;
  };
  auto preview = output();
  const auto full = pixels(preview);
  if (format == V4L2_PIX_FMT_BGR24)
    for (unsigned y = 0; y < 64; ++y)
      for (unsigned x = 0; x < 80; ++x)
        CHECK(full[(y * 80 + x) * 4 + 2] == (((x / 16 + y / 16) % 2) ? 48 : 96));
  const auto facts = plane.capture_facts();
  CHECK(facts.source == LiveSource::VideoDevice);
  CHECK(facts.mode == LiveCaptureMode::Editing);
  CHECK(facts.committed == VisualRegion{0, 0, 80, 64});
  CHECK(calls == 0);
  REQUIRE(plane.edit(LiveCrop{facts.identity, {{5, 7, 31, 27}}}));
  const auto check_crop = [&] {
    auto frame = output();
    const auto rgba = pixels(frame);
    const auto region = plane.capture_facts().committed;
    CHECK(frame.view().width == region.width);
    CHECK(frame.view().height == region.height);
    for (unsigned y = 0; y < region.height; ++y) {
      const auto first = full.begin() + ((region.y + y) * 80 + region.x) * 4;
      CHECK(std::equal(first, first + region.width * 4, rgba.begin() + y * region.width * 4));
    }
    std::move(frame).Complete();
  };
  check_crop();
  CHECK(pixels(preview) == full);
  REQUIRE(plane.edit(BeginLiveCrop{}));
  auto editing = output();
  CHECK(pixels(editing) == full);
  std::move(editing).Complete();
  REQUIRE(plane.edit(CancelLiveCrop{}));
  check_crop();
  REQUIRE(plane.edit(BeginLiveCrop{}));
  const LiveCrop larger{facts.identity, {{1, 1, 47, 39}}};
  {
    const test::ScopedTestCleanup disarm([] { refuse_allocation = RefuseAllocation::None; });
    refuse_allocation = RefuseAllocation::Graph;
    CHECK(plane.edit(larger).code == capture::StatusCode::kCapacityRefused);
  }
  CHECK(plane.capture_facts().mode == LiveCaptureMode::Editing);
  CHECK(plane.capture_facts().committed == VisualRegion{5, 7, 31, 27});
  CHECK(pixels(preview) == full);
  REQUIRE(plane.edit(larger));
  check_crop();
  REQUIRE(plane.edit(UndoLiveCrop{facts.identity}));
  CHECK(plane.capture_facts().committed == VisualRegion{5, 7, 31, 27});
  check_crop();
  CHECK(installations == 1);
  CHECK(calls > 0);
  CHECK(starts == 1);
  CHECK(pointers.reused > 0);
  CHECK(pointers.stable);
  CHECK(pointers.pinned);
  CHECK(pixels(preview) == full);
  std::move(preview).Complete();
  REQUIRE(plane.stop().ok());
}

TEST_CASE("Live decides against full proposals, class meaning and signed evidence",
          "[live][policy]") {
  using data::catalog::ClassCatalog;
  auto classes = std::make_shared<const ClassCatalog>(std::vector<std::string>{"one", "two"});
  const auto key = LiveCompiledPolicy::Key(*classes, 0);
  const LiveSpatialBinding binding{LiveSource::Screen, {1, 2}, {96, 64}, {10, 10, 50, 30}};
  LiveFrameGeometry capture{LiveSource::Screen, {1, 2}, {96, 64}, {10, 10, 50, 30}};
  CHECK(spatial_binding(capture) == binding);
  capture.preview = true;
  CHECK(spatial_binding(capture) == binding);
  ++capture.sampled.x;
  CHECK_FALSE(binding.matches(spatial_binding(capture)));
  --capture.sampled.x;
  ++capture.identity.session;
  CHECK_FALSE(binding.matches(spatial_binding(capture)));
  auto policy = std::make_shared<LivePolicyRead>();
  policy->inherited_confidence = .25F;
  policy->policy.classes.push_back({key, .5F});
  policy->policy.regions = {
    {{1}, LiveRuleKind::Allowed, true, key, binding, {10, 10, 20, 30}},
    {{2}, LiveRuleKind::Allowed, true, key, binding, {30, 10, 20, 30}},
    {{3}, LiveRuleKind::Background, true, {}, binding, {35, 15, 10, 10}},
  };
  LiveAssistLayer layer{.id = {1}, .target = key};
  layer.recipe.color.enabled = true;
  policy->policy.layers.push_back(layer);
  const LiveCompiledPolicy compiled(1, policy, {classes, ClassReferenceDomain::Foreground, 2},
                                    binding);
  LivePolicyCompiler compiler;
  const auto original = compiler.Resolve(policy, compiled.catalog, binding);
  auto receipt = std::make_shared<LivePolicyRead>(*policy);
  ++receipt->edit_revision;
  auto same_catalog = compiled.catalog;
  same_catalog.catalog = std::make_shared<ClassCatalog>(classes->record());
  CHECK(compiler.Resolve(receipt, same_catalog, binding) == original);
  auto threshold = std::make_shared<LivePolicyRead>(*receipt);
  threshold->inherited_confidence = .75F;
  const auto changed = compiler.Resolve(threshold, same_catalog, binding);
  CHECK(changed->revision != original->revision);
  CHECK(compiler.Resolve(policy, compiled.catalog, binding) == original);
  const std::array<float, 4> inside{11, 11, 25, 20};
  const auto zero = compiled.Decide(0, inside, .5F, 0);
  REQUIRE(zero.display);
  CHECK(zero.evidence_available);
  for (const auto unavailable :
       {std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()}) {
    auto fallback = zero;
    fallback.evidence_available = false;
    CHECK(compiled.Decide(0, inside, .5F, unavailable) == fallback);
  }
  CHECK(compiled.Decide(0, inside, .5F, 1).evidence_available);
  CHECK(compiled.Decide(0, inside, .5F, -1).adjusted == .5F);
  CHECK(compiled.Decide(0, inside, .5F, 1).adjusted == .5F);
  CHECK(compiled.Decide(0, inside, 0, 1).adjusted == 0.F);
  CHECK(compiled.Decide(0, inside, 1, -1).adjusted == 1.F);
  CHECK(compiled.Decide(1, inside, .25F, 1).adjusted == .25F);
  CHECK_FALSE(compiled.Decide(0, {9.75F, 12, 25, 18}, 1, 0).display);
  const auto spanning = compiled.Decide(0, {25, 12, 38, 18}, 1, 0);
  CHECK_FALSE(spanning.display);
  CHECK(spanning.training);
  CHECK(spanning.overlap);
  CHECK_FALSE(spanning.collect);
  auto cutoff = std::make_shared<LivePolicyRead>(*policy);
  cutoff->policy.regions[0].allow_cutoff = true;
  const LiveCompiledPolicy partial(2, cutoff, compiled.catalog, binding);
  CHECK(partial.Decide(0, {9.75F, 12, 25, 18}, 1, 0).display);
  CHECK(partial.Decide(0, {25, 12, 38, 18}, 1, 0).display);
  CHECK_FALSE(partial.Decide(0, {0, 12, 10, 18}, 1, 0).display);  // Touching is not overlap.
  const auto negative = compiled.Decide(0, {35, 15, 43, 20}, .5F, -1);
  CHECK_FALSE(negative.display);
  CHECK_FALSE(negative.training);
  CHECK(negative.collect);
  CHECK(negative.raw == .5F);
  CHECK_FALSE(compiled.Decide(0, {15, 12, 15, 18}, 1, 0).training);
  REQUIRE(compiled.Clip().size() == 1);
  CHECK(compiled.Clip().front() == imaging::VisualRegion{25, 5, 10, 10});
  auto reordered = std::make_shared<const ClassCatalog>(std::vector<std::string>{"two", "one"});
  const LiveCompiledPolicy rebound(2, policy, {reordered, ClassReferenceDomain::Foreground, 2},
                                   binding);
  CHECK(rebound.ResolveTarget(key) == 1);
  CHECK_FALSE(rebound.ResolveTarget({key.catalog, {"missing"}}));
  CHECK(rebound.Class(1).threshold == .5F);
  CHECK(rebound.Class(0).threshold == .25F);
  const LiveCompiledPolicy unresolved(3, policy, {{}, ClassReferenceDomain::RawOutputSlot, 2},
                                      binding);
  CHECK_FALSE(unresolved.ResolveTarget(key));
  CHECK(unresolved.Class(0).allowed.empty());
  CHECK(unresolved.Class(0).threshold == .25F);
  CHECK(unresolved.Decide(0, inside, .25F, 1).class_reference == 0);
  const auto zero_gain = std::make_shared<LivePolicyRead>(*policy);
  zero_gain->policy.gain = 0;
  CHECK(LiveCompiledPolicy(4, zero_gain, compiled.catalog, binding)
            .Decide(0, inside, .25F, 1)
            .adjusted == .25F);
}

TEST_CASE("Live ordered layer domains follow class meaning and source proposals",
          "[live][policy]") {
  const auto classes = LiveAnalysisFixture::MakeCatalog();
  const auto person = LiveCompiledPolicy::Key(*classes, 0);
  auto earlier = classes->record();
  earlier.keypoints->front().names.front() = "previous";
  const auto stale = LiveCompiledPolicy::Key(data::catalog::ClassCatalog(earlier), 0);
  REQUIRE(person.name == stale.name);
  REQUIRE(person != stale);
  const LiveSpatialBinding binding{LiveSource::Screen, {1, 2}, {96, 64}, {10, 10, 50, 30}};
  auto request = std::make_shared<LivePolicyRead>();
  request->policy.regions = {
    {{1}, LiveRuleKind::Allowed, true, person, binding, {17, 20, 4, 3}, true},
    {{2}, LiveRuleKind::Background, true, stale, binding, {11, 12, 7, 7}},
    {{3}, LiveRuleKind::Background, true, person, binding, {37, 23, 3, 5}}};
  auto& layers = request->policy.layers;
  CHECK_FALSE(live_layer_position(layers, {1}));
  layers = ordered_layers();
  auto& first = layers.front();
  auto& last = layers.back();
  first.target = last.target = person;
  first.recipe.color.enabled = last.recipe.color.enabled = true;
  first.detection_domain = true;
  layers[3].recipe.color.enabled = layers[3].detection_domain = true;
  layers[3].enabled = false;
  layers[4].target = stale;
  layers[4].recipe.color.enabled = true;
  CHECK(live_layer_position(layers, {100}) == 0);
  CHECK(live_layer_position(layers, {115}) == 15);
  CHECK_FALSE(live_layer_position(layers, {99}));
  const LiveCompiledPolicy compiled(1, request, {classes, ClassReferenceDomain::Foreground, 2},
                                    binding);
  CHECK(compiled.ResolveTarget(person) == 0);
  CHECK_FALSE(compiled.ResolveTarget(stale));
  REQUIRE(compiled.Clip().size() == 1);
  CHECK(compiled.Clip().front() == imaging::VisualRegion{27, 13, 3, 5});
  CHECK(compiled.Class(0).layers == 0x8001U);
  CHECK(compiled.Class(1).layers == 0U);
  const LiveCompiledPolicy raw(2, request, {classes, ClassReferenceDomain::RawOutputSlot, 2},
                               binding);
  CHECK_FALSE(raw.ResolveTarget(person));
  CHECK(raw.Clip().empty());
  CHECK(raw.Class(0).layers == 0U);
  const std::array<std::array<float, 4>, 1> visible{{{1, 2, 9, 8}}}, proposal{{{-1, 0, 11, 9}}};
  const std::array<std::int32_t, 1> categories{0};
  std::array scores{.9F};
  LiveAnalysisRegion region{.source_region = {4, 6, 20, 20},
                            .class_catalog = {},
                            .count = 1,
                            .boxes_xyxy = visible,
                            .class_references = categories,
                            .confidences = scores};
  CHECK(&region.Proposal(0) == visible.data());
  CHECK(region.SourceProposal(0, binding.sampled) == std::array<float, 4>{15, 18, 23, 24});
  region.proposals_xyxy = proposal;
  CHECK(&region.Proposal(0) == proposal.data());
  CHECK(region.SourceProposal(0, binding.sampled) == std::array<float, 4>{13, 16, 25, 25});
  CHECK(region.Instance(0).box == std::array<float, 4>{5, 8, 13, 14});
  const auto regions = std::span{&region, 1};
  std::vector<imaging::raster::AssistInstance> domain;
  const auto check_scope = [&](const LiveCompiledPolicy& policy, std::size_t index, bool admitted) {
    domain.resize(2);
    policy.DetectionDomain(index, regions, domain);
    REQUIRE(domain.size() == (admitted ? 1U : 0U));
    if (admitted)
      CHECK(domain.front().box == std::array<float, 4>{7, 10, 11, 13});
  };
  check_scope(compiled, 0, true);
  check_scope(compiled, 3, false);
  check_scope(compiled, 15, false);
  check_scope(compiled, kLiveLayerCapacity, false);
  check_scope(raw, 0, false);
  auto moved = std::make_shared<LivePolicyRead>(*request);
  std::ranges::reverse(moved->policy.layers);
  CHECK(live_layer_position(moved->policy.layers, {100}) == 15);
  CHECK_FALSE(compiled.Matches(moved, compiled.catalog, binding));
  const LiveCompiledPolicy reordered(3, moved, compiled.catalog, binding);
  check_scope(reordered, 0, false);
  check_scope(reordered, 15, true);
  region.excluded.set(0);
  check_scope(reordered, 15, false);
  region.excluded.reset(0);
  scores[0] = .1F;
  check_scope(reordered, 15, false);
}

TEST_CASE("Capture advances through provider preparation, slow submission, and replacement",
          "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  std::atomic_uint observed{}, assisted{};
  std::atomic<std::shared_ptr<const LiveDetectionCompletion>> completed;
  CameraDataPlaneFixture fixture("live-async-provider", 1, [&](auto frame) {
    ++observed;
    const auto& initial = frame->initial();
    if (initial && initial->assist_failure.empty() && initial->refined &&
        !initial->candidates.empty())
      ++assisted;
    completed.store(std::move(frame));
  });
  auto& plane = fixture.plane;
  test::TestNotification changed;
  plane.set_revision_listener({&changed, &test::TestNotification::Notify});
  test::TestGate preparing("prepare Live model"), submitting("analyze first input"),
      second("analyze newest input"), third("retain the second result");
  test::TestGate readback("compact readback on the decision worker");
  std::atomic_uint physical{};
  auto assisting = std::make_shared<LivePolicyRead>();
  auto all = additive_color_layer({.id = {1}});
  assisting->policy.layers.push_back(all);
  plane.configure_policy(assisting);
  test::ScopedTempDir source_root("live-prepared-source");
  const auto source = source_root / "prepared";
  test::write_text_file(source, "admitted input");
  const auto snapshot = common::io::FileSnapshot::Read(source);
  std::atomic_uint verifications{};
  std::atomic_uint calls{}, installations{};
  std::atomic_uint64_t first{}, next{};
  const auto stop = start_scoped_plane(
      plane, nullptr,
      [&](auto stream, std::stop_token) {
        ++installations;
        preparing.ArriveAndWait();
        auto provider = std::make_shared<PlaneTestProvider>(
            stream.native_handle, PlaneInputs{.submitted = [&](LiveFrameId frame) {
              const auto call = ++calls;
              if (call == 1) {
                first = frame.sequence;
                submitting.ArriveAndWait();
              }
              if (call == 2) {
                next = frame.sequence;
                second.ArriveAndWait();
              }
              if (call == 3)
                third.ArriveAndWait();
            }});
        provider->verify_selection = [&] {
          snapshot.RequireUnchanged(source);
          ++verifications;
          changed.notify();
        };
        provider->physical_completion = [&] {
          ++physical;
          changed.notify();
        };
        return provider;
      },
      [&] {
        decision_copy_gate = nullptr;
        readback.Release();
        preparing.Release();
        submitting.Release();
        second.Release();
        third.Release();
      });
  REQUIRE(plane.edit(CancelLiveCrop{}));
  unsigned output_step{};
  auto await_output = [&](auto predicate) {
    const auto step = ++output_step;
    LiveCompositeOutputLease output;
    const bool arrived = wait_for_output(
        plane, changed, &output,
        [&](const auto& revision, const auto& view) { return predicate(revision, *view.analysis); },
        {}, 15s);
    CAPTURE(step, calls.load(), observed.load(), physical.load(), first.load(), next.load(),
            plane.model_state().error);
    REQUIRE(arrived);
    return output;
  };
  // Advance real fixture completions explicitly. An unpaced QBUF loop can
  // supersede an analyzed source thousands of times while a gate is held;
  // such a result must correctly fail the ten-source freshness contract.
  const auto consume_raw_after = [&](const auto& source_sequence) {
    auto sequence = source_sequence.load();
    for (unsigned i = 0; i < 3; ++i) {
      fixture.camera.emit();
      auto raw = await_output([&](auto& revision, const auto& analysis) {
        return revision.frame.sequence > sequence && !analysis.analyzed();
      });
      sequence = raw.frame_revision().frame.sequence;
      std::move(raw).Complete();
    }
    return sequence;
  };
  REQUIRE(preparing.WaitEntered(10s));
  auto before = await_output([](auto&, const auto& analysis) { return !analysis.analyzed(); });
  CHECK(plane.model_state().phase == LiveModelPhase::Preparing);
  CHECK(plane.model_state().generation == 0);
  preparing.Release();
  REQUIRE(submitting.WaitEntered(10s));
  const auto advanced = consume_raw_after(first);
  decision_copy_gate = &readback;
  submitting.Release();
  REQUIRE(readback.WaitEntered(10s));
  REQUIRE(second.WaitEntered(10s));
  CHECK(next.load() >= advanced);
  const auto still_raw_sequence = consume_raw_after(next);
  second.Release();
  REQUIRE(changed.Wait([&] { return physical == 2; }, 10s));
  fixture.camera.emit();
  auto while_both_occupied = await_output([&](auto& revision, const auto& analysis) {
    return revision.frame.sequence > still_raw_sequence && !analysis.analyzed();
  });
  CHECK(calls == 2);
  CHECK(observed == 0);
  std::move(while_both_occupied).Complete();
  readback.Release();
  REQUIRE(third.WaitEntered(10s));
  auto analyzed = await_output([&](auto& revision, const auto& analysis) {
    return revision.frame.sequence == next.load() && analysis.analyzed() &&
           analysis.frame() == revision.frame;
  });
  REQUIRE(analyzed.view().analysis->regions().front().count == 1);
  const auto automatic = completed.load();
  REQUIRE(automatic == analyzed.view().analysis->completion());
  REQUIRE(automatic->frame() == analyzed.frame_revision().frame);
  CHECK(automatic->catalog() == plane.model_state().catalog);
  CHECK(automatic->generation() == analyzed.view().model_generation);
  CHECK(automatic->capture() == analyzed.view().capture);
  REQUIRE(automatic->candidates()->regions().front().boxes_xyxy.data() ==
          analyzed.view().analysis->regions().front().boxes_xyxy.data());
  LiveAnalysisProduct retained;
  retained.CopyFrom(*analyzed.view().analysis);
  CHECK(automatic->candidates()->regions().front().boxes_xyxy.data() ==
        retained.regions().front().boxes_xyxy.data());
  const auto original = analyzed.frame_revision();
  const auto generation = analyzed.view().model_generation;
  REQUIRE(generation != 0);
  REQUIRE(retained.decisions());
  CHECK(retained.decisions()->candidates.front().display);
  REQUIRE(plane.model_state().catalog.catalog);
  CHECK(plane.model_state().catalog.catalog->names().front() == "object");
  CHECK(plane.model_state().generation == generation);
  const auto metrics = plane.model_state().performance;
  CHECK(metrics.inference_samples > 0);
  CHECK(metrics.total_samples > 0);
  CHECK(metrics.total_ms > metrics.inference_ms);
  CHECK(assisted == 2);
  CHECK(observed == 2);
  CHECK(retained.decisions()->candidates.front().adjusted == .9F);
  CHECK(metrics.model_dropped > 0);
  std::move(analyzed).Complete();
  const LiveDisplaySettings display{
    .confidence = 1.0F, .labels = false, .masks = false, .boxes = false, .skeletons = false};
  plane.configure_policy(std::make_shared<LivePolicyRead>());
  plane.configure_model(true, display);
  auto recomposed = await_output([&](auto& revision, const auto& analysis) {
    return revision.revision > original.revision && revision.frame == original.frame &&
           analysis.analyzed();
  });
  CHECK(recomposed.view().display == display);
  CHECK(recomposed.view().model_generation == generation);
  CHECK(recomposed.view().analysis->regions().front().count == 1);
  const auto& decisions = *recomposed.view().analysis->decisions();
  CHECK(decisions.frame == original.frame);
  CHECK(decisions.policy->revision != retained.decisions()->policy->revision);
  CHECK_FALSE(decisions.candidates.front().display);
  CHECK(decisions.candidates.front().raw == .9F);
  CHECK(decisions.candidates.front().adjusted == .9F);
  CHECK(plane.model_state().performance.total_samples == metrics.total_samples);
  CHECK(observed == 2);
  LiveAnalysisProduct at_hold;
  at_hold.CopyFrom(*recomposed.view().analysis);
  REQUIRE(at_hold.completion() == automatic);
  CHECK(at_hold.decisions() != automatic->initial());
  const auto prior_revision = recomposed.frame_revision().revision;
  std::move(recomposed).Complete();
  plane.refresh_output();
  auto stationary = await_output([&](auto& revision, const auto& analysis) {
    return revision.revision > prior_revision && revision.frame == original.frame &&
           analysis.analyzed();
  });
  CHECK(stationary.view().model_generation == generation);
  CHECK(stationary.view().analysis->decisions()->policy->revision !=
        retained.decisions()->policy->revision);
  CHECK(plane.model_state().performance.total_samples == metrics.total_samples);
  CHECK(observed == 2);
  std::move(stationary).Complete();
  const auto await_raw_output = [&] {
    return await_output([&](auto& revision, const auto& analysis) {
      return revision.frame.sequence >= next.load() && !analysis.analyzed();
    });
  };
  plane.configure_model(false, display);
  auto paused = await_raw_output();
  std::move(paused).Complete();
  CHECK(plane.model_state().phase == LiveModelPhase::Disabled);
  CHECK(plane.model_state().generation == 0);
  plane.configure_model(true, display);
  CHECK(plane.model_state().phase == LiveModelPhase::Ready);
  CHECK(plane.model_state().generation > generation);
  CHECK(installations == 1);
  CHECK_FALSE(plane.reject_model(generation, "stale display limit"));
  third.Release();
  REQUIRE(changed.Wait([&] { return verifications.load() == 1; }, 10s));
  plane.configure_model(false, display);
  test::write_text_file(source_root / "replacement", "replaced input");
  std::filesystem::rename(source_root / "replacement", source);
  plane.configure_model(true, display);
  REQUIRE(changed.Wait([&] { return plane.model_state().phase == LiveModelPhase::Failed; }, 10s));
  CHECK(installations == 1);
  plane.replace_provider(
      single_model([](auto, std::stop_token) -> std::shared_ptr<runtime::AnalysisProvider> {
        throw std::runtime_error("unavailable replacement");
      }));
  third.Release();
  REQUIRE(changed.Wait([&] { return plane.model_state().phase == LiveModelPhase::Failed; }, 10s));
  CHECK(plane.model_state().error == "unavailable replacement");
  CHECK(plane.model_state().generation == 0);
  auto fallback = await_raw_output();
  std::move(fallback).Complete();
  std::move(before).Complete();
  CHECK(plane.stop().ok());
  std::unique_ptr<gpu::PinnedHostBuffer> scratch;
  const auto& region = retained.regions().front();
  REQUIRE(region.masks.Read(0, scratch).contains(8, 8, 32, 32));
  HeldReceiverFixture renderer;
  LiveAnalysisProduct held_read;
  auto selected =
      renderer.Render(at_hold, held_read, assisting, {1, {LiveAssistView::Combined}}, {}, {});
  REQUIRE(selected.valid());
  CHECK(selected.plane(0).plane().descriptor.width == 32);
  CHECK(selected.plane(1).plane().descriptor.height == 32);
  REQUIRE(held_read.completion() == automatic);
  CHECK(held_read.decisions() != at_hold.decisions());
  CHECK(held_read.regions().front().confidences.data() ==
        automatic->candidates()->regions().front().confidences.data());
  CHECK(held_read.decisions()->candidates.front().region ==
        automatic->initial()->candidates.front().region);
  CHECK(held_read.decisions()->candidates.front().candidate ==
        at_hold.decisions()->candidates.front().candidate);
  auto bgr = automatic->image();
  const auto clean = selected.plane(0).plane();
  std::array<std::uint8_t, 3> original_pixel{};
  std::array<std::uint8_t, 4> displayed_pixel{};
  REQUIRE(bgr.custody);
  CHECK(bgr.device == selected.plane(0).device());
  MMLTK_REQUIRE_CUDA(cudaEventSynchronize(reinterpret_cast<cudaEvent_t>(bgr.ready_event)));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(original_pixel.data(), bgr.pixels, 3, cudaMemcpyDeviceToHost));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(displayed_pixel.data(), reinterpret_cast<const void*>(clean.data),
                                4, cudaMemcpyDeviceToHost));
  CHECK(displayed_pixel ==
        std::array<std::uint8_t, 4>{original_pixel[2], original_pixel[1], original_pixel[0], 255});
  CHECK(held_read.decisions()->view.revision == 1);
  CHECK(held_read.decisions()->candidates.front().adjusted ==
        held_read.decisions()->candidates.front().raw);
  CHECK(held_read.decisions()->policy->catalog == retained.decisions()->policy->catalog);
  CHECK(retained.frame().sequence == next.load());
}

TEST_CASE("Live refinement storage follows admitted confidence across crop proposals",
          "[live][cuda][policy]") {
  MMLTK_SKIP_IF_NO_CUDA();
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const auto execution = gpu::resolve_device_execution(0, common::system::NumaTopology::Capture());
  test::ScopedTestStream stream(0);
  constexpr std::uint32_t count = 300, side = 500;
  std::vector<std::array<float, 4>> boxes(count, {0, 0, side, side});
  std::vector<std::int32_t> classes(count, 0);
  std::vector<float> scores(count, .01F);
  std::vector<std::array<std::uint8_t, 3>> colors(count, {255, 0, 0});
  scores[0] = .9F;
  scores[1] = .4F;
  LiveAnalysisFixture fixture;
  using Element = LiveAnalysisFixture::Element;
  auto policy = std::make_shared<LivePolicyRead>();
  policy->inherited_confidence = .5F;
  auto layer = additive_color_layer({.id = {1}});
  policy->policy.layers.push_back(layer);
  std::array<runtime::AnalysisAnnotationStorage, 3> annotations;
  for (std::uint32_t i = 0; i < annotations.size(); ++i) {
    auto& a = annotations[i];
    a.source_region = {i * side, 0, side, side};
    a.value_capacity = count;
    a.boxes_xyxy = LiveAnalysisFixture::Buffer(boxes, {count, 4}, Element::Float32);
    a.class_references = LiveAnalysisFixture::Buffer(classes, {count}, Element::Int32);
    a.confidences = LiveAnalysisFixture::Buffer(scores, {count}, Element::Float32);
    a.colors_rgb = LiveAnalysisFixture::Buffer(colors, {count, 3}, Element::Uint8);
    a.class_domain = data::catalog::ClassReferenceDomain::Foreground;
    a.class_catalog = fixture.catalog;
    a.count.SetKnown(count, count);
  }
  const auto completion = LiveAnalysisFixture::WhitePixelCompletion(
      {1, 1}, {3 * side, side}, stream.get(), execution, std::make_shared<LivePolicyCompiler>(),
      policy, 1, {fixture.catalog, data::catalog::ClassReferenceDomain::Foreground, count},
      annotations);
  const auto verify = [&](const auto& decisions, unsigned admitted) {
    REQUIRE(decisions->assist_failure.empty());
    REQUIRE(decisions->candidates.size() == 3 * count);
    REQUIRE(decisions->refined);
    std::size_t bytes{};
    for (std::size_t i = 0; i < decisions->candidates.size(); ++i) {
      CHECK(decisions->candidates[i].raw == scores[i % count]);
      const auto* refined = decisions->Refinement(i);
      CHECK(bool(refined) == (i % count < admitted));
      if (refined)
        bytes += refined->mask_bytes;
    }
    CHECK(bytes == std::size_t(3 * admitted) * side * side);
  };
  verify(completion->initial(), 1);
  auto lower = std::make_shared<LivePolicyRead>(*policy);
  lower->inherited_confidence = .3F;
  LiveAnalysisProduct refreshed;
  LiveAnalysisFixture::Display(refreshed, completion, lower);
  verify(refreshed.decisions(), 2);
  verify(completion->initial(), 1);
}

TEST_CASE("A retained Live frame keeps class evidence through preview and recipe refusals",
          "[live][cuda][policy]") {
  MMLTK_SKIP_IF_NO_CUDA();
  // This case inspects one completed frame. An unpaced synthetic camera can
  // advance millions of source ordinals while the first GPU result is pending.
  CameraDataPlaneFixture fixture("live-class-evidence", 1);
  auto& plane = fixture.plane;
  test::TestNotification changed;
  const std::vector<std::int32_t> categories{0, 1, 2, 0, 1};
  const auto stop = start_scoped_plane(
      plane, &changed,
      plane_factory({.names = {"amplified", "suppressed", "raw"}, .categories = categories}));
  REQUIRE(plane.edit(CancelLiveCrop{}));
  fixture.camera.emit();
  LiveAnalysisProduct selected;
  REQUIRE(wait_for_output(
      plane, changed, nullptr,
      [&](const auto&, const auto& view) {
        if (view.analysis && view.analysis->decisions())
          selected.CopyFrom(*view.analysis);
        return bool(selected.decisions());
      },
      {}, 15s));
  REQUIRE(plane.stop().ok());
  const auto completion = selected.completion();
  REQUIRE(completion);
  const auto initial = completion->initial();
  REQUIRE(initial);
  REQUIRE(initial->candidates.size() == categories.size());
  const auto& geometry = completion->capture();
  const auto binding = spatial_binding(geometry);
  auto policy = std::make_shared<LivePolicyRead>();
  const auto first = LiveCompiledPolicy::Key(*completion->catalog().catalog, 0);
  const auto second = LiveCompiledPolicy::Key(*completion->catalog().catalog, 1);
  auto layer = additive_color_layer({.id = {1}, .target = first});
  policy->policy.layers.push_back(layer);
  layer.id = {2};
  layer.target = second;
  layer.polarity = imaging::AssistPolarity::Suppress;
  policy->policy.layers.push_back(layer);
  policy->policy.classes = {{first, .8F}, {second, .8F}};
  policy->policy.regions.push_back(
      {{1}, LiveRuleKind::Background, true, second, binding, geometry.sampled});
  HeldReceiverFixture renderer;
  LiveAnalysisProduct current;
  std::uint64_t revision{};
  const auto render = [&](const auto& recipe, LiveAssistPreview preview,
                          LiveAnalysisProduct& result) {
    LiveViewRequest view{++revision, std::move(preview)};
    REQUIRE(renderer.Render(selected, result, recipe, view, {}, {}).valid());
    REQUIRE(result.completion() == completion);
    REQUIRE(result.decisions());
    REQUIRE(result.decisions()->view == view);
    REQUIRE(result.decisions()->candidates.size() == categories.size());
    return result.decisions();
  };
  const auto retained_draw = [&](const auto& recipe, LiveAssistPreview preview,
                                 LiveDisplaySettings display,
                                 std::source_location site = std::source_location::current()) {
    INFO(site.file_name() << ':' << site.line());
    auto read =
        renderer.Render(selected, current, recipe, {++revision, std::move(preview)}, display, {});
    REQUIRE(read.valid());
    REQUIRE(current.decisions());
    REQUIRE(current.decisions()->assist_failure.empty());
    return read;
  };
  const auto render_authored_layer = [&](const std::shared_ptr<LivePolicyRead>& recipe,
                                         const LiveAssistLayer& authored_layer) {
    recipe->policy.layers = {authored_layer};
    const auto decisions = render(recipe, {}, current);
    REQUIRE(decisions->assist_failure.empty());
    REQUIRE(decisions->authored.size() == 1);
    return decisions;
  };
  bool focused_mask_case{};
  SECTION("Selected sparse layer previews follow the ID through reordering") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    recipe->policy.layers = ordered_layers();
    for (const auto index : {0U, 15U}) {
      auto& active = recipe->policy.layers[index];
      active = additive_color_layer(
          {.id = active.id,
           .target = first,
           .binding = binding,
           .domain = imaging::VisualRegion{geometry.sampled.x + (index ? 28U : 0U),
                                           geometry.sampled.y, 4, 4}});
      active.mask_operation = imaging::AssistMaskOperation::None;
    }
    recipe->policy.layers[5].enabled = false;
    recipe->policy.layers[5].recipe.color.enabled = true;
    const auto draw = [&](LiveLayerId id) {
      auto read =
          retained_draw(recipe, {LiveAssistView::Selection, id},
                        {.labels = false, .masks = false, .boxes = false, .skeletons = false});
      REQUIRE(current.decisions()->preview_applied);
      return read;
    };
    auto left = draw({100});
    const auto left_pixels = renderer.Pixels(left.plane(1).plane());
    auto right = draw({115});
    const auto right_pixels = renderer.Pixels(right.plane(1).plane());
    for (unsigned y = 0; y < 32; ++y)
      for (unsigned x = 0; x < 32; ++x) {
        const auto alpha = (y * 32 + x) * 4 + 3;
        CHECK((left_pixels[alpha] != 0) == (y < 4 && x < 4));
        CHECK((right_pixels[alpha] != 0) == (y < 4 && x >= 28));
      }
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    std::ranges::reverse(recipe->policy.layers);
    {
      const auto reordered = draw({115});
      CHECK(renderer.Pixels(reordered.plane(1).plane()) == right_pixels);
      CHECK(renderer.Pixels(left.plane(1).plane()) == left_pixels);
      CHECK(renderer.Pixels(right.plane(1).plane()) == right_pixels);
    }
    left = {};
    right = {};
    for (const auto inactive : {101U, 105U}) {
      const auto result = render(recipe, {LiveAssistView::Selection, {inactive}}, current);
      CHECK_FALSE(result->preview_applied);
      CHECK(result->assist_failure.empty());
    }
  }
  SECTION("Allowed regions bound final mask and box pixels") {
    focused_mask_case = true;
    for (const bool cutoff : {false, true})
      for (const bool boxes : {false, true}) {
        CAPTURE(cutoff, boxes);
        auto recipe = std::make_shared<LivePolicyRead>();
        recipe->inherited_confidence = 1.F;
        recipe->policy.classes = {{first, .5F}};
        const imaging::VisualRegion area{geometry.sampled.x + 4, geometry.sampled.y + 4, 22, 22};
        recipe->policy.regions.push_back(
            {{1}, LiveRuleKind::Allowed, true, first, binding, area, cutoff});
        const auto read = retained_draw(
            recipe, {}, {.labels = false, .masks = !boxes, .boxes = boxes, .skeletons = false});
        REQUIRE(current.decisions()->candidates[0].display);
        const auto pixels = renderer.Pixels(read.plane(1).plane());
        std::size_t outside{}, inside{};
        for (unsigned y = 0; y < 32; ++y)
          for (unsigned x = 0; x < 32; ++x)
            if (pixels[(y * 32 + x) * 4 + 3]) {
              if (x >= 4 && x < 26 && y >= 4 && y < 26)
                ++inside;
              else
                ++outside;
            }
        CHECK(outside == 0);
        CHECK(inside > 0);
      }
  }
  SECTION("Allowed region unions constrain authored masks without erasing other classes") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    recipe->inherited_confidence = 1.F;
    auto build = layer;
    build.target = first;
    build.polarity = imaging::AssistPolarity::Amplify;
    build.create_mask = true;
    build.binding = binding;
    build.domain = geometry.sampled;
    recipe->policy.layers = {build};
    for (const auto offset : {4U, 20U})
      recipe->policy.regions.push_back(
          {{offset},
           LiveRuleKind::Allowed,
           true,
           first,
           binding,
           {geometry.sampled.x + offset, geometry.sampled.y + offset, 6, 6},
           true});
    for (const bool other_class : {false, true}) {
      CAPTURE(other_class);
      recipe = std::make_shared<LivePolicyRead>(*recipe);
      if (other_class)
        recipe->policy.classes = {{second, .5F}};
      const auto read = retained_draw(
          recipe, {}, {.labels = false, .masks = true, .boxes = false, .skeletons = false});
      REQUIRE(current.decisions()->authored.size() == 1);
      const auto pixels = renderer.Pixels(read.plane(1).plane());
      std::size_t wrong{};
      for (unsigned y = 0; y < 32; ++y)
        for (unsigned x = 0; x < 32; ++x) {
          const bool expected = other_class || (x >= 4 && x < 10 && y >= 4 && y < 10) ||
                                (x >= 20 && x < 26 && y >= 20 && y < 26);
          wrong += (pixels[(y * 32 + x) * 4 + 3] != 0) != expected;
        }
      CHECK(wrong == 0);
    }
  }
  SECTION("Region builders keep their mask when an overlapping model proposal fails admission") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    const imaging::VisualRegion area{geometry.sampled.x + 8, geometry.sampled.y + 8, 4, 4};
    auto build = layer;
    build.id = {15};
    build.polarity = imaging::AssistPolarity::Amplify;
    build.target = first;
    build.binding = binding;
    build.domain = area;
    build.create_mask = true;
    recipe->policy.layers = {build};
    recipe->policy.regions.push_back({{1}, LiveRuleKind::Allowed, true, first, binding, area});
    for (const bool cutoff : {false, true, false}) {
      CAPTURE(cutoff);
      recipe = std::make_shared<LivePolicyRead>(*recipe);
      recipe->policy.regions.front().allow_cutoff = cutoff;
      const auto decisions = render(recipe, {}, current);
      REQUIRE(decisions->assist_failure.empty());
      if (cutoff) {
        CHECK(decisions->authored.empty());
        REQUIRE(decisions->Refinement(0));
        CHECK(decisions->Refinement(0)->bounds == imaging::VisualRegion{8, 8, 4, 4});
        CHECK(decisions->candidates[0].display);
      } else {
        REQUIRE(decisions->authored.size() == 1);
        CHECK(decisions->authored.front().mask.bounds == imaging::VisualRegion{8, 8, 4, 4});
        CHECK_FALSE(decisions->candidates[0].display);
      }
    }
  }
  SECTION("Scoped layers refine the detection admitted by a class cutoff region") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    const imaging::VisualRegion area{geometry.sampled.x + 8, geometry.sampled.y + 8, 8, 8};
    recipe->policy.regions.push_back(
        {{1}, LiveRuleKind::Allowed, true, first, binding, area, true});
    LiveAssistLayer cleanup{.id = {14}, .target = first, .binding = binding, .domain = area};
    cleanup.mask_operation = imaging::AssistMaskOperation::Add;
    cleanup.recipe.remove_islands = true;
    cleanup.recipe.minimum_island_area = 65;
    recipe->policy.layers = {cleanup};
    for (const auto scope : {0, 1, 2}) {
      CAPTURE(scope);
      recipe = std::make_shared<LivePolicyRead>(*recipe);
      recipe->policy.layers.front().domain = scope ? std::optional{area} : std::nullopt;
      recipe->policy.layers.front().detection_domain = scope == 2;
      const auto decisions = render(recipe, {}, current);
      REQUIRE(decisions->assist_failure.empty());
      REQUIRE(decisions->Refinement(0));
      CHECK_FALSE(decisions->Refinement(0)->bounds.valid());
      CHECK_FALSE(decisions->candidates[0].display);
      CHECK(decisions->candidates[0].raw == initial->candidates[0].raw);
      CHECK(completion->candidates()->regions()[0].boxes_xyxy[0] ==
            std::array<float, 4>{4, 4, 26, 26});
    }
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    recipe->policy.layers.clear();
    const auto restored = render(recipe, {}, current);
    REQUIRE(restored->Refinement(0));
    CHECK(restored->Refinement(0)->bounds == imaging::VisualRegion{8, 8, 8, 8});
    CHECK(restored->candidates[0].display);
  }
  SECTION("Hint fill expands the retained inference mask without changing model confidence") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    LiveAssistLayer fill{.id = {11}, .target = first};
    fill.mask_operation = imaging::AssistMaskOperation::Replace;
    fill.recipe.hint = {.enabled = true, .color_tolerance = 1.F, .growth = 32};
    recipe->policy.layers = {fill};
    const auto decisions =
        render(recipe, {.view = LiveAssistView::Selection, .layer = fill.id}, current);
    REQUIRE(decisions->assist_failure.empty());
    REQUIRE(decisions->preview_applied);
    const auto* target = decisions->Refinement(0);
    REQUIRE(target);
    CHECK(target->area == imaging::VisualRegion{0, 0, 32, 32});
    CHECK(target->bounds == target->area);
    CHECK(decisions->candidates[0].adjusted == initial->candidates[0].raw);
    CHECK(decisions->candidates[0].evidence == 0.F);
    LiveTrainingSample(completion, decisions).VisitCandidates([&](const auto& candidate) {
      if (candidate.decision.class_reference == 0 && candidate.needs_projection()) {
        REQUIRE(candidate.refinement);
        CHECK(candidate.refinement->bounds == target->bounds);
      }
    });
  }
  SECTION("Class stacking removes covered masks and restores them without changing settings") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    recipe->policy.classes = {{first, .25F, 0, 1}};
    const auto decisions = render(recipe, {}, current);
    REQUIRE(decisions->assist_failure.empty());
    REQUIRE(decisions->refined);
    for (std::size_t i = 0; i < categories.size(); ++i) {
      const auto& d = decisions->candidates[i];
      CHECK(d.raw == initial->candidates[i].raw);
      CHECK(d.adjusted == d.raw);
      const auto* target = decisions->Refinement(i);
      REQUIRE(target);
      CHECK(target->bounds.valid() == (categories[i] == 0));
      if (categories[i] != 0) {
        CHECK_FALSE(d.display);
        CHECK_FALSE(d.training);
      }
    }
    LiveTrainingSample(completion, decisions).VisitCandidates([&](const auto& c) {
      if (c.needs_projection())
        CHECK(c.decision.class_reference == 0);
    });
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    recipe->policy.classes.front().mask_order = 0;
    LiveAnalysisProduct restored;
    const auto reset = render(recipe, {}, restored);
    CHECK_FALSE(reset->refined);
    for (std::size_t i = 0; i < categories.size(); ++i)
      CHECK(reset->candidates[i].training == initial->candidates[i].training);
    CHECK(decisions->policy->Class(0).mask_order == 1);
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    recipe->policy.classes.front().mask_order = 1;
    recipe->policy.classes.front().threshold = 1;
    LiveAnalysisProduct filtered;
    const auto rejected = render(recipe, {}, filtered);
    REQUIRE(rejected->assist_failure.empty());
    for (std::size_t i = 0; i < categories.size(); ++i) {
      if (categories[i] == 0) {
        CHECK_FALSE(rejected->Refinement(i));
      } else {
        REQUIRE(rejected->Refinement(i));
        CHECK(rejected->Refinement(i)->bounds.valid());
        CHECK(rejected->candidates[i].training == initial->candidates[i].training);
      }
    }
  }
  SECTION("Mask-only previews use the mask authored by an earlier region layer") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    auto create = layer;
    create.id = {12};
    create.target = first;
    create.polarity = imaging::AssistPolarity::Amplify;
    create.create_mask = true;
    create.binding = binding;
    create.domain = imaging::VisualRegion{geometry.sampled.x, geometry.sampled.y, 4, 4};
    LiveAssistLayer fill{.id = {13}, .target = first, .binding = binding, .domain = create.domain};
    fill.mask_operation = imaging::AssistMaskOperation::Replace;
    bool outline = false;
    SECTION("Hint fill") {
      fill.recipe.hint = {.enabled = true, .color_tolerance = 1.F, .growth = 2};
    }
    SECTION("Maximum segment width") {
      fill.recipe.maximum_segment_width = 1;
      outline = true;
    }
    recipe->policy.layers = {create, fill};
    const LiveAssistPreview preview{.view = LiveAssistView::Selection, .layer = fill.id};
    const auto read = retained_draw(
        recipe, preview, {.labels = false, .masks = false, .boxes = false, .skeletons = false});
    const auto decisions = current.decisions();
    REQUIRE(decisions->authored.size() == 1);
    CHECK(decisions->authored[0].mask.bounds == imaging::VisualRegion{0, 0, 4, 4});
    const auto pixels = renderer.Pixels(read.plane(1).plane());
    for (unsigned y = 0; y < 32; ++y)
      for (unsigned x = 0; x < 32; ++x)
        CHECK((pixels[(y * 32 + x) * 4 + 3] != 0) ==
              (x < 4 && y < 4 && (!outline || x == 0 || x == 3 || y == 0 || y == 3)));
  }
  SECTION("Retained mask revisions keep independent pixels and reuse released storage") {
    focused_mask_case = true;
    std::array<LiveAnalysisProduct, 6> retained;
    std::array<const std::uint8_t*, 6> addresses{};
    for (std::size_t i = 0; i < retained.size(); ++i) {
      auto recipe = std::make_shared<LivePolicyRead>();
      recipe->policy.classes = {{i % 2 ? second : first, .25F, 0, 1}};
      const auto decisions = render(recipe, {.view = LiveAssistView::Combined}, retained[i]);
      REQUIRE(decisions->assist_failure.empty());
      REQUIRE(decisions->preview_applied);
      REQUIRE(decisions->Refinement(0));
      addresses[i] = decisions->Refinement(0)->mask;
      for (std::size_t prior = 0; prior < i; ++prior)
        CHECK(addresses[prior] != addresses[i]);
    }
    for (std::size_t i = 0; i < retained.size(); ++i) {
      const auto& mask = *retained[i].decisions()->Refinement(0);
      const auto pixels = read_mask(mask);
      for (const auto pixel : pixels)
        CHECK((pixel != 0) == (i % 2 == 0));
    }
    retained[0].Reset();
    auto recipe = std::make_shared<LivePolicyRead>();
    recipe->policy.classes = {{first, .25F, 0, 1}};
    const auto reused = render(recipe, {.view = LiveAssistView::Combined}, current);
    REQUIRE(reused->assist_failure.empty());
    REQUIRE(reused->Refinement(0));
    CHECK(reused->Refinement(0)->mask == addresses[0]);
  }
  SECTION("Region-authored foreground masks cut lower model classes") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    recipe->policy.classes = {{second, 1.F, 0, 1}};
    auto create = layer;
    create.create_mask = true;
    create.polarity = imaging::AssistPolarity::Amplify;
    create.binding = binding;
    create.domain = geometry.sampled;
    const auto decisions = render_authored_layer(recipe, create);
    CHECK(decisions->authored[0].mask.bounds == imaging::VisualRegion{0, 0, 32, 32});
    for (const auto& candidate : decisions->candidates)
      CHECK_FALSE(candidate.training);
    LiveTrainingSample(completion, decisions).VisitCandidates([](const auto& c) {
      CHECK_FALSE(c.needs_projection());
    });
  }
  SECTION("Color suppression subtracts mask pixels in layer order without changing confidence") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    auto subtract = layer;
    subtract.target = first;
    subtract.binding = binding;
    subtract.domain = imaging::VisualRegion{geometry.sampled.x + 4, geometry.sampled.y + 4, 11, 22};
    recipe->policy.layers = {subtract};
    const auto inspect = [&](bool removed) {
      LiveAnalysisProduct result;
      const auto decisions = render(recipe, {}, result);
      REQUIRE(decisions->assist_failure.empty());
      REQUIRE(decisions->refined);
      const auto& d = decisions->candidates[0];
      CHECK(d.adjusted == d.raw);
      CHECK(d.evidence == 0.F);
      const bool clipped = recipe->policy.layers.front().allow_cutoff;
      CHECK(d.display == (!clipped || !removed));
      const auto& target = decisions->refined->targets[0];
      REQUIRE(target.mask);
      const auto pixels = read_mask(target);
      for (unsigned y = 0; y < target.area.height; ++y)
        for (unsigned x = 0; x < target.area.width; ++x)
          CHECK((pixels[y * target.area.width + x] != 0) ==
                (!clipped || (!removed && x + target.area.x < 15)));
      if (clipped && !removed)
        CHECK(target.bounds == imaging::VisualRegion{4, 4, 11, 22});
    };
    inspect(false);
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    subtract.allow_cutoff = true;
    recipe->policy.layers[0] = subtract;
    inspect(true);
    auto add = subtract;
    add.id = {3};
    add.polarity = imaging::AssistPolarity::Amplify;
    add.mask_operation = imaging::AssistMaskOperation::Add;
    add.strength = 0;
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    recipe->policy.layers.push_back(add);
    inspect(false);
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    std::ranges::reverse(recipe->policy.layers);
    inspect(true);
  }
  SECTION("Region layers create masks without a detection and keep the authored training pixels") {
    focused_mask_case = true;
    auto recipe = std::make_shared<LivePolicyRead>();
    auto create = layer;
    create.id = {7};
    create.target = first;
    create.polarity = imaging::AssistPolarity::Amplify;
    create.mask_operation = imaging::AssistMaskOperation::Add;
    create.create_mask = true;
    create.binding = binding;
    create.domain = imaging::VisualRegion{geometry.sampled.x, geometry.sampled.y, 4, 4};
    const auto decisions = render_authored_layer(recipe, create);
    REQUIRE(decisions->authored[0].mask.bounds == imaging::VisualRegion{0, 0, 4, 4});
    CHECK(decisions->authored[0].layer == create.id);
    CHECK(decisions->authored[0].HasSupport());
    auto absent = decisions->authored[0];
    absent.mask.mask = nullptr;
    CHECK_FALSE(absent.HasSupport());
    for (const auto& candidate : decisions->candidates)
      CHECK(candidate.adjusted == candidate.raw);
    test::ScopedTempDir output("live-authored-mask");
    test::TestNotification saved;
    LiveSampleCollector writer(saved.sink());
    writer.Configure(LiveSampleDestination{output.path().string(),
                                           {},
                                           LiveSaveSize::Capture,
                                           {32, 32},
                                           imaging::resample::ImageResizeMode::Letterbox});
    static_cast<void>(writer.Keep(completion, decisions));
    REQUIRE(saved.Wait([&] { return writer.state().saved == 1 || writer.state().failed; }, 15s));
    REQUIRE(writer.state().failed == 0);
    const auto root = std::filesystem::path(writer.state().segment_path);
    std::ifstream rows(root / "train/000001.jsonl");
    bool found{};
    while (rows.peek() != std::char_traits<char>::eof()) {
      const auto record = test::read_json_line(rows);
      if (record.at("bbox_xyxy") != nlohmann::json{0, 0, 4, 4})
        continue;
      CHECK(record.at("class") == first.name.value);
      CHECK(record.at("area") == 16);
      CHECK_FALSE(record.at("mask_rle").get<std::string>().empty());
      found = true;
    }
    CHECK(found);
    auto remove = create;
    remove.id = {8};
    remove.create_mask = false;
    remove.polarity = imaging::AssistPolarity::Suppress;
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    recipe->policy.layers.push_back(remove);
    LiveAnalysisProduct empty;
    const auto erased = render(recipe, {}, empty);
    REQUIRE(erased->authored.size() == 1);
    CHECK_FALSE(erased->authored[0].mask.bounds.valid());
    CHECK_FALSE(erased->authored[0].HasSupport());
    const LiveTrainingSample sample(completion, erased);
    const LiveTrainingSample::Projection projection(sample, [](const auto&) {});
    CHECK(projection.authored_count() == 0);
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    recipe->policy.layers[0].domain =
        imaging::VisualRegion{geometry.sampled.x + 8, geometry.sampled.y + 8, 4, 4};
    recipe->policy.layers.pop_back();
    LiveAnalysisProduct detected;
    // An overlapping model box is not a usable base for a strict smaller scope.
    REQUIRE(render(recipe, {}, detected)->authored.size() == 1);
    CHECK(detected.decisions()->authored.front().mask.bounds == imaging::VisualRegion{8, 8, 4, 4});
    recipe = std::make_shared<LivePolicyRead>(*recipe);
    recipe->policy.layers.front().allow_cutoff = true;
    CHECK(render(recipe, {}, detected)->authored.empty());
    REQUIRE(detected.decisions()->Refinement(0));
    CHECK(detected.decisions()->Refinement(0)->bounds == imaging::VisualRegion{8, 8, 4, 4});
  }
  SECTION("Live layers refine rendered masks and boxes independently of overlay visibility") {
    auto recipe = std::make_shared<LivePolicyRead>();
    recipe->inherited_confidence = 1.F;
    recipe->policy.classes = {{first, .5F}};
    LiveAssistLayer refinement{.id = {9}, .target = first};
    refinement.name = "Center refinement";
    refinement.detection_domain = true;
    refinement.mask_operation = imaging::AssistMaskOperation::Replace;
    refinement.recipe.connected = true;
    refinement.recipe.brush_radius = 3;
    refinement.recipe.brush_hardness = 1;
    refinement.recipe.seeds = {
      {imaging::AssistSeedOperation::Add, 12, 12, imaging::AssistSeedShape::Brush}};
    recipe->policy.layers.push_back(refinement);
    LiveAssistPreview preview{.view = LiveAssistView::Layer, .layer = {9}, .hidden = {{9}}};
    auto read = retained_draw(recipe, preview, {});
    const auto decisions = current.decisions();
    REQUIRE(decisions->refined);
    REQUIRE(decisions->candidates[0].display_box);
    CHECK(*decisions->candidates[0].display_box == std::array<float, 4>{9, 9, 16, 16});
    CHECK(decisions->candidates[0].display);
    CHECK(decisions->candidates[3].duplicate);
    const auto& semantic = read.plane(1).plane();
    std::array<std::uint8_t, 4> center{}, outside{};
    read.plane(1).context().Bind();
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(center.data(),
                   reinterpret_cast<const void*>(semantic.data +
                                                 12 * semantic.descriptor.pitch_bytes + 12 * 4),
                   4, cudaMemcpyDeviceToHost));
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(outside.data(),
                   reinterpret_cast<const void*>(semantic.data +
                                                 24 * semantic.descriptor.pitch_bytes + 24 * 4),
                   4, cudaMemcpyDeviceToHost));
    CHECK(center[3] != 0);
    CHECK(outside[3] == 0);
    const auto original = completion->candidates()->regions()[0].Instance(0);
    std::uint8_t raw{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(
        &raw, static_cast<const std::uint8_t*>(original.mask) + 24 * original.placement.width + 24,
        1, cudaMemcpyDeviceToHost));
    CHECK(raw != 0);
    preview.hidden.clear();
    LiveAnalysisProduct shown;
    const auto next = render(recipe, preview, shown);
    CHECK(next->candidates == decisions->candidates);
    CHECK(initial->candidates[0].display_box == std::optional{original.box});
  }
  SECTION("Direct and transferred held draws preserve exact pixels and reuse sparse selections") {
    auto simple = std::make_shared<LivePolicyRead>();
    simple->policy.classes = {{first, 1.F}, {second, 1.F}};
    const auto backend = gpu::cuda_image_copy_backend();
    gpu::DeviceContext isolated(0, backend);
    CUcontext caller{}, origin{};
    REQUIRE(cuCtxGetCurrent(&caller) == CUDA_SUCCESS);
    gpu::DeviceContext primary(0, backend, gpu::DeviceContextMode::PrimaryInterop);
    primary.Bind();
    REQUIRE(cuCtxGetCurrent(&origin) == CUDA_SUCCESS);
    REQUIRE(caller);
    REQUIRE(origin);
    REQUIRE(origin != caller);
    std::array<std::vector<std::uint8_t>, 2> reference;
    for (const auto destination : {0, 1, 2}) {
      const int device = destination == 2 ? 1 : 0;
      if (device >= test::checked_cuda_device_count())
        continue;
      const auto mode = destination == 1 ? gpu::DeviceContextMode::Isolated
                                         : gpu::DeviceContextMode::PrimaryInterop;
      HeldReceiverFixture target{mode, device};
      LiveAnalysisProduct result;
      gpu::BorrowedImageProductReadView old_read;
      {
        HeldDrawingCounts submitted;
        old_read = target.Render(selected, result, simple, {}, {}, {}, std::array{origin, caller});
        REQUIRE(old_read.valid());
        CHECK(submitted.planes == (destination == 0 ? 2 : 4));
        submitted.CheckImageCopies(destination);
        CHECK(submitted.geometry_uploads == 1);
      }
      HeldDrawingCounts repeated;
      auto second_read =
          target.Render(selected, result, simple, {}, {}, {}, std::array<CUcontext, 2>{});
      REQUIRE(old_read.valid());
      REQUIRE(second_read.valid());
      CHECK(second_read.plane(0).plane().allocation != old_read.plane(0).plane().allocation);
      CHECK(repeated.planes == 2);
      repeated.CheckImageCopies(destination);
      CHECK(repeated.geometry_uploads == 0);
      CHECK(result.completion() == completion);
      std::stop_source cancel;
      cancel.request_stop();
      REQUIRE_THROWS_WITH(target.Render(selected, result, simple, {}, {}, cancel.get_token(),
                                        std::array{origin, caller}),
                          "Held Live render cancelled");
      for (std::size_t index = 0; index < reference.size(); ++index) {
        const auto pixels = target.Pixels(old_read.plane(index).plane());
        CHECK(pixels == target.Pixels(second_read.plane(index).plane()));
        if (destination == 0)
          reference[index] = pixels;
        else
          CHECK(pixels == reference[index]);
      }
      if (destination == 0) {
        second_read = {};
        REQUIRE(target.Render(selected, result, policy, {}, {}, {}, std::array{origin, caller})
                    .valid());
        test::ScopedTestStream stream(0);
        const auto next = LiveAnalysisFixture::WhitePixelCompletion(
            {9, 1}, {4, 4}, stream.get(), completion->execution(),
            std::make_shared<LivePolicyCompiler>(), simple);
        LiveAnalysisProduct replacement;
        LiveAnalysisFixture::Display(replacement, next, simple);
        REQUIRE(target.Render(replacement, result, simple, {}, {}, {}, std::array{origin, caller})
                    .valid());
        CHECK(result.completion() == next);
        for (std::size_t index = 0; index < reference.size(); ++index)
          CHECK(target.Pixels(old_read.plane(index).plane()) == reference[index]);
      }
      bool closed{};
      on_held_caller_stack(caller, origin, [&] { closed = target.renderer.Close(); });
      REQUIRE(closed);
    }
    // The opaque receiver leaves the lower native origin untouched. Refusal
    // precedes any receiver allocation, launch, read or settlement.
    using gpu::test_support::FakeImageBackend;
    auto opaque = std::make_shared<FakeImageBackend>();
    HeldReceiverFixture foreign(gpu::DeviceContextMode::PrimaryInterop, 0, opaque);
    opaque->FailPersistently(FakeImageBackend::FailurePoint::AllocatePlane);
    LiveAnalysisProduct result;
    const auto refuse = [&] {
      static_cast<void>(foreign.Render(selected, result, simple, {}, {}, {}));
    };
    const auto binds = opaque->contexts_bound.load(), settlements = opaque->synchronized.load();
    REQUIRE_THROWS_WITH(on_held_caller_stack(origin, caller, refuse),
                        "source and receiver use different image backends");
    REQUIRE_THROWS_WITH(on_held_caller_stack(nullptr, nullptr, refuse),
                        "source and receiver use different image backends");
    CHECK(opaque->contexts_bound == binds);
    CHECK(opaque->planes_allocated == 0);
    CHECK(opaque->synchronized == settlements);
    bool closed{};
    on_held_caller_stack(nullptr, nullptr, [&] { closed = foreign.renderer.Close(); });
    REQUIRE(closed);
    for (const bool lose_restore : {false, true}) {
      CAPTURE(lose_restore);
      test::ScopedTestStream stream(0);
      const auto next = LiveAnalysisFixture::WhitePixelCompletion(
          {10, 1}, {4, 4}, stream.get(), completion->execution(),
          std::make_shared<LivePolicyCompiler>(), simple);
      LiveAnalysisProduct independent;
      LiveAnalysisFixture::Display(independent, next, simple);
      HeldReceiverFixture transfer(gpu::DeviceContextMode::Isolated);
      auto spare = transfer.receiver.AcquireOutput();
      HeldDrawingCounts partial;
      partial.fail_second_copy = true;
      partial.restore_target = lose_restore ? caller : nullptr;
      std::exception_ptr unproved;
      try {
        on_held_caller_stack(origin, caller, [&] {
          static_cast<void>(transfer.Render(independent, result, simple, {}, {}, {}));
        });
      } catch (const gpu::ImageStreamExecutionFailure& error) {
        CHECK(std::string_view(error.what()).starts_with("copy same-device image"));
        unproved = std::current_exception();
        if (lose_restore) {
          CHECK(gpu::is_image_execution_failure(error.primary()));
          REQUIRE(error.secondary());
          try {
            std::rethrow_exception(error.secondary());
          } catch (const gpu::CudaContextFailure& restore) {
            CHECK(restore.terminal());
          }
        }
      }
      REQUIRE(unproved);
      std::vector<std::exception_ptr> causes;
      const auto visit = [&](this auto& self, const std::exception_ptr& cause) -> void {
        if (!cause)
          return;
        try {
          std::rethrow_exception(cause);
        } catch (const gpu::ImageFailure& combined) {
          self(combined.primary());
          self(combined.secondary());
        } catch (...) {
          causes.push_back(cause);
        }
      };
      visit(unproved);
      REQUIRE(causes.size() == (lose_restore ? 3 : 2));
      CHECK(common::types::exception_message(causes[0], {}, {})
                .starts_with("copy same-device image"));
      CHECK(common::types::exception_message(causes[1], {}, {})
                .starts_with("synchronize image stream"));
      CHECK(partial.direct_copies == 2);
      REQUIRE(partial.receiver_stream);
      CHECK(partial.refused_settlements == 1);
      CHECK(partial.refused_restores == (lose_restore ? 1U : 0U));
      partial.restore_target = nullptr;
      REQUIRE_THROWS_WITH(transfer.receiver.AcquireOutput(),
                          "image product retains an unsettled source");
      const auto redraw = [&] {
        transfer.renderer.Render(transfer.receiver, spare, independent, result, simple, {}, {}, {});
      };
      REQUIRE_THROWS_WITH(on_held_caller_stack(origin, caller, redraw),
                          lose_restore ? "Selected Live producer is unavailable"
                                       : "image product storage is quarantined");
      spare = {};
      auto retained = transfer.receiver.Retire(unproved);
      CHECK_FALSE(retained.safe_to_destroy);
      REQUIRE(retained.custody.valid());
      CHECK(retained.failure == unproved);
      closed = false;
      on_held_caller_stack(origin, caller, [&] { closed = transfer.renderer.Close(); });
      CHECK(closed == !lose_restore);
      CUcontext owner{};
      REQUIRE(cuPointerGetAttribute(&owner, CU_POINTER_ATTRIBUTE_CONTEXT,
                                    partial.submitted_copy.srcDevice) == CUDA_SUCCESS);
      CHECK(owner == origin);
      REQUIRE(cuPointerGetAttribute(&owner, CU_POINTER_ATTRIBUTE_CONTEXT,
                                    partial.submitted_copy.dstDevice) == CUDA_SUCCESS);
      CHECK(owner == partial.submitted_copy.dstContext);
    }
  }
  if (focused_mask_case)
    return;
  auto off = render(policy, {}, current);
  REQUIRE(off->assist_failure.empty());
  CHECK_FALSE(off->preview_applied);
  const auto baseline = off->candidates;
  CHECK(baseline[0].evidence == 0.F);
  CHECK(baseline[0].adjusted == baseline[0].raw);
  CHECK(baseline[0].training);
  CHECK(baseline[0].display);
  CHECK(baseline[1].evidence == 0.F);
  CHECK(baseline[1].adjusted == baseline[1].raw);
  CHECK(baseline[1].background);
  CHECK(baseline[1].collect);
  CHECK_FALSE(baseline[1].training);
  CHECK(baseline[2].raw == baseline[2].adjusted);
  CHECK(baseline[2].evidence == 0.F);
  CHECK(baseline[2].display);
  for (std::size_t i = 0; i < baseline.size(); ++i) {
    CHECK(baseline[i].region == initial->candidates[i].region);
    CHECK(baseline[i].candidate == initial->candidates[i].candidate);
    CHECK(baseline[i].candidate == i);
    CHECK(baseline[i].class_reference == categories[i]);
    CHECK(baseline[i].evidence_available);
  }
  for (std::size_t i = 3; i < categories.size(); ++i) {
    auto repeated = baseline[categories[i]];
    repeated.candidate = static_cast<std::uint32_t>(i);
    if (categories[i] == 0) {
      repeated.duplicate = true;
      repeated.display = repeated.training = repeated.collect = false;
    }
    CHECK(baseline[i] == repeated);
  }
  const LiveAssistPreview show{LiveAssistView::Layer, {1}};
  const auto refused_preview = [&](LiveAssistPreview preview, std::string_view reason) {
    const auto rejected = render(policy, preview, current);
    CHECK_FALSE(rejected->preview_applied);
    CHECK(rejected->assist_failure == reason);
    CHECK(rejected->candidates == baseline);
  };
  auto retargeted = std::make_shared<LivePolicyRead>(*policy);
  retargeted->policy.layers.front().target = second;
  auto retargeted_preview = render(retargeted, show, current);
  CHECK(retargeted_preview->preview_applied);
  CHECK(retargeted_preview->assist_failure.empty());
  retargeted = std::make_shared<LivePolicyRead>(*retargeted);
  retargeted->policy.layers.front().target = LiveClassKey{99, {"absent"}};
  CHECK(render(retargeted, show, current)->assist_failure ==
        "Requested Live preview class is unavailable");
  const auto combined = render(policy, {LiveAssistView::Combined}, current);
  CHECK(combined->preview_applied);
  CHECK(combined->assist_failure.empty());
  CHECK(combined->candidates == baseline);
  refused_preview({LiveAssistView::Layer, {99}}, "Requested Live preview layer is unavailable");
  // Refusal inside the combined workspace submission also retries evidence by itself.
  refused_preview({LiveAssistView::Layer, {1}, 2.F}, "invalid image assist preview");
  // Retained previews grow independently of mask storage, preserving the edited
  // masks and every reader when display concurrency exceeds the former limit.
  auto preview_only = std::make_shared<LivePolicyRead>(*policy);
  for (auto& l : preview_only->policy.layers) {
    l.mask_operation = imaging::AssistMaskOperation::None;
    l.polarity = imaging::AssistPolarity::Amplify;
  }
  std::array<LiveAnalysisProduct, 4> pins;
  for (auto& pin : pins) {
    const auto displayed = render(preview_only, show, pin);
    REQUIRE(displayed->preview_applied);
    for (const auto& d : displayed->candidates)
      CHECK(d.raw == d.adjusted);
  }
  const auto expanded = render(policy, show, current);
  CHECK(expanded->preview_applied);
  CHECK(expanded->assist_failure.empty());
  CHECK(expanded->candidates == baseline);
  for (const auto& pin : pins) {
    REQUIRE(pin.decisions());
    CHECK(pin.decisions()->preview_applied);
    CHECK(pin.decisions()->assist_failure.empty());
  }
  pins.front().Reset();
  REQUIRE(render(policy, show, current)->preview_applied);
  current.Reset();
  for (auto& pin : pins)
    pin.Reset();
  for (std::size_t failed = 0; failed < 2; ++failed) {
    auto invalid = std::make_shared<LivePolicyRead>(*policy);
    invalid->policy.layers[failed].recipe.color.swatch.saturation = 2;
    const auto& healthy = policy->policy.layers[1 - failed];
    LiveAnalyzedInput unfinished{.completion = completion};
    const auto& origin = *unfinished.origin();
    LiveDecisionWorker evaluator(origin.device, origin.execution, origin.release);
    evaluator.Evaluate(unfinished, invalid, {}, {++revision, {LiveAssistView::Layer, healthy.id}});
    const auto result = unfinished.decisions;
    REQUIRE(result);
    REQUIRE(result->preview_applied);
    CHECK_FALSE(result->assist_failure.empty());
    CHECK_FALSE(result->refinement_complete);
    CHECK_FALSE(unfinished.HasFinalDecisions());
    const auto previous = current.decisions();
    CHECK_THROWS_AS(renderer.Render(selected, current, invalid,
                                    {++revision, {LiveAssistView::Layer, healthy.id}}, {}, {}),
                    std::invalid_argument);
    CHECK(current.decisions() == previous);
    for (std::size_t i = 0; i < categories.size(); ++i) {
      auto expected = baseline[i];
      if (expected.class_reference == static_cast<std::int32_t>(failed)) {
        expected.evidence_available = false;
        expected.evidence = 0;
        expected.adjusted = expected.raw;
        // Inference facts remain inspectable after an edit fails, but this partial
        // decision cannot replace the final image or its annotations.
        expected.duplicate = i >= 3;
        expected.collect = expected.background && !expected.duplicate;
        if (expected.duplicate)
          expected.display_box.reset();
        else
          expected.display_box = completion->candidates()->regions()[0].Instance(i).box;
      }
      CAPTURE(failed, i, result->candidates[i].display_box, expected.display_box,
              result->candidates[i].duplicate, expected.duplicate);
      CHECK(result->candidates[i] == expected);
    }
    current.Reset();
  }
  CHECK(completion->initial() == initial);
  CHECK(initial->candidates[0].adjusted == initial->candidates[0].raw);
  CHECK(initial->candidates[1].adjusted == initial->candidates[1].raw);
}

TEST_CASE(
    "Model warm-up follows the installed provider across stationary input, display changes and "
    "replacement",
    "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool replacement_primed = GENERATE(false, true);
  StartupOwner commands;
  auto config = commands.AnalyzerConfiguration();
  config.analysis_slots = config.composite_slots = 1;
  std::atomic<cudaError_t> physical{cudaSuccess};
  const auto device = observed_cuda_device(physical);
  auto release = std::make_shared<LiveCudaReleaseStatus>(device);
  test::TestNotification changed;
  std::array<std::atomic_uint, 9> observations{};
  std::array<std::atomic_bool, 9> refused{};
  config.detection_completed = [&](auto result) {
    refused.at(result->frame().sequence) = !result->initial() && !result->candidates() &&
                                           !result->refusal().empty() &&
                                           bool(result->image().custody);
    ++observations.at(result->frame().sequence);
    changed.notify();
  };
  LivePerformanceTracker metrics;
  LiveAnalyzerWorker analyzer(config, changed.sink(), device, &metrics);
  auto stream = std::make_shared<test::ScopedTestStream>(0);
  test::TestGate working("busy reused provider"), newer("newer input queued"),
      replacing("newly installed provider"), warmed("first result after replacement");
  test::ScopedTestCleanup stop([&] {
    working.Release();
    newer.Release();
    replacing.Release();
    warmed.Release();
    analyzer.stop();
    refuse_allocation = RefuseAllocation::None;
  });
  const auto wait_result = [&](std::uint64_t sequence) {
    REQUIRE(changed.Wait(
        [&] {
          auto result = analyzer.latest_completed();
          return result.source() && result.source()->frame.sequence == sequence;
        },
        10s));
  };
  unsigned installations{};
  std::atomic_uint submissions{};
  analyzer.replace(single_model([&](auto executor, std::stop_token) {
                     ++installations;
                     return std::make_shared<PlaneTestProvider>(
                         executor.native_handle, PlaneInputs{.submitted = [&](LiveFrameId id) {
                           ++submissions;
                           if (id.sequence == 1 || id.sequence == 3)
                             refuse_allocation = RefuseAllocation::CompactCopy;
                           if (id.sequence == 6)
                             working.ArriveAndWait();
                           if (id.sequence == 7)
                             newer.ArriveAndWait();
                         }});
                   }),
                   release);
  REQUIRE(changed.Wait([&] { return analyzer.state().phase == LiveModelPhase::Ready; }, 10s));
  refuse_allocation = RefuseAllocation::PortableHost;
  auto first_offer = single_pixel_input(stream, 1);
  analyzer.offer(first_offer);
  REQUIRE(changed.Wait([&] { return !analyzer.state().error.empty(); }, 10s));
  CHECK(submissions == 0);
  CHECK(observations[1] == 0);
  CHECK(metrics.snapshot().inference_samples == 0);
  analyzer.offer(std::move(first_offer));
  REQUIRE(changed.Wait([&] { return observations[1].load() == 1; }, 10s));
  CHECK(refused[1]);
  CHECK(metrics.snapshot().inference_samples == 1);
  CHECK(metrics.snapshot().total_samples == 0);
  analyzer.offer(single_pixel_input(stream, 2));
  wait_result(2);
  const auto healthy = metrics.snapshot();
  CHECK(analyzer.state().error.empty());
  CHECK(healthy.inference_samples == 2);
  CHECK(healthy.total_samples == 1);
  CHECK(healthy.detection_fps == 0);
  const auto initial = analyzer.latest_completed().decisions->policy;
  auto receipt = std::make_shared<LivePolicyRead>();
  ++receipt->edit_revision;
  analyzer.configure_policy(receipt);
  REQUIRE(changed.Wait(
      [&] {
        auto d = analyzer.latest_completed().decisions;
        return d && d->request == receipt;
      },
      10s));
  CHECK(analyzer.latest_completed().decisions->policy == initial);
  CHECK(metrics.snapshot() == healthy);
  CHECK(observations[2] == 1);
  {
    auto first = analyzer.latest_completed().completion;
    REQUIRE((first && first->initial()));
    const std::weak_ptr<const LiveDetectionCompletion> first_completion = first;
    const std::weak_ptr<const LiveCandidateProduct> previous = first->candidates();
    auto locked = previous.lock();
    REQUIRE(locked);
    CHECK(locked == first->candidates());
    const auto* slot = locked.get();
    analyzer.offer(single_pixel_input(stream, 3));
    REQUIRE(changed.Wait([&] { return observations[3].load() == 1; }, 10s));
    REQUIRE(refused[3]);
    CHECK(analyzer.latest_completed().completion == first);
    analyzer.offer(single_pixel_input(stream, 4));
    wait_result(4);
    const auto recovered = analyzer.latest_completed().completion;
    REQUIRE((recovered && recovered->initial()));
    CHECK(recovered->candidates() != locked);
    CHECK(recovered->initial()->candidates.size() == 1);
    first.reset();
    CHECK(first_completion.expired());
    CHECK(previous.lock() == locked);
    CHECK(locked->frame() == LiveFrameId{1, 2});
    std::unique_ptr<gpu::PinnedHostBuffer> scratch;
    CHECK(locked->regions().front().masks.Read(0, scratch).contains(0, 0, 1, 1));
    CHECK(observations[2] == 1);
    CHECK(observations[3] == 1);
    CHECK(observations[4] == 1);
    CHECK(metrics.snapshot().inference_samples == healthy.inference_samples + 2);
    CHECK(metrics.snapshot().total_samples == healthy.total_samples + 1);
    auto next = single_pixel_input(stream, 5);
    const auto dropped = metrics.snapshot().model_dropped;
    analyzer.offer(next);
    REQUIRE(changed.Wait([&] { return metrics.snapshot().model_dropped == dropped + 1; }, 10s));
    CHECK(analyzer.latest_completed().completion == recovered);
    CHECK(observations[5] == 0);
    auto mask = locked->regions().front().masks;
    const std::weak_ptr<const void> old_device = mask.storage.custody;
    locked.reset();
    REQUIRE(previous.expired());
    analyzer.offer(next);
    REQUIRE(changed.Wait([&] { return metrics.snapshot().model_dropped == dropped + 2; }, 10s));
    CHECK(mask.Read(0, scratch).contains(0, 0, 1, 1));
    mask = {};
    analyzer.offer(std::move(next));
    wait_result(5);
    const auto reused = analyzer.latest_completed().completion;
    REQUIRE((reused && reused->candidates()));
    CHECK(reused->candidates().get() == slot);
    CHECK(reused->candidates()->frame() == LiveFrameId{1, 5});
    CHECK_FALSE(previous.lock());
    CHECK(old_device.expired());
    CHECK(observations[5] == 1);
  }
  analyzer.configure(false, {});
  analyzer.reset_input();
  analyzer.configure(true, {});
  analyzer.offer(single_pixel_input(stream, 6));
  REQUIRE(working.WaitEntered(10s));
  analyzer.offer(single_pixel_input(stream, 7));
  working.Release();
  REQUIRE(newer.WaitEntered(10s));
  wait_result(6);
  analyzer.replace(single_model([&](auto executor, std::stop_token) {
                     ++installations;
                     auto replacement = std::make_shared<PlaneTestProvider>(
                         executor.native_handle, PlaneInputs{.submitted = [&](LiveFrameId id) {
                           if (id.sequence == 7)
                             replacing.ArriveAndWait();
                           if (id.sequence == 8)
                             warmed.ArriveAndWait();
                         }});
                     replacement->startup_primed = replacement_primed;
                     return replacement;
                   }),
                   release);
  newer.Release();
  REQUIRE(replacing.WaitEntered(10s));
  analyzer.offer(single_pixel_input(stream, 8));
  replacing.Release();
  REQUIRE(warmed.WaitEntered(10s));
  if (replacement_primed)
    wait_result(7);
  else
    CHECK_FALSE(analyzer.latest_completed().source());
  warmed.Release();
  wait_result(8);
  CHECK(installations == 2U);
  CHECK(observations[2] == 1);
  CHECK(observations[6] == 1);
  CHECK(observations[7] >= 1);
  CHECK(observations[8] == 1);
}

TEST_CASE("Forward clocks span the joined detector only and retain capture failure order",
          "[live][cuda][planes]") {
  // 100 ns of preparation and a long trailing selection are outside the
  // product span. Changing postprocessing shifts neither detector endpoint.
  for (std::uint64_t trailing : {0U, 20000U}) {
    for (std::uint64_t callback_delay : {0U, 310U}) {
      runtime::DetectorExecution span;
      const auto device = 1450 + trailing;
      const auto host = 2450 + trailing + callback_delay;
      REQUIRE(span.include(runtime::DetectorExecution::Correlate(1120, 1360, device, host)));
      REQUIRE(span.include(runtime::DetectorExecution::Correlate(1100, 1240, device, host)));
      CHECK(span.begin_ns == 2100 + callback_delay);
      CHECK(span.end_ns == 2360 + callback_delay);
      CHECK(span.begin_estimated());
      CHECK(span.end_estimated());
      CHECK(span.end_ns - span.begin_ns == 260);
      CHECK_FALSE(span.duration_estimated());
      REQUIRE(span.include({1900, 2110}));
      CHECK_FALSE(span.begin_estimated());
      CHECK(span.end_estimated());
      CHECK(span.duration_estimated());
      REQUIRE(span.include({2300, 3000}));
      CHECK_FALSE(span.end_estimated());
      CHECK_FALSE(span.duration_estimated());
    }
  }
  runtime::DetectorExecution skewed = runtime::DetectorExecution::Correlate(1100, 1240, 1450, 2450);
  REQUIRE(skewed.include(runtime::DetectorExecution::Correlate(1120, 1360, 1450, 2760)));
  CHECK(skewed.duration_estimated());
  CHECK_FALSE(runtime::DetectorExecution::Correlate(1100, 1240, 1450, 0).valid());
  CHECK_FALSE(runtime::DetectorExecution::Correlate(123, 200, 199, 300).valid());
  const auto original = std::make_exception_ptr(std::invalid_argument("output mapping"));
  const auto cleanup =
      std::make_exception_ptr(runtime::CudaOperationError(cudaErrorIllegalAddress, "cleanup"));
  CHECK_THROWS_AS(runtime::finish_capture(original, {}, runtime::runtime_physical_failure),
                  std::invalid_argument);
  try {
    runtime::finish_capture(original, cleanup, runtime::runtime_physical_failure);
    FAIL("Independent cleanup failure was lost");
  } catch (const gpu::ImageStreamExecutionFailure& failed) {
    CHECK(failed.primary() == original);
    CHECK(failed.secondary() == cleanup);
    CHECK(runtime::runtime_physical_failure(std::current_exception()) == cudaErrorIllegalAddress);
  }
}

auto single_detection_planes(runtime::AnalysisAnnotationStorage& output, cudaStream_t stream) {
  auto planes = test::allocate_cuda_test_object<std::array<std::uint64_t, 8>>();
  MMLTK_REQUIRE_CUDA(cudaMemsetAsync(planes.get(), 0, sizeof(*planes), stream));
  output.value_capacity = 1;
  std::size_t bytes{};
  runtime::visit_analysis_planes(
      output, [&]<std::meta::info>(runtime::AnalysisPlaneRule rule, auto& plane) {
        if (rule.head != runtime::AnalysisPlaneHead::Required &&
            rule.head != runtime::AnalysisPlaneHead::Colors)
          return;
        plane = rule.describe({1}, reinterpret_cast<std::uintptr_t>(planes.get()) + bytes);
        bytes += plane.capacity_bytes;
      });
  REQUIRE(bytes <= sizeof(*planes));
  return planes;
}

TEST_CASE(
    "A host dependency in the second Live crop retires the entire proposed graph and preserves "
    "final inputs",
    "[live][cuda][planes][dma_capture]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool mixed = GENERATE(false, true);
  test::ScopedTestStream first(0), second(0);
  const std::array streams{first.get(), second.get()};
  auto producer = std::make_shared<test::ScopedTestStream>(0);
  const auto original = single_pixel_input(producer, 1, {}, {1, 1, 1, 1});
  auto frame = std::make_shared<DeviceFrameView>(*original);
  auto pixels = test::allocate_cuda_test_object<std::array<std::uint8_t, 6>>();
  frame->pixels = frame->allocation_base = reinterpret_cast<CUdeviceptr>(pixels.get());
  frame->pitch_bytes = frame->allocation_bytes = 6;
  frame->width = frame->region.width = frame->allocation_extent.width =
      frame->initialized_extent.width = 2;
  frame->capture.sampled.width = frame->capture.source_extent.width = 2;
  frame->capture.crop_regions = {{0, 0, 1, 1}, {1, 0, 1, 1}};
  MMLTK_REQUIRE_CUDA(cudaMemsetAsync(pixels.get(), 255, 6, producer->get()));
  MMLTK_REQUIRE_CUDA(cudaEventRecord(frame->ready, producer->get()));
  REQUIRE(frame->valid());
  auto tensors = test::allocate_cuda_test_object<std::array<float, 6>>();
  auto half_input = test::allocate_cuda_test_object<std::array<std::uint16_t, 12>>();

  struct Scratch {
    cudaGraph_t graph{};
    std::int64_t host{-1};
    std::shared_ptr<std::int64_t> count = test::allocate_cuda_test_object<std::int64_t>();

    ~Scratch() {
      if (graph)
        static_cast<void>(cudaGraphDestroy(graph));
    }
  };

  std::array<std::weak_ptr<Scratch>, 2> scratch;
  std::array<std::shared_ptr<runtime::AnalysisProvider>, 2> providers;
  std::array<runtime::AnalysisAnnotationStorage, 2> output;
  const std::array planes{single_detection_planes(output[0], first.get()),
                          single_detection_planes(output[1], first.get())};
  REQUIRE(planes[0].get() != planes[1].get());
  unsigned captured{};
  bool executed{}, host_dependency = true;
  for (unsigned i = 0; i < 2; ++i) {
    auto provider = std::make_shared<PlaneTestProvider>(
        reinterpret_cast<std::uintptr_t>(streams[i]), PlaneInputs{.empty = true});
    provider->binding = {.tensor = {reinterpret_cast<float*>(tensors.get()) + 3 * i,
                                    3 * sizeof(float),
                                    {4, {1, 3, 1, 1}}},
                         .stddev = {1, 1, 1}};
    if (i && mixed)
      provider->binding = {.tensor = {half_input.get(),
                                      sizeof(*half_input),
                                      {4, {1, 3, 2, 2}},
                                      runtime::RuntimeElementType::Float16},
                           .stddev = {.5F, .5F, .5F}};
    output[i].source_region = {i, 0, 1, 1};
    provider->capture = [&, i](runtime::AnalysisAnnotationStorage destination) {
      auto data = std::make_shared<Scratch>();
      scratch[i] = data;
      ++captured;
      const auto stream = streams[i];
      MMLTK_REQUIRE_CUDA(cudaStreamBeginCapture(stream, cudaStreamCaptureModeThreadLocal));
      MMLTK_REQUIRE_CUDA(cudaMemsetAsync(data->count.get(), 0, sizeof(std::int64_t), stream));
      if (i && host_dependency)
        MMLTK_REQUIRE_CUDA(cudaLaunchHostFunc(
            stream, [](void* address) { *static_cast<bool*>(address) = true; }, &executed));
      MMLTK_REQUIRE_CUDA(cudaStreamEndCapture(stream, &data->graph));
      destination.count.PublishPending(data->count.get(), &data->host, data, 1);
      const auto definition = reinterpret_cast<std::uintptr_t>(data->graph);
      return runtime::CapturedAnalysis{definition, definition, data, std::move(destination)};
    };
    providers[i] = std::move(provider);
  }
  LiveGpuPipeline pipeline;
  for (unsigned generation : {1U, 1U, 2U}) {
    REQUIRE(pipeline.Prepare(frame, generation, 0, providers, streams, output));
    CHECK(captured == generation * 2);
    CHECK(scratch[0].expired());
    CHECK(scratch[1].expired());
    CHECK_FALSE(pipeline.Captured());
    CHECK_FALSE(pipeline.CanPublish(frame));
    CHECK_FALSE(pipeline.facts().reason.empty());
    pipeline.Submit(*frame, streams);
    for (const auto stream : streams)
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream));
    std::array<float, 6> actual{};
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(actual.data(), tensors.get(), sizeof(actual), cudaMemcpyDeviceToHost));
    CHECK(std::ranges::all_of(std::span(actual).first(mixed ? 3U : 6U),
                              [](float value) { return value == 1.F; }));
    if (mixed) {
      std::array<std::uint16_t, 12> normalized{};
      MMLTK_REQUIRE_CUDA(cudaMemcpy(normalized.data(), half_input.get(), sizeof(normalized),
                                    cudaMemcpyDeviceToHost));
      // White input divided by 0.5 is exactly 2 in IEEE binary16.
      CHECK(std::ranges::all_of(normalized, [](std::uint16_t value) { return value == 0x4000U; }));
    }
    CHECK_FALSE(executed);
  }
  // A fully capturable slot reads one scalar from each crop, including empty products.
  host_dependency = false;
  REQUIRE(pipeline.Prepare(frame, 2, 1, providers, streams, output));
  REQUIRE(pipeline.Captured());
  {
    runtime::AnalysisActivity activity;
    const runtime::AnalysisActivity::Scope recording(&activity);
    pipeline.Submit(*frame, streams);
    REQUIRE(pipeline.Finish(output).valid());
    CHECK(activity.count_readback_bytes == output.size() * sizeof(std::int64_t));
  }
  const auto* second_count = output[1].count.device_view();
  REQUIRE(second_count);
  for (auto& product : output) {
    CHECK_FALSE(product.count.pending());
    CHECK(product.count.value() == 0);
    product.count.Reset();
  }
  {
    const auto branch = scratch[1].lock();
    REQUIRE(branch);
    pipeline.Submit(*frame, streams);
    MMLTK_REQUIRE_CUDA(
        cudaMemsetAsync(branch->count.get(), 0xff, sizeof(std::int64_t), first.get()));
    LiveCandidateProduct::CropFailures failures{};
    REQUIRE(pipeline.Finish(output, failures).valid());
    CHECK(failures[0] == nullptr);
    CHECK(failures[1] != nullptr);
    CHECK_FALSE(output[0].count.pending());
    for (auto& product : output)
      product.count.Reset();
  }
  {
    const test::ScopedTestCleanup clear([] { refuse_count_readback = nullptr; });
    refuse_count_readback = second_count;
    runtime::AnalysisActivity activity;
    const runtime::AnalysisActivity::Scope recording(&activity);
    pipeline.Submit(*frame, streams);
    try {
      static_cast<void>(pipeline.Finish(output));
      FAIL("The second count readback failure was lost");
    } catch (const gpu::CudaError& failure) {
      CHECK(failure.status() == cudaErrorInvalidResourceHandle);
    }
    CHECK(activity.count_readback_bytes == sizeof(std::int64_t));
    for (const auto& branch : scratch)
      CHECK_FALSE(branch.expired());
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(first.get()));
  }
  // Once an output capture is attempted, ordinary model, allocation and
  // incomplete-result failures cannot turn into an unsupported route.
  auto failing = std::static_pointer_cast<PlaneTestProvider>(providers[1]);
  failing->capture = [](auto) -> runtime::CapturedAnalysis {
    throw std::bad_alloc{};
  };
  CHECK_THROWS_AS(pipeline.Prepare(frame, 3, 0, providers, streams, output), std::bad_alloc);
  failing->capture = [](auto) -> runtime::CapturedAnalysis {
    throw std::invalid_argument("missing plane");
  };
  CHECK_THROWS_AS(pipeline.Prepare(frame, 4, 0, providers, streams, output), std::invalid_argument);
  failing->capture = [](auto) {
    return runtime::CapturedAnalysis{};
  };
  CHECK_THROWS_AS(pipeline.Prepare(frame, 5, 0, providers, streams, output), std::runtime_error);
  failing->capture = [](auto) {
    return runtime::CapturedAnalysis{.refusal = "Unsupported selection node"};
  };
  REQUIRE(pipeline.Prepare(frame, 6, 0, providers, streams, output));
  CHECK(pipeline.facts().reason == "Unsupported selection node");
  // Rebinding the published source to final input storage would turn the
  // transform into an unordered destructive resize. Admission must fail.
  frame->pixels = frame->allocation_base = reinterpret_cast<CUdeviceptr>(tensors.get());
  REQUIRE_THROWS_AS(pipeline.Prepare(frame, 2, 0, providers, streams, output),
                    std::invalid_argument);
  const auto captured_before_close = captured;
  for (const auto operation :
       {LiveReleaseFault::Operation::Event, LiveReleaseFault::Operation::Allocation}) {
    LiveReleaseFault fault(operation);
    REQUIRE(pipeline.Close() == LiveReleaseFault::failure);
    REQUIRE(fault.identity());
    REQUIRE(pipeline.Close() == LiveReleaseFault::failure);
    CHECK(fault.attempts() == 2);
    if (operation == LiveReleaseFault::Operation::Event)
      CHECK(fault.calls(LiveReleaseFault::Operation::Allocation) == 0);
  }
  REQUIRE(pipeline.Close() == cudaSuccess);
  CHECK(captured == captured_before_close);
}

TEST_CASE("Live device qualification compares selected planes and trusts only the issued source",
          "[live][cuda][planes][dma_capture]") {
  MMLTK_SKIP_IF_NO_CUDA();
  auto producer = std::make_shared<test::ScopedTestStream>(0);
  test::ScopedTestStream analysis;
  const std::array commands{analysis.get()};
  std::shared_ptr admission{
    test::allocate_zeroed_cuda_test_object<detail::DeviceFrameAdmission>(producer->get())};
  auto frame = single_pixel_input(producer, 1, std::array<std::uint8_t, 3>{1, 1, 1}, {1, 1, 1, 1},
                                  admission);
  auto tensor = test::allocate_cuda_test_object<std::array<float, 3>>();
  auto count = test::allocate_cuda_test_object<std::int64_t>();
  const std::int64_t one = 1;
  MMLTK_REQUIRE_CUDA(cudaMemcpy(count.get(), &one, sizeof(one), cudaMemcpyHostToDevice));
  auto provider =
      std::make_shared<PlaneTestProvider>(reinterpret_cast<std::uintptr_t>(analysis.get()));
  provider->binding = {.tensor = {tensor.get(), sizeof(*tensor), {4, {1, 3, 1, 1}}},
                       .stddev = {1, 1, 1}};
  std::array<std::shared_ptr<runtime::AnalysisProvider>, 1> providers{provider};
  std::array<runtime::AnalysisAnnotationStorage, 1> products;
  auto& output = products[0];
  output.source_region = {0, 0, 1, 1};
  const auto planes = single_detection_planes(output, analysis.get());
  const bool mismatch = GENERATE(true, false);
  const test::ScopedEnvironmentVariable comparison("MMLTK_LIVE_DISPATCH_COMPARISON", "Device");
  auto witness = test::allocate_cuda_test_object<std::uint64_t>();
  auto* values = mismatch ? reinterpret_cast<std::uint64_t*>(planes.get()) : witness.get();
  unsigned captures{};

  struct Graph {
    cudaGraph_t definition{};
    std::int64_t readback{};

    ~Graph() {
      if (definition)
        static_cast<void>(cudaGraphDestroy(definition));
    }
  };

  provider->capture = [&](runtime::AnalysisAnnotationStorage selected) {
    ++captures;
    auto graph = std::make_shared<Graph>();
    MMLTK_REQUIRE_CUDA(cudaStreamBeginCapture(analysis.get(), cudaStreamCaptureModeThreadLocal));
    // A changing initialized plane must fail parity even with equal counts.
    REQUIRE(detail::stamp_frame(values, analysis.get()) == cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaStreamEndCapture(analysis.get(), &graph->definition));
    selected.count.PublishPending(count.get(), &graph->readback, graph, 1);
    const auto handle = reinterpret_cast<std::uintptr_t>(graph->definition);
    return runtime::CapturedAnalysis{handle, handle, graph, std::move(selected)};
  };
  LiveGpuPipeline pipeline;
  REQUIRE(pipeline.Prepare(frame, 1, 0, providers, commands, products));
  REQUIRE(pipeline.Captured());
  REQUIRE(captures == 1);
  if (mismatch) {
    REQUIRE(pipeline.facts().qualification == LiveQualification::ParityFailure);
    REQUIRE_FALSE(pipeline.CanPublish(frame));
  } else {
    REQUIRE(pipeline.CanPublish(frame));
    detail::DeviceFrameAdmission producer_state;
    MMLTK_REQUIRE_CUDA(cudaMemcpy(&producer_state, admission.get(), sizeof(producer_state),
                                  cudaMemcpyDeviceToHost));
    CHECK(producer_state.ticket == 0);
    CHECK(producer_state.newest == 1);
    const auto arm = [&] {
      pipeline.Arm(frame);
      MMLTK_REQUIRE_CUDA(cudaMemsetAsync(witness.get(), 0, sizeof(*witness), analysis.get()));
      MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(analysis.get()));
    };
    const auto executed = [&] {
      std::uint64_t stamp{};
      MMLTK_REQUIRE_CUDA(cudaMemcpy(&stamp, witness.get(), sizeof(stamp), cudaMemcpyDeviceToHost));
      return stamp != 0;
    };
    const auto publish = [&](std::uint64_t ordinal) {
      return single_pixel_input(producer, ordinal, std::array<std::uint8_t, 3>{2, 3, 4},
                                {1, ordinal, 1, 1}, admission);
    };
    arm();
    auto incompatible = std::make_shared<DeviceFrameView>(*frame);
    incompatible->publication = nullptr;
    pipeline.SourceReady(incompatible);
    CHECK_FALSE(pipeline.Finish(products).valid());
    CHECK(pipeline.disposition() == detail::DeviceFrameDisposition::Cancelled);
    CHECK_FALSE(executed());
    arm();
    auto earlier = publish(2);
    auto newer = publish(3);
    MMLTK_REQUIRE_CUDA(cudaEventSynchronize(newer->ready));
    pipeline.SourceReady(earlier);
    CHECK_FALSE(pipeline.Finish(products).valid());
    CHECK(pipeline.disposition() == detail::DeviceFrameDisposition::Superseded);
    CHECK_FALSE(executed());
    arm();
    auto issued = publish(4);
    pipeline.SourceReady(issued);
    REQUIRE(pipeline.Finish(products).valid());
    CHECK(executed());
    CHECK(pipeline.facts().device_launched);
    output.count.Reset();
    arm();
    auto actual = publish(5);
    auto wrong = std::make_shared<DeviceFrameView>(*actual);
    wrong->pixels = wrong->allocation_base = frame->pixels;
    pipeline.SourceReady(wrong);
    CHECK_THROWS_WITH(pipeline.Finish(products),
                      "Live detection graph returned a mismatched source receipt");
    CHECK(executed());
    pipeline.Withdraw();
    CHECK(captures == 1);
  }
  pipeline.Submit(*frame, commands);
  REQUIRE(pipeline.Finish(products).valid());
  CHECK(output.count.value() == 1);
  CHECK_FALSE(pipeline.facts().device_launched);
  REQUIRE(pipeline.Close() == cudaSuccess);
}

TEST_CASE("Live admits exactly ten newer validated source frames independently of elapsed age",
          "[live][cuda][planes][dma_capture]") {
  MMLTK_SKIP_IF_NO_CUDA();
  StartupOwner commands;
  auto config = commands.AnalyzerConfiguration();
  auto producer = std::make_shared<test::ScopedTestStream>(0);
  auto release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  test::TestNotification changed;
  test::TestGate active("settle first generation");
  std::atomic_uint submissions{};
  std::atomic_uint64_t paired{};
  config.detection_completed = [&](auto completion) {
    paired = completion->frame().sequence;
    changed.notify();
  };
  LiveAnalyzerWorker worker(config, changed.sink(), {0});
  test::ScopedTestCleanup stop([&] {
    active.Release();
    worker.stop();
  });
  worker.replace(single_model([&](auto lane, std::stop_token) {
                   auto provider = std::make_shared<PlaneTestProvider>(
                       lane.native_handle,
                       PlaneInputs{.calls = &submissions, .submitted = [&](LiveFrameId id) {
                                     if (id.sequence == 1)
                                       active.ArriveAndWait();
                                   }});
                   provider->startup_primed = true;
                   return provider;
                 }),
                 release);
  const auto accept = [&](std::uint64_t n) {
    const capture::SourceArrival arrival{1, n, 1, 1};
    worker.arrived(arrival);
    worker.offer(single_pixel_input(producer, n, {}, arrival));
  };
  accept(1);
  REQUIRE(active.WaitEntered(10s));
  accept(2);
  accept(3);
  accept(4);
  worker.arrived({1, 12, 2, 2});
  active.Release();
  REQUIRE(changed.Wait([&] { return paired == 4 && worker.latest_completed().source(); }, 10s));
  const auto result = worker.latest_completed();
  REQUIRE(result.completion->frame() == LiveFrameId{1, 4});
  REQUIRE(result.source()->arrival.ordinal == 4);
  CHECK(submissions.load() == 2);
  worker.arrived({1, 14, 3, 3});
  CHECK(worker.display(result));
  worker.arrived({1, 15, 4, 4});
  CHECK_FALSE(worker.display(result));
  CHECK_FALSE(worker.latest_completed().source());
  CHECK(result.source()->frame == result.completion->frame());
  worker.configure(false, {});
  accept(16);
  CHECK_FALSE(worker.display(result));
  worker.reset_input();
  worker.configure(true, {});
  accept(17);
  REQUIRE(changed.Wait([&] { return paired == 17 && worker.latest_completed().source(); }, 10s));
  CHECK(submissions.load() == 3);
  CHECK(worker.latest_completed().generation() != result.generation());
  CHECK(release->status() == cudaSuccess);
}

TEST_CASE("Live publication checks the admitted Directory catalog independently of detection count",
          "[live][collection][catalog]") {
  runtime::AnalysisCatalog catalog;
  CHECK_THROWS_AS(LiveSampleCollector::RequireCatalog(catalog), std::invalid_argument);
  catalog.domain = data::catalog::ClassReferenceDomain::Foreground;
  catalog.catalog =
      std::make_shared<const data::catalog::ClassCatalog>(std::vector<std::string>{"foreground"});
  CHECK_NOTHROW(LiveSampleCollector::RequireCatalog(catalog));
  catalog.catalog = std::make_shared<const data::catalog::ClassCatalog>(
      std::vector<std::string>{std::string(data::COMPILED_CLASS_NAME_CAPACITY + 1, 'x')});
  CHECK_THROWS_AS(LiveSampleCollector::RequireCatalog(catalog), std::invalid_argument);
}

TEST_CASE(
    "Live collects a cold in-flight completion and accounts for writer pressure before sampling "
    "the latest pending source",
    "[live][cuda][collection]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const int stop_at = GENERATE(0, 1, 2, 3, 4, 5);
  const bool stop_under_pressure = stop_at == 1;
  const bool fail_after_handoff = stop_at == 5;
  test::TestGate copying("queued training RGB download");
  test::ScopedTempDir root("live-collection");
  test::TestGate before_forward("first provider forward"), storage("first segment validation");
  test::TestGate first_readback("first undecided completion"),
      final_reservation("last automatic writer credit");
  test::TestGate first_notification("decision slot released after the first completion");
  test::TestNotification changed;
  const auto lanes = common::system::clamp_worker_count_to_cpus(
      kLiveSampleSlots - 1, common::system::allowed_cpu_set().size(), 2);
  const auto capacity = static_cast<std::uint64_t>(lanes) + 1;
  std::atomic_uint physical{};
  std::atomic<cudaError_t> color_status{cudaSuccess};
  StartupOwner owner;
  auto config = owner.AnalyzerConfiguration();
  std::atomic_uint terminal_attempts{};
  std::atomic_uint64_t missed_revision{};
  std::atomic<std::shared_ptr<const LiveCollectionState>> recovered;
  auto samples = std::make_shared<LiveSampleCollector>([&](auto update) {
    if (update.phase == LiveCollectionPhase::Failed && !update.pending) {
      const bool first = ++terminal_attempts == 1;
      if (first)
        missed_revision = update.revision;
      if (first || stop_at == 4) {
        changed.notify();
        throw std::bad_alloc{};
      }
      recovered.store(std::make_shared<LiveCollectionState>(std::move(update)));
    }
    changed.notify();
  });
  config.samples = samples;
  config.retained_analysis_slots = 2;
  auto stream = std::make_shared<test::ScopedTestStream>(0);
  LiveSampleDestination destination{root.path().string(),
                                    {},
                                    LiveSaveSize::Capture,
                                    {1, 1},
                                    imaging::resample::ImageResizeMode::Letterbox};
  samples->Configure(destination, {}, storage.borrowed_wait());
  std::atomic<std::uint64_t> completed{};
  std::shared_ptr<const LiveDetectionCompletion> first;
  std::atomic<std::shared_ptr<const LiveDetectionCompletion>> latest;
  static thread_local bool gate_decision_change{}, throw_model_change{};
  config.detection_completed = [&](auto c) {
    if (c->frame().sequence == 1) {
      first = c;
      gate_decision_change = fail_after_handoff;
    }
    latest.store(c);
    completed.store(c->frame().sequence);
    changed.notify();
  };
  auto release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  LiveAnalyzerWorker analyzer(
      config,
      [&] {
        if (std::exchange(gate_decision_change, false))
          first_notification.ArriveAndWait();
        if (std::exchange(throw_model_change, false))
          throw std::runtime_error("fixture model notification failed after handoff");
        changed.notify();
      },
      {0});
  test::ScopedTestCleanup cleanup([&] {
    sample_copy_gate = nullptr;
    decision_copy_gate = nullptr;
    first_readback.Release();
    final_reservation.Release();
    first_notification.Release();
    copying.Release();
    before_forward.Release();
    storage.Release();
    samples->Stop();
    analyzer.stop();
    samples->Shutdown();
  });
  auto policy = std::make_shared<LivePolicyRead>();
  policy->policy.regions.push_back(
      {.id = {1},
       .kind = LiveRuleKind::Background,
       .binding = {LiveSource::VideoDevice, {1, 1}, {1, 1}, {0, 0, 1, 1}},
       .area = {0, 0, 1, 1}});
  const std::vector<std::string> names{"background-hit", "other", "low"};
  const data::catalog::ClassCatalog catalog(names);
  const auto binding = policy->policy.regions.front().binding;
  policy->policy.regions.push_back({.id = {2},
                                    .target = LiveCompiledPolicy::Key(catalog, 1),
                                    .binding = binding,
                                    .area = {0, 0, 1, 1}});
  policy->policy.classes.push_back({LiveCompiledPolicy::Key(catalog, 2), .95F});
  analyzer.configure_policy(policy);
  const std::array<float, 4> crossing{-.5F, 0, .5F, 1};
  const std::array<float, 4> clipped{0, 0, .5F, 1};
  const std::vector<std::array<float, 4>> proposals{{0, 0, 1, 1}, crossing, crossing,
                                                    {2, 0, 3, 1}, crossing, crossing};
  const std::vector<std::array<float, 4>> boxes{
    proposals[0],
    clipped,
    clipped,
    {1, 0, 1, 1},
    {std::numeric_limits<float>::quiet_NaN(), 0, .5F, 1},
    {1, 0, 1, 1}};
  analyzer.replace(
      single_model([&](auto executor, std::stop_token) {
        const auto tag_output =
            [&, stream = reinterpret_cast<cudaStream_t>(executor.native_handle)](auto& output) {
              const auto tag = static_cast<int>(physical.load() + 1);
              gpu::record_first_cuda_failure(
                  color_status, cudaMemsetAsync(reinterpret_cast<void*>(output.colors_rgb.address),
                                                tag, 3, stream));
            };
        auto provider = std::make_shared<PlaneTestProvider>(
            executor.native_handle,
            PlaneInputs{.submitted =
                            [&](LiveFrameId id) {
                              if (id.sequence == 1)
                                before_forward.ArriveAndWait();
                              if (id.sequence == 2)
                                throw_model_change = fail_after_handoff;
                              if (id.sequence == capacity && capacity > 2 && !stop_at)
                                final_reservation.ArriveAndWait();
                            },
                        .allocation = tag_output,
                        .names = names,
                        .categories = {0, 1, 1, 1, 2, 1},
                        .boxes = boxes,
                        .proposals = proposals});
        provider->physical_completion = [&] {
          ++physical;
          changed.notify();
        };
        return provider;
      }),
      release);
  analyzer.offer(single_pixel_input(stream, 1, std::array<std::uint8_t, 3>{11, 21, 31}));
  REQUIRE(before_forward.WaitEntered(10s));
  const auto wait = [&](auto condition) {
    return changed.Wait(condition, 15s);
  };
  if (!stop_at)
    decision_copy_gate = &first_readback;
  else
    samples->Start(analyzer.state().catalog);
  if (stop_at == 2)
    sample_copy_gate = &copying;
  if (fail_after_handoff) {
    before_forward.Release();
    REQUIRE(first_notification.WaitEntered(10s));
  }
  auto second_input = single_pixel_input(stream, 2, std::array<std::uint8_t, 3>{12, 22, 32});
  const auto second_pixels = second_input->pixels;
  analyzer.offer(std::move(second_input));
  before_forward.Release();
  if (fail_after_handoff) {
    REQUIRE(wait([&] { return analyzer.state().phase == LiveModelPhase::Failed; }));
    CHECK(analyzer.state().error == "fixture model notification failed after handoff");
    CHECK(completed.load() == 1);
    first_notification.Release();
  }
  if (!stop_at) {
    REQUIRE(first_readback.WaitEntered(10s));
    REQUIRE(wait([&] { return physical == 2; }));
    CHECK(completed == 0);
    samples->Start(analyzer.state().catalog);
    if (capacity == 2) {
      auto other = LiveAnalysisFixture::WhitePixelCompletion(
          {9, 1}, {1, 1}, stream->get(), *config.capture.execution, config.policies, policy);
      CHECK_THROWS_AS(samples->Keep(other, other->initial()), LiveSampleBusy);
    }
    first_readback.Release();
  }
  if (stop_at == 2) {
    REQUIRE(copying.WaitEntered(10s));
    samples->Stop();
    const auto draining = samples->state();
    CHECK(draining.phase == LiveCollectionPhase::Draining);
    REQUIRE(draining.pending > 0);
    CHECK(draining.saved == 0);
    copying.Release();
    storage.Release();
    REQUIRE(wait([&] { return samples->state().phase == LiveCollectionPhase::Idle; }));
    CHECK(samples->state().saved == draining.pending);
    return;
  }
  REQUIRE(storage.WaitEntered(10s));
  REQUIRE(wait([&] { return completed.load() >= 2; }));
  REQUIRE(latest.load()->frame().sequence == 2);
  REQUIRE(samples->Find(first));
  REQUIRE(samples->Find(latest.load()));
  CHECK(color_status == cudaSuccess);
  REQUIRE(first->candidates());
  REQUIRE(latest.load()->candidates());
  REQUIRE(latest.load()->candidates()->regions().front().count == boxes.size());
  CHECK(first->candidates()->regions().front().colors_rgb.front() ==
        std::array<std::uint8_t, 3>{1, 1, 1});
  CHECK(latest.load()->candidates()->regions().front().colors_rgb.front() ==
        std::array<std::uint8_t, 3>{2, 2, 2});
  CHECK(samples->Find(first)->ordinal == 1);
  CHECK(samples->Find(latest.load())->ordinal == 2);
  if (fail_after_handoff) {
    const auto second = latest.load();
    REQUIRE(second->initial());
    REQUIRE(second->initial()->candidates.size() == boxes.size());
    CHECK(second->initial()->candidates.front().collect);
    CHECK(second->candidates()->regions().front().proposals_xyxy[1] == crossing);
    CHECK(reinterpret_cast<CUdeviceptr>(second->image().pixels) == second_pixels);
    storage.Release();
    REQUIRE(wait([&] { return samples->state().saved == 2; }));
    REQUIRE(samples->Find(second));
    CHECK(samples->Find(second)->disposition == LiveSampleDisposition::Published);
    CHECK(physical == 2);
    CHECK(release->status() == cudaSuccess);
    CHECK(analyzer.state().phase == LiveModelPhase::Failed);
    return;
  }
  REQUIRE(first->initial());
  REQUIRE(first->initial()->candidates.size() == boxes.size());
  {
    const auto foreign = LiveAnalysisFixture::CopyCompletion(*first);
    REQUIRE(foreign->frame() == first->frame());
    REQUIRE(foreign->generation() == first->generation());
    REQUIRE(foreign->initial()->candidates == first->initial()->candidates);
    CHECK_THROWS_AS(samples->Keep(first, foreign->initial()), std::invalid_argument);
    auto modified_decisions = std::make_shared<LiveFrameDecisions>(*first->initial());
    const std::shared_ptr<const LiveCandidateProduct> alias(foreign, first->candidates().get());
    modified_decisions->source = alias;
    CHECK_THROWS_AS(samples->Keep(first, modified_decisions), std::invalid_argument);
    modified_decisions->source = first->candidates();
    std::swap(modified_decisions->candidates[1], modified_decisions->candidates[2]);
    CHECK_THROWS_AS(LiveTrainingSample(first, modified_decisions).VisitCandidates([](auto) {}),
                    std::invalid_argument);
  }
  const auto& decisions = first->initial()->candidates;
  CHECK(decisions[0].collect);
  CHECK(decisions[1].training);
  CHECK(decisions[1].overlap);
  CHECK_FALSE(decisions[1].display);
  CHECK(decisions[2].duplicate);
  CHECK_FALSE(decisions[2].training);
  CHECK_FALSE(decisions[3].training);
  CHECK(decisions[4].adjusted < decisions[4].threshold);
  const data::SampleGeometry native({1, 1}, {1, 1}, destination.resize);
  std::vector<LiveCandidateOrigin> origins;
  std::vector<LiveTrainingCandidateFacts> facts;
  const LiveTrainingSample::Projection projection(
      LiveTrainingSample(first, first->initial()),
      [&](const LiveTrainingSample::Candidate& candidate) {
        facts.push_back(candidate.facts());
        if (candidate.decision.candidate == 5) {
          REQUIRE(candidate.decision.training);
          CHECK_THROWS_WITH(
              candidate.Project(native, std::span<const data::RLEPair>{}),
              "Positive training candidate has no representable intersecting geometry");
          return;
        }
        const auto empty = candidate.Project(native, std::span<const data::RLEPair>{});
        if (candidate.decision.training) {
          REQUIRE(empty);
          CHECK(empty->shape.area == 0);
        } else
          CHECK_FALSE(empty);
      });
  const std::array<std::uint32_t, 3> kept_indices{1, 3, 5};
  REQUIRE(facts.size() == decisions.size());
  REQUIRE(projection.instances().size() == kept_indices.size());
  CHECK(projection.mask_count() == kept_indices.size());
  imaging::raster::TrainingSampleImage::Masks support;
  const auto collect = [&](const LiveTrainingSample::Object& object) {
    origins.push_back(object.origin);
  };
  for (const auto count : {kept_indices.size() - 1, kept_indices.size() + 1}) {
    support.resize(count, std::vector<data::RLEPair>{{0, 1}});
    CHECK_THROWS_AS(projection.VisitObjects(native, support, collect), std::invalid_argument);
    CHECK(origins.empty());
  }
  support.resize(kept_indices.size());
  projection.VisitObjects(native, support, collect);
  REQUIRE(origins.size() == kept_indices.size());
  for (std::size_t i = 0; i < origins.size(); ++i)
    CHECK(origins[i] ==
          LiveCandidateOrigin{first->frame(), first->generation(), {0, kept_indices[i]}});
  support[0]->clear();
  support[1]->clear();
  std::size_t surviving{};
  projection.VisitObjects(native, support, [&](const LiveTrainingSample::Object& object) {
    REQUIRE(object.runs);
    CHECK(object.runs->empty() == (surviving == 0));
    CHECK(object.origin == origins[surviving == 0 ? 0 : 2]);
    ++surviving;
  });
  CHECK(surviving == 2);
  support[0].reset();
  CHECK_THROWS_AS(projection.VisitObjects(native, support, collect), std::invalid_argument);
  const auto original = samples->Keep(first, first->initial());
  CHECK(original.ordinal == 1);
  CHECK(original.origin == LiveSampleOrigin::Automatic);
  for (std::uint64_t i = 3; i <= capacity; ++i) {
    analyzer.offer(single_pixel_input(stream, i));
    if (i == capacity && !stop_at) {
      REQUIRE(final_reservation.WaitEntered(10s));
      const auto manual = LiveAnalysisFixture::CopyCompletion(*first);
      CHECK_THROWS_AS(samples->Keep(manual, manual->initial()), LiveSampleBusy);
      CHECK_FALSE(samples->Find(manual));
      final_reservation.Release();
    }
    REQUIRE(wait([&] { return completed.load() == i; }));
  }
  analyzer.offer(single_pixel_input(stream, capacity + 1));
  REQUIRE(wait([&] { return samples->state().pressure; }));
  analyzer.offer(single_pixel_input(stream, capacity + 2, std::array<std::uint8_t, 3>{1, 42, 99}));
  CHECK(samples->state().saved == 0);
  CHECK(samples->state().pending == capacity);
  if (stop_under_pressure) {
    samples->Stop();
    CHECK(samples->state().phase == LiveCollectionPhase::Draining);
    REQUIRE(wait([&] { return completed.load() == capacity + 2; }));
  }
  storage.Release();
  REQUIRE(wait([&] { return completed.load() == capacity + 2 && samples->state().pending == 0; }));
  const auto finished = samples->state();
  REQUIRE(finished.phase != LiveCollectionPhase::Failed);
  CHECK(finished.saved == capacity + (stop_under_pressure ? 0 : 1));
  const auto path = std::filesystem::path(finished.segment_path);
  for (int ordinal : {1, 2}) {
    const auto saved = test::read_rgba_image(path / "train" / std::format("{:06}.png", ordinal));
    REQUIRE(saved.width == 1);
    CHECK(saved.pixels.get()[0] == 30 + ordinal);
    CHECK(saved.pixels.get()[1] == 20 + ordinal);
    CHECK(saved.pixels.get()[2] == 10 + ordinal);
  }
  const auto check_rows = [&](const std::filesystem::path& segment, int side) {
    std::ifstream rows(segment / "train/000001.jsonl");
    const int area = side * side;
    nlohmann::json expected{{"class", "other"},
                            {"bbox_xyxy", {0, 0, .5 * side, side}},
                            {"area", area},
                            {"iscrowd", false},
                            {"ignore", false},
                            {"mask_rle_encoding", "row_major_start_length"},
                            {"mask_rle", std::format("0:{}", area)}};
    CHECK(test::read_json_line(rows) == expected);
    expected["bbox_xyxy"] = {0, 0, side, side};
    CHECK(test::read_json_line(rows) == expected);
    CHECK(test::read_json_line(rows) == expected);
    CHECK(rows.peek() == std::char_traits<char>::eof());
  };
  check_rows(path, 1);
  const auto provenance =
      nlohmann::json::parse(std::ifstream(path / "train/000001.provenance.json"));
  CHECK(provenance.at("frame") == first->frame().sequence);
  REQUIRE(provenance.at("objects").size() == origins.size());
  for (std::size_t i = 0; i < origins.size(); ++i) {
    const auto& index = origins[i].index;
    CHECK(provenance.at("objects")[i] == nlohmann::json{{"line", i + 1},
                                                        {"region", index.region},
                                                        {"candidate", index.candidate}});
  }
  REQUIRE(provenance.at("candidates").size() == facts.size());
  for (std::size_t i = 0; i < facts.size(); ++i) {
    const auto& candidate = provenance.at("candidates")[i];
    CHECK(candidate.at("proposal_xyxy") == proposals[i]);
    for (std::size_t axis = 0; axis < 4; ++axis) {
      const auto coordinate = facts[i].visible_xyxy[axis];
      const auto& saved = candidate.at("visible_xyxy")[axis];
      if (std::isfinite(boxes[i][axis])) {
        CHECK(coordinate == boxes[i][axis]);
        CHECK(saved == boxes[i][axis]);
      } else {
        CHECK_FALSE(coordinate);
        CHECK(saved.is_null());
      }
    }
    CHECK(candidate.at("region_xywh") == facts[i].region_xywh);
    const auto& decision = candidate.at("decision");
    CHECK(decision.at("candidate") == i);
    CHECK(decision.at("training") == facts[i].decision.training);
    CHECK(decision.at("background") == facts[i].decision.background);
    CHECK(decision.at("threshold") == facts[i].decision.threshold);
    CHECK(decision.at("evidence_available") == true);
  }
  const auto saved = samples->Keep(first, first->initial());
  CHECK(saved.disposition == LiveSampleDisposition::Published);
  CHECK(saved.ordinal == original.ordinal);
  CHECK(saved.path == path.string());
  if (stop_under_pressure) {
    const auto held = latest.load();
    REQUIRE(held->frame().sequence == capacity + 2);
    samples->PrepareStart();
    CHECK_THROWS_AS(samples->Keep(held, held->initial()), LiveSampleBusy);
    CHECK(samples->state().phase == LiveCollectionPhase::Preparing);
    CHECK_FALSE(samples->Find(held));
    samples->Start(held->catalog());
    const auto keep_first = [&] {
      const auto receipt = samples->Keep(held, held->initial());
      CHECK(receipt.origin == LiveSampleOrigin::Kept);
      CHECK(receipt.ordinal == 1);
      return receipt;
    };
    (void)keep_first();
    analyzer.offer(single_pixel_input(stream, capacity + 3));
    auto held_credit = samples->Reserve({});
    std::move(held_credit).Complete(held);
    CHECK_FALSE(held_credit);
    CHECK_THROWS_AS(std::move(held_credit).Complete(held), std::logic_error);
    REQUIRE(wait([&] { return samples->state().saved == 2 && !samples->state().pending; }));
    const auto again = keep_first();
    const auto root_path = std::filesystem::path(again.path);
    const auto saved_image = test::read_rgba_image(root_path / "train/000001.png");
    REQUIRE(saved_image.width == 1);
    CHECK(saved_image.pixels.get()[0] == 99);
    CHECK(saved_image.pixels.get()[1] == 42);
    CHECK(saved_image.pixels.get()[2] == 1);
    const auto meaning =
        nlohmann::json::parse(std::ifstream(root_path / "train/000001.provenance.json"));
    CHECK(meaning.at("policy_revision") == held->initial()->policy->revision);
  } else {
    auto revisited = std::make_shared<LivePolicyRead>(*policy);
    ++revisited->edit_revision;
    const auto forwards = physical.load();
    analyzer.configure_policy(revisited);
    REQUIRE(wait([&] {
      const auto retained = analyzer.latest_completed();
      return retained.decisions && retained.decisions->request == revisited;
    }));
    CHECK(physical.load() == forwards);
    CHECK(samples->state().saved == finished.saved);
    CHECK(completed == capacity + 2);
    auto sequence = capacity + 2;
    auto a = *policy;
    a.inherited_confidence = .33F;
    a.policy.classes.push_back({LiveCompiledPolicy::Key(*first->catalog().catalog, 1), .36F});
    std::array<std::uint64_t, 4> revisions{};
    for (unsigned n = 0; n < revisions.size(); ++n) {
      auto current = std::make_shared<LivePolicyRead>(a);
      current->settings_version = 10 + n;
      current->edit_revision = 20 + n;
      if (n == 2)
        current->inherited_confidence = .45F;
      analyzer.configure_policy(current);
      analyzer.offer(single_pixel_input(stream, ++sequence));
      REQUIRE(wait([&] { return samples->state().saved == finished.saved + n + 1; }));
      const auto ordinal = samples->state().last->ordinal;
      const auto frame = nlohmann::json::parse(
          std::ifstream(path / "train" / std::format("{:06}.provenance.json", ordinal)));
      CHECK(frame.at("settings_version") == current->settings_version);
      CHECK(frame.at("edit_revision") == current->edit_revision);
      revisions[n] = frame.at("policy_revision").get<std::uint64_t>();
      const auto policy_facts =
          nlohmann::json::parse(std::ifstream(path / std::format("policy-{}.json", revisions[n])));
      CHECK_FALSE(policy_facts.contains("edit_revision"));
      CHECK_FALSE(policy_facts.contains("settings_version"));
      CHECK(policy_facts.at("inherited_confidence") == current->inherited_confidence);
      CHECK(policy_facts.at("policy").at("classes").at(1).at("threshold") ==
            a.policy.classes[1].threshold);
    }
    CHECK(revisions[0] == revisions[1]);
    CHECK(revisions[0] != revisions[2]);
    CHECK(revisions[0] == revisions[3]);
    CHECK(nlohmann::json::parse(std::ifstream(path / "categories.json"))
              .at("splits")
              .at("train")
              .at("total") == finished.saved + 4);
    destination.size = LiveSaveSize::Custom;
    destination.extent = {3, 4};
    samples->Configure(destination);
    analyzer.offer(single_pixel_input(stream, ++sequence));
    REQUIRE(wait([&] { return samples->state().saved == finished.saved + 5; }));
    CHECK(samples->state().segment_path != path.string());
    CHECK(samples->state().last->ordinal == 1);
    const auto resized = samples->state();
    check_rows(resized.segment_path, 3);
    analyzer.replace(
        single_model(plane_factory(
            {.names = {"background-hit"}, .categories = {0}, .boxes = {{0, 0, 1, 1}}})),
        release);
    REQUIRE(wait([&] { return samples->state().saved == resized.saved + 1; }));
    const auto negative = samples->state();
    CHECK(negative.last->model != resized.last->model);
    CHECK(negative.last->ordinal == 1);
    CHECK(negative.segment_path != resized.segment_path);
    CHECK(std::filesystem::file_size(std::filesystem::path(negative.segment_path) /
                                     "train/000001.jsonl") == 0);
    std::optional<test::ScopedLstatRefusal> unverifiable;
    if (stop_at == 3) {
      std::filesystem::rename(std::filesystem::path(negative.segment_path) / "train",
                              root / "retired-train");
      std::filesystem::create_directory(std::filesystem::path(negative.segment_path) / "train");
    } else if (stop_at == 4)
      unverifiable.emplace(negative.segment_path, 2);
    else {
      destination.directory = (path / "categories.json").string();
      samples->Configure(destination);
    }
    analyzer.offer(single_pixel_input(stream, ++sequence));
    REQUIRE(wait([&] {
      const auto st = samples->state();
      return st.phase == LiveCollectionPhase::Failed && !st.pending;
    }));
    const auto failure = samples->state();
    CHECK(failure.saved == negative.saved);
    CHECK(failure.failed == 1);
    REQUIRE(failure.outstanding.size() == 1);
    CHECK(failure.outstanding[0].frame.sequence == sequence);
    CHECK(failure.outstanding[0].disposition ==
          (stop_at == 4 ? LiveSampleDisposition::Uncertain : LiveSampleDisposition::Failed));
    if (stop_at == 3 || stop_at == 4) {
      CHECK(failure.outstanding[0].ordinal == 2);
      const auto metadata = nlohmann::json::parse(
          std::ifstream(std::filesystem::path(negative.segment_path) / "categories.json"));
      CHECK(metadata.at("splits").at("train").at("total") == (stop_at == 4 ? 2 : 1));
    }
    CHECK(failure.segment_path == negative.segment_path);
    if (stop_at == 4) {
      REQUIRE(wait([&] { return terminal_attempts >= 2; }));
    } else {
      REQUIRE(wait([&] { return recovered.load() != nullptr; }));
      CHECK(*recovered.load() == failure);
    }
    CHECK(missed_revision == failure.revision);
    analyzer.offer(single_pixel_input(stream, ++sequence));
    REQUIRE(wait([&] { return completed.load() == sequence; }));
    samples->Shutdown();
    CHECK(samples->state().pending == 0);
    analyzer.offer(single_pixel_input(stream, ++sequence));
    REQUIRE(wait([&] { return completed.load() == sequence; }));
    CHECK(samples->state().failed == failure.failed);
  }
}

TEST_CASE(
    "Held skeleton uploads follow the retained candidate read, display options and exclusions",
    "[live][cuda][skeleton]") {
  MMLTK_SKIP_IF_NO_CUDA();
  WhitePixelSourceFixture source_fixture;
  LiveAnalysisFixture fixture;
  auto annotation = fixture.Annotation(false);
  annotation.masks_available = false;
  const auto completion = LiveAnalysisFixture::WhitePixelCompletion(
      {1, 1}, {4, 4}, source_fixture.stream.get(), source_fixture.execution,
      source_fixture.compiler, source_fixture.policy, 1,
      {fixture.catalog, data::catalog::ClassReferenceDomain::Foreground, 2},
      std::span{&annotation, 1});
  LiveAnalysisProduct selected, result;
  LiveAnalysisFixture::Display(selected, completion, source_fixture.policy);
  HeldReceiverFixture receiver;
  LiveDisplaySettings display;
  const auto draw = [&](const auto& read, unsigned uploads) {
    HeldDrawingCounts submitted;
    auto pixels = receiver.Render(selected, result, read, {}, display, {});
    REQUIRE(pixels.valid());
    CHECK(submitted.geometry_uploads == uploads);
    return pixels;
  };
  const auto retained = draw(source_fixture.policy, 1);
  const auto original = receiver.Pixels(retained.plane(1).plane());
  CHECK(std::ranges::any_of(original, [](auto channel) { return channel != 0; }));
  {
    const auto repeated = draw(source_fixture.policy, 0);
    CHECK(receiver.Pixels(repeated.plane(1).plane()) == original);
  }
  display.uncertainty = true;
  draw(source_fixture.policy, 1);
  auto clipped = std::make_shared<LivePolicyRead>(*source_fixture.policy);
  clipped->policy.regions.push_back({{1},
                                     LiveRuleKind::Background,
                                     true,
                                     {},
                                     spatial_binding(completion->capture()),
                                     {0, 0, 1, 1}});
  draw(clipped, 1);
  draw(clipped, 0);
  LiveAnalysisFixture::Display(selected, LiveAnalysisFixture::CopyCompletion(*completion),
                               source_fixture.policy);
  draw(clipped, 1);
  CHECK(receiver.Pixels(retained.plane(1).plane()) == original);
}

TEST_CASE("Live collector destruction drains accepted writes while unused reservations survive",
          "[live][cuda][collection]") {
  MMLTK_SKIP_IF_NO_CUDA();
  test::ScopedTempDir root("live-collector-lifetime");
  WhitePixelSourceFixture source_fixture;
  const runtime::AnalysisCatalog catalog{LiveAnalysisFixture::MakeCatalog(),
                                         data::catalog::ClassReferenceDomain::Foreground, 2};
  const auto frame = [&](std::uint64_t sequence) {
    return LiveAnalysisFixture::WhitePixelCompletion(
        {1, sequence}, {4, 4}, source_fixture.stream.get(), source_fixture.execution,
        source_fixture.compiler, source_fixture.policy, 1, catalog);
  };
  const auto first = frame(17), second = frame(18);
  std::weak_ptr<test::TestNotification> sink;
  std::filesystem::path segment;
  LiveSampleCollector::Credit late, unused;
  {
    auto changed = std::make_shared<test::TestNotification>();
    sink = changed;
    LiveSampleCollector samples([changed](auto) { changed->notify(); });
    samples.Configure(
        LiveSampleDestination{.directory = root.path().string(), .size = LiveSaveSize::Capture});
    REQUIRE(samples.Keep(first, first->initial()).ordinal == 1);
    REQUIRE(changed->Wait(
        [&] {
          const auto state = samples.state();
          return state.saved || state.failed;
        },
        10s));
    const auto published = samples.Find(first);
    REQUIRE(published);
    REQUIRE(published->disposition == LiveSampleDisposition::Published);
    segment = published->path;
    changed.reset();
    REQUIRE_FALSE(sink.expired());
    late = samples.Reserve({});
    unused = samples.Reserve({});
    REQUIRE(samples.Keep(second, second->initial()).ordinal == 2);
  }
  REQUIRE(sink.expired());
  for (const auto& entry : std::filesystem::directory_iterator(root.path()))
    CHECK(entry.path() == segment);
  REQUIRE(late);
  REQUIRE(unused);
  {
    auto moved = std::move(late);
    CHECK_FALSE(late);
    CHECK_THROWS_AS(std::move(late).Complete(second), std::logic_error);
    CHECK_NOTHROW(std::move(moved).Complete(second));
    CHECK_FALSE(moved);
    CHECK_THROWS_AS(std::move(moved).Complete(second), std::logic_error);
    moved = std::move(unused);
    CHECK_FALSE(unused);
    REQUIRE(moved);
  }
  CHECK(nlohmann::json::parse(std::ifstream(segment / "categories.json"))
            .at("splits")
            .at("train")
            .at("total") == 2);
  for (const auto& [ordinal, source] : {std::pair{1, first}, std::pair{2, second}}) {
    const auto base = segment / "train" / std::format("{:06}", ordinal);
    REQUIRE(std::filesystem::is_regular_file(base.string() + ".png"));
    CHECK(std::filesystem::file_size(base.string() + ".jsonl") == 0);
    const auto provenance =
        nlohmann::json::parse(std::ifstream(base.string() + ".provenance.json"));
    CHECK(provenance.at("ordinal") == ordinal);
    CHECK(provenance.at("frame") == source->frame().sequence);
  }
}

// CLEANUP-IGNORE: Only CUDA/boolean parameterization and the shared analyzer fixture setup match; this case exercises invalid placement.
TEST_CASE("Live reports current model and decision worker placement failures",
          "[live][cuda][startup]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool model = GENERATE(false, true);
  StartupOwner commands;
  auto config = commands.AnalyzerConfiguration();
  auto& cpus = config.capture.execution->placement.cpus;
  REQUIRE_FALSE(cpus.empty());
  if (model)
    cpus = {-1};
  else
    config.decision_cpu = -1;
  test::TestNotification changed;
  auto release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  std::atomic_uint factories{}, forwards{};
  LiveAnalyzerWorker analyzer(config, changed.sink(), {0});
  analyzer.offer(single_pixel_input(std::make_shared<test::ScopedTestStream>(0)));
  analyzer.replace(single_model([&](auto stream, std::stop_token) {
                     ++factories;
                     return std::make_shared<PlaneTestProvider>(stream.native_handle,
                                                                PlaneInputs{.calls = &forwards});
                   }),
                   release);
  REQUIRE(changed.Wait([&] { return analyzer.state().phase == LiveModelPhase::Failed; }, 10s));
  CHECK(analyzer.state().error == "worker affinity CPU is invalid");
  CHECK_FALSE(analyzer.latest_completed().source());
  CHECK(forwards == 0);
  if (model)
    CHECK(factories == 0);
  CHECK(release->status() == cudaSuccess);
}

TEST_CASE("Queued Live replacement retains collector admission when the old decision worker fails",
          "[live][cuda][startup][collection]") {
  MMLTK_SKIP_IF_NO_CUDA();
  StartupOwner commands;
  auto config = commands.AnalyzerConfiguration();
  config.samples = std::make_shared<LiveSampleCollector>();
  test::TestNotification changed;
  test::TestGate decision("old decision worker notification"),
      issuing("old provider issues the retained replacement input");
  std::promise<void> failed;
  std::atomic_uint replacement_calls{};
  std::atomic_uint64_t observed{};
  static thread_local bool delivered_old{}, reporting_failure{};
  config.detection_completed = [&](auto completion) {
    const auto sequence = completion->frame().sequence;
    delivered_old = sequence == 1;
    observed = sequence;
  };
  LiveAnalyzerWorker analyzer(
      config,
      [&] {
        if (std::exchange(delivered_old, false)) {
          decision.ArriveAndWait();
          reporting_failure = true;
          throw std::runtime_error("fixture old decision notification failed");
        }
        if (std::exchange(reporting_failure, false))
          test::release_test_promise(failed);
        changed.notify();
      },
      {0});
  test::ScopedTestCleanup stop([&] {
    decision.Release();
    issuing.Release();
    analyzer.stop();
  });
  auto release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  auto stream = std::make_shared<test::ScopedTestStream>(0);
  analyzer.replace(single_model(plane_factory({.submitted =
                                                   [&](LiveFrameId id) {
                                                     if (id.sequence == 2)
                                                       issuing.ArriveAndWait();
                                                   }})),
                   release);
  analyzer.offer(single_pixel_input(stream, 1));
  REQUIRE(decision.WaitEntered(10s));
  const auto old = analyzer.state().generation;
  analyzer.offer(single_pixel_input(stream, 2));
  REQUIRE(issuing.WaitEntered(10s));
  analyzer.replace(single_model(plane_factory({.calls = &replacement_calls})), release);
  decision.Release();
  test::await_test_promise(failed, "old decision worker reported its failure", 10s);
  CHECK(analyzer.state().phase == LiveModelPhase::Preparing);
  issuing.Release();
  REQUIRE(changed.Wait([&] { return observed == 2 && analyzer.latest_completed().source(); }, 10s));
  const auto replacement = analyzer.state();
  REQUIRE(replacement.phase == LiveModelPhase::Ready);
  CHECK(replacement.generation > old);
  CHECK(replacement.error.empty());
  CHECK(analyzer.latest_completed().source()->frame.sequence == 2);
  CHECK(replacement_calls == 1);
  CHECK(release->status() == cudaSuccess);
}

TEST_CASE("Queued model replacement cannot acquire another stream after physical retirement fails",
          "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  StartupOwner commands;
  auto config = commands.AnalyzerConfiguration();

  struct Entries {
    std::atomic_uint count{};
    test::TestNotification changed;
  } entries;

  config.device_api = {&entries,
                       [](void* context, int* device) noexcept {
                         auto& observed = *static_cast<Entries*>(context);
                         ++observed.count;
                         observed.changed.notify();
                         return cudaGetDevice(device);
                       },
                       [](void*, int device) noexcept { return cudaSetDevice(device); }};
  std::atomic<cudaError_t> physical{cudaSuccess};
  const auto owner = observed_cuda_device(physical);
  auto release = std::make_shared<LiveCudaReleaseStatus>(owner);
  test::TestGate issuing("previous provider owns the submission");
  std::weak_ptr<PlaneTestProvider> original;
  std::atomic_uint preparations{};
  unsigned caller_notifications{};
  const auto caller = std::this_thread::get_id();
  std::promise<void> finished;
  LiveAnalyzerWorker analyzer(
      config,
      [&] {
        if (std::this_thread::get_id() == caller)
          ++caller_notifications;
        else if (physical.load() != cudaSuccess)
          test::release_test_promise(finished);
      },
      owner);
  test::ScopedTestCleanup stop([&] {
    issuing.Release();
    analyzer.stop();
  });
  analyzer.replace(single_model([&](auto stream, std::stop_token) {
                     auto provider = std::make_shared<PlaneTestProvider>(
                         stream.native_handle,
                         PlaneInputs{.fail_release = true, .submitted = issuing.receipt()});
                     original = provider;
                     return provider;
                   }),
                   release);
  auto input = single_pixel_input(std::make_shared<test::ScopedTestStream>(0));
  const std::weak_ptr<const DeviceFrameView> source = input;
  analyzer.offer(std::move(input));
  REQUIRE(issuing.WaitEntered(10s));
  // Admission and decisions enter before the injected failure.
  REQUIRE(entries.changed.Wait([&] { return entries.count.load() == 2; }, 10s));
  const LiveAnalysisProviderFactory queued =
      [&](auto, std::stop_token) -> std::shared_ptr<runtime::AnalysisProvider> {
    ++preparations;
    throw std::runtime_error("queued model entered preparation after CUDA failure");
  };
  analyzer.replace(single_model(queued), release);
  issuing.Release();
  test::await_test_promise(finished, "analyzer terminal exit before Stop", 10s);
  CHECK(physical.load() == cudaErrorIllegalAddress);
  CHECK(release->status() == cudaErrorIllegalAddress);
  CHECK(entries.count.load() == 2);
  CHECK(preparations.load() == 0);
  const auto prior_notifications = caller_notifications;
  analyzer.replace(single_model(queued), release);
  CHECK(caller_notifications == prior_notifications);
  analyzer.stop();
  REQUIRE_FALSE(original.expired());
  CHECK(original.lock()->physical_status() == cudaErrorIllegalAddress);
  CHECK_FALSE(source.expired());
  CHECK(entries.count.load() == 2);
  CHECK(preparations.load() == 0);
}

TEST_CASE("A completed invalid survivor count rejects only the input's current generation",
          "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool stale = GENERATE(false, true);
  CameraDataPlaneFixture fixture("live-count-refusal", 1);
  auto& plane = fixture.plane;
  test::TestNotification changed;
  test::TestGate issuing("issue a bad survivor count");
  std::atomic_uint calls{}, installations{};
  auto bad = std::make_shared<std::int64_t>(2);
  const auto stop = start_scoped_plane(
      plane, &changed,
      [&](auto stream, std::stop_token) {
        ++installations;
        return std::make_shared<PlaneTestProvider>(
            stream.native_handle, PlaneInputs{.allocation = [&](auto& output) {
              if (++calls == 1) {
                output.count.PublishPending(bad.get(), bad.get(), bad, output.value_capacity);
                issuing.ArriveAndWait();
              }
            }});
      },
      [&] { issuing.Release(); });
  REQUIRE(plane.edit(CancelLiveCrop{}));
  REQUIRE(issuing.WaitEntered(10s));
  if (stale) {
    plane.configure_model(false, {});
    plane.configure_model(true, {});
  }
  issuing.Release();
  const auto await_product = [&](bool analyzed) {
    LiveCompositeOutputLease output;
    REQUIRE(wait_for_output(plane, changed, &output, [&](const auto&, const auto& view) {
      return view.analysis->analyzed() == analyzed;
    }));
    std::move(output).Complete();
  };
  if (!stale) {
    REQUIRE(changed.Wait([&] { return plane.model_state().phase == LiveModelPhase::Failed; }, 10s));
    CHECK(plane.model_state().error.contains("survivor count"));
    await_product(false);
    plane.replace_provider(single_model(plane_factory()));
  }
  await_product(true);
  CHECK(installations == 1);
  CHECK(plane.first_failure().ok());
  CHECK(plane.stop().ok());
}

TEST_CASE("Bad completed model classes fall back to raw and replacement analyzes the same capture",
          "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto mismatch = GENERATE(0, 1, 2);
  test::ScopedTempDir directory("live-bad-model-class");
  test_support::LiveCaptureFixture camera(directory / "capture.fifo", 1);
  test::TestGate first_frame("first processing camera frame");
  StartupOwner owner;
  test::TestNotification changed;
  auto config = owner.Configuration(&camera);
  auto samples = std::make_shared<LiveSampleCollector>(changed.sink());
  const auto destination = directory / "negatives";
  samples->Configure(LiveSampleDestination{destination.string(),
                                           {},
                                           LiveSaveSize::Capture,
                                           {1, 1},
                                           imaging::resample::ImageResizeMode::Letterbox});
  config.samples = samples;
  test_support::LiveCaptureIntercept intercept(
      camera, [&](auto forward, int, unsigned long op, void*) noexcept {
        if (op == VIDIOC_DQBUF)
          first_frame.ArriveAndWait();
        return forward();
      });
  config.capture.device_api = intercept.api();
  LiveMediaDataPlane plane(config);
  const auto stop = start_scoped_plane(
      plane, &changed,
      plane_factory({.allocation =
                         [mismatch](auto& output) {
                           if (mismatch == 1)
                             output.class_domain =
                                 data::catalog::ClassReferenceDomain::RawOutputSlot;
                           if (mismatch == 2)
                             output.class_catalog =
                                 std::make_shared<const data::catalog::ClassCatalog>(
                                     std::vector<std::string>{"different"});
                         },
                     .category = mismatch ? 0 : 1}),
      [&] { first_frame.Release(); });
  REQUIRE(plane.edit(CancelLiveCrop{}));
  REQUIRE(changed.Wait([&] { return plane.model_state().phase == LiveModelPhase::Ready; }, 10s));
  samples->Start(plane.model_state().catalog);
  first_frame.Release();
  const auto expected = mismatch ? "Live candidate class meaning differs from the admitted model"
                                 : "Live completed class reference exceeds its catalog";
  REQUIRE(changed.Wait([&] { return plane.model_state().error == expected; }, 10s));
  CHECK(plane.model_state().phase == (mismatch ? LiveModelPhase::Ready : LiveModelPhase::Failed));
  CHECK(plane.first_failure().ok());
  REQUIRE(changed.Wait([&] { return samples->state().phase == LiveCollectionPhase::Failed; }, 10s));
  const auto refusal = samples->state();
  CHECK(refusal.saved == 0);
  CHECK(refusal.failed == 1);
  REQUIRE(refusal.last);
  CHECK(refusal.last->frame.sequence > 0);
  CHECK(refusal.last->disposition == LiveSampleDisposition::Failed);
  CHECK_FALSE(std::filesystem::exists(destination));
  LiveCompositeOutputLease raw;
  REQUIRE(wait_for_output(plane, changed, &raw));
  CHECK_FALSE(raw.view().analysis->analyzed());
  const auto captured = raw.frame_revision().frame;
  plane.replace_provider(single_model(plane_factory()));
  LiveCompositeOutputLease analyzed;
  REQUIRE(wait_for_output(plane, changed, &analyzed, analyzed_output, [&](const auto& revision) {
    return revision.revision > raw.frame_revision().revision;
  }));
  CHECK(analyzed.frame_revision().frame == captured);
  CHECK(analyzed.view().analysis->analyzed());
  CHECK(analyzed.view().analysis->regions().front().class_references.front() == 0);
  std::move(analyzed).Complete();
  std::move(raw).Complete();
  CHECK(plane.stop().ok());
}

TEST_CASE("Capture closes its streaming file before releasing USERPTR storage on device failure",
          "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto fail =
      GENERATE(static_cast<unsigned long>(VIDIOC_QBUF), static_cast<unsigned long>(VIDIOC_STREAMON),
               static_cast<unsigned long>(VIDIOC_STREAMOFF));
  test::ScopedTempDir directory("capture-last-close");
  test_support::LiveCaptureFixture fixture(directory / "capture.fifo", 1);
  mmltk::common::io::ScopedFd witness(
      ::open(fixture.path().c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
  REQUIRE(witness.get() >= 0);
  unsigned queued{}, released{};
  bool early = false;
  StartupOwner owner;
  auto config = owner.Configuration(&fixture).capture;
  test_support::LiveCaptureIntercept intercept(
      fixture,
      [&](auto forward, int fd, unsigned long op, void*) noexcept {
        if (op == VIDIOC_QUERYCAP && ::flock(fd, LOCK_EX | LOCK_NB) < 0)
          return -1;
        if (op == fail && (op != VIDIOC_QBUF || queued == 1)) {
          errno = ENODEV;
          return -1;
        }
        const int result = forward();
        if (!result && op == VIDIOC_QBUF)
          ++queued;
        return result;
      },
      [&](std::uint32_t) noexcept {
        if (::flock(witness.get(), LOCK_EX | LOCK_NB) < 0)
          early = true;
        ++released;
      });
  config.device_api = intercept.api();
  test::TestNotification changed;
  capture::CaptureSession camera(config);
  camera.set_state_listener(changed.sink());
  const auto start = camera.start();
  REQUIRE(start.running());
  if (fail == VIDIOC_STREAMOFF) {
    REQUIRE(changed.Wait([&] { return camera.running(); }, 10s));
    REQUIRE(camera.request_stop(start.identity).ok());
  }
  std::shared_ptr<const capture::CaptureStopTerminal> terminal;
  REQUIRE(changed.Wait([&] { return bool(terminal = camera.try_take_stop_terminal()); }, 10s));
  CHECK_FALSE(terminal->status.ok());
  CHECK(terminal->status.message.contains(fail == VIDIOC_QBUF       ? "VIDIOC_QBUF"
                                          : fail == VIDIOC_STREAMON ? "VIDIOC_STREAMON"
                                                                    : "VIDIOC_STREAMOFF"));
  CHECK(queued > 0);
  CHECK_FALSE(early);
  CHECK(released == config.v4l2_buffer_count);
  CHECK(camera.finalize_stop(terminal).ok());
}

TEST_CASE(
    "Unproved camera upload retains its USERPTR and accepts a detached callback after shutdown",
    "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  test::ScopedTempDir directory("live-unproved-camera-read");
  test_support::LiveCaptureFixture camera(directory / "capture.fifo", 1);
  unsigned released{};
  StartupOwner owner;
  auto config = owner.Configuration(&camera);
  test_support::LiveCaptureIntercept intercept(
      camera, [](auto forward, int, unsigned long, void*) noexcept { return forward(); },
      [&](std::uint32_t) noexcept { ++released; });
  config.capture.device_api = intercept.api();
  DelayedLiveCallback upload(true);
  unsigned terminals = 0;
  {
    LiveMediaDataPlane plane(config);
    plane.set_admitted_run_terminal_listener(
        {&terminals, [](void* state, const LivePhysicalTerminal&) noexcept {
           ++*static_cast<unsigned*>(state);
         }});
    REQUIRE(plane.start({}).running());
    test::ScopedTestCleanup stop([&] { static_cast<void>(plane.stop()); });
    REQUIRE(upload.wait());
    CHECK_FALSE(plane.stop().ok());
    auto terminal = plane.admitted_run_terminal();
    REQUIRE(terminal);
    const auto& stats = terminal->capture_terminal().final_stats;
    CHECK(stats.h2d_frames_admitted == 1);
    CHECK(stats.h2d_frames_completed == 0);
    CHECK(stats.queued_v4l2_buffers == config.capture.v4l2_buffer_count);
  }
  CHECK(released + 1 == config.capture.v4l2_buffer_count);
  upload.complete();
  CHECK(terminals == 1);
}

TEST_CASE("Live result slots include all receivers independently of source capacity",
          "[live][planes]") {
  LiveDataPlaneConfig config;
  config.retained_analysis_slots = 5;
  CHECK(config.result_slot_count() == 10);
  config.ingress_slots = config.raw_history_slots = 1;
  CHECK(config.result_slot_count() == 10);
  const auto maximum = std::numeric_limits<std::uint32_t>::max();
  config.analysis_slots = config.composite_slots = config.retained_analysis_slots = maximum;
  CHECK(config.result_slot_count() == 3ULL * maximum);
}

TEST_CASE("Warmed Live inference reuses bounded task-sized device results",
          "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool compact_only = GENERATE(false, true);
  const bool replace_saturated = compact_only && GENERATE(false, true);
  std::mutex mutex;
  std::condition_variable changed;
  test::TestNotification progress;
  std::set<std::uintptr_t> storage;
  std::vector<std::shared_ptr<const LiveCandidateProduct>> readers;
  std::shared_ptr<const LiveDetectionCompletion> recovered;
  unsigned callbacks{};
  bool retaining = compact_only;
  CameraDataPlaneFixture fixture("live-warmed-analysis", 0, [&](auto result) {
    if (!compact_only)
      return;
    std::lock_guard lock(mutex);
    ++callbacks;
    if (retaining && result->candidates())
      readers.push_back(result->candidates());
    else if (!retaining && !recovered && result->initial())
      recovered = std::move(result);
    changed.notify_all();
  });
  auto& plane = fixture.plane;
  unsigned calls = 0;
  bool task_sized = true;
  const LiveAnalysisProviderFactory factory =
      plane_factory({.empty = compact_only, .allocation = [&](const auto& output) {
                       std::lock_guard lock(mutex);
                       storage.insert(output.masks.address);
                       task_sized &= output.value_capacity == 1 &&
                                     output.keypoints.capacity_bytes == 0 &&
                                     output.masks.capacity_bytes == 32U * 32U;
                       ++calls;
                       changed.notify_all();
                     }});
  const auto stop = start_scoped_plane(plane, &progress, factory);
  REQUIRE(plane.edit(CancelLiveCrop{}));
  std::unique_lock lock(mutex);
  const auto limit = fixture.config.result_slot_count();
  if (compact_only) {
    REQUIRE(changed.wait_for(lock, 20s, [&] { return readers.size() == limit; }));
    if (replace_saturated) {
      CHECK(storage.size() <= limit);
      storage.clear();  // Idle allocations can retire between installations.
      const auto generation = plane.model_state().generation;
      lock.unlock();
      plane.replace_provider(single_model(factory));
      REQUIRE(progress.Wait([&] { return plane.model_state().generation > generation; }, 10s));
    } else {
      lock.unlock();
    }
    const auto drops = plane.model_state().performance.model_dropped;
    // Each additional saturated admission consumes a fresh producer offer.
    REQUIRE(progress.Wait([&] { return plane.model_state().performance.model_dropped > drops + 1; },
                          10s));
    lock.lock();
    CHECK(calls == limit);
    CHECK(callbacks == limit);
    const auto original = readers.front();
    CHECK(original->analyzed());
    CHECK(original->regions().front().count == 0);
    retaining = false;
    readers.clear();
    REQUIRE(changed.wait_for(lock, 10s, [&] { return bool(recovered); }));
    CHECK(recovered->initial()->candidates.empty());
    CHECK(recovered->frame() != original->frame());
    CHECK(recovered->refusal().empty());
  } else {
    REQUIRE(changed.wait_for(lock, 20s, [&] { return calls >= 32; }));
    CHECK(storage.size() < calls);
  }
  CHECK(task_sized);
  CHECK(storage.size() <= limit);
}

// CLEANUP-IGNORE: The case/setup prefix uses the shared analyzer fixture; the retained-reader replacement behavior is independent of provider warm-up.
TEST_CASE("Mask-only readers charge the physical Live run across provider and worker replacement",
          "[live][cuda][planes]") {
  // CLEANUP-IGNORE: CUDA/boolean fixture admission and capacity settings precede distinct retained-reader and warm-up lifecycles.
  MMLTK_SKIP_IF_NO_CUDA();
  const bool restart_worker = GENERATE(false, true);
  StartupOwner owner;
  auto config = owner.AnalyzerConfiguration();
  config.analysis_slots = config.composite_slots = 1;
  test::TestNotification changed;
  test::TestGate decision("finish the old worker after retaining its mask");
  auto release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  auto stream = std::make_shared<test::ScopedTestStream>(0);
  std::atomic_uint forwards{};
  std::atomic<cudaError_t> mask_status{cudaSuccess};
  static thread_local bool fail_notification{};
  config.detection_completed = [&](auto completion) {
    fail_notification = restart_worker && completion->frame().sequence == 3;
  };
  LivePerformanceTracker metrics;
  LiveAnalyzerWorker analyzer(
      config,
      [&] {
        changed.notify();
        if (std::exchange(fail_notification, false)) {
          decision.ArriveAndWait();
          throw std::runtime_error("fixture decision worker stopped");
        }
      },
      {0}, &metrics);
  test::ScopedTestCleanup stop([&] {
    decision.Release();
    analyzer.stop();
  });
  const auto wait = [&](auto condition) {
    return changed.Wait(condition, 10s);
  };
  const auto install = [&](std::size_t count, unsigned char tag) {
    analyzer.replace(
        single_model([&, count, tag](auto executor, std::stop_token) {
          auto mark = [&, tag, stream = reinterpret_cast<cudaStream_t>(executor.native_handle)](
                          auto& output) {
            gpu::record_first_cuda_failure(
                mask_status, cudaMemsetAsync(reinterpret_cast<void*>(output.masks.address), tag,
                                             output.masks.capacity_bytes, stream));
          };
          return std::make_shared<PlaneTestProvider>(
              executor.native_handle,
              PlaneInputs{.calls = &forwards,
                          .allocation = mark,
                          .categories = std::vector<std::int32_t>(count, 0)});
        }),
        release);
    REQUIRE(wait([&] { return analyzer.state().phase == LiveModelPhase::Ready; }));
  };
  const auto result = [&](std::uint64_t sequence) {
    analyzer.offer(single_pixel_input(stream, sequence));
    REQUIRE(wait([&] {
      const auto latest = analyzer.latest_completed().source();
      return latest && latest->frame.sequence == sequence;
    }));
    return analyzer.latest_completed().completion;
  };
  std::unique_ptr<gpu::PinnedHostBuffer> scratch;
  const auto pixel = [&](const LiveRetainedMasks& masks, std::size_t index = 0) {
    const auto read = masks.Read(index, scratch);
    REQUIRE(read.data);
    return *static_cast<const std::uint8_t*>(read.data);
  };
  install(1, 11);
  auto first = result(1);
  auto old_mask = first->candidates()->regions().front().masks;
  const std::weak_ptr<const void> old_device = old_mask.storage.custody;
  const auto* old_descriptor = old_mask.storage.custody.get();
  const auto* compact_slot = first->candidates().get();
  const auto release_compact = [&](auto& completion) {
    const std::weak_ptr<const LiveCandidateProduct> compact = completion->candidates();
    completion.reset();
    analyzer.reset_input();
    REQUIRE(wait([&] { return compact.expired(); }));
    return compact;
  };
  const auto old_compact = release_compact(first);
  auto next = result(2);
  CHECK(next->candidates().get() == compact_slot);
  CHECK_FALSE(old_compact.lock());
  CHECK(next->candidates()->regions().front().masks.storage.custody.get() != old_descriptor);
  static_cast<void>(release_compact(next));
  install(1, 22);
  auto second = result(3);
  auto other_mask = second->candidates()->regions().front().masks;
  const std::weak_ptr<const LiveCandidateProduct> other_compact = second->candidates();
  second.reset();
  if (restart_worker) {
    REQUIRE(decision.WaitEntered(10s));
    decision.Release();
    REQUIRE(wait([&] { return analyzer.state().phase == LiveModelPhase::Failed; }));
    CHECK(analyzer.state().error == "fixture decision worker stopped");
  }
  analyzer.reset_input();
  REQUIRE(wait([&] { return other_compact.expired(); }));
  install(3, 33);
  const auto drops = metrics.snapshot().model_dropped;
  analyzer.offer(single_pixel_input(stream, 4));
  REQUIRE(wait([&] { return metrics.snapshot().model_dropped == drops + 1; }));
  CHECK(forwards == 3);
  CHECK_FALSE(analyzer.latest_completed().completion);
  CHECK(pixel(old_mask) == 11);
  CHECK(pixel(other_mask) == 22);
  old_mask = {};
  REQUIRE(old_device.expired());
  auto resumed = result(5);
  const auto& region = resumed->candidates()->regions().front();
  REQUIRE(region.count == 3);
  CHECK(region.masks.storage.custody.get() == old_descriptor);
  CHECK_FALSE(old_device.lock());
  CHECK_FALSE(other_compact.lock());
  CHECK(pixel(region.masks, 2) == 33);
  CHECK(pixel(other_mask) == 22);
  CHECK(forwards == 4);
  CHECK(metrics.snapshot().model_dropped == drops + 1);
  analyzer.stop();
  REQUIRE(release->status() == cudaSuccess);
  release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  install(1, 44);
  CHECK(pixel(result(6)->candidates()->regions().front().masks) == 44);
  CHECK(pixel(region.masks, 2) == 33);
  CHECK(pixel(other_mask) == 22);
  CHECK(mask_status == cudaSuccess);
}

TEST_CASE(
    "A partial compact read with unproved settlement retains the completed source and releases "
    "collection capacity",
    "[live][cuda][collection]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto copy_failure = GENERATE(cudaErrorMemoryAllocation, cudaErrorIllegalAddress);
  const auto expected = copy_failure == cudaErrorMemoryAllocation ? cudaErrorInvalidResourceHandle
                                                                  : cudaErrorIllegalAddress;
  test::ScopedTempDir root("live-compact-settlement");
  StartupOwner commands;
  test::TestNotification changed;
  auto config = commands.AnalyzerConfiguration();
  config.samples = std::make_shared<LiveSampleCollector>(changed.sink());
  config.samples->Configure(
      LiveSampleDestination{.directory = root.path().string(), .size = LiveSaveSize::Capture});
  std::atomic_uint callbacks{};
  config.detection_completed = [&](auto) {
    ++callbacks;
  };
  std::atomic<cudaError_t> physical{cudaSuccess};
  const auto device = observed_cuda_device(physical);
  auto release = std::make_shared<LiveCudaReleaseStatus>(device);
  LiveAnalyzerWorker analyzer(config, changed.sink(), device);
  test::ScopedTestCleanup cleanup([&] {
    analyzer.stop();
    partial_compact_failure = cudaSuccess;
    release->detach();
  });
  auto stream = std::make_shared<test::ScopedTestStream>(0);
  auto input = single_pixel_input(stream);
  std::weak_ptr<const DeviceFrameView> held = input;
  partial_compact_copy = {};
  partial_compact_failure = copy_failure;
  analyzer.replace(single_model(plane_factory()), release);
  REQUIRE(changed.Wait([&] { return analyzer.state().phase == LiveModelPhase::Ready; }, 10s));
  config.samples->Start(analyzer.state().catalog);
  analyzer.offer(std::move(input));
  REQUIRE(changed.Wait([&] { return release->status() != cudaSuccess; }, 10s));
  analyzer.stop();
  CHECK(release->status() == expected);
  CHECK(physical == expected);
  CHECK(partial_compact_failure == cudaSuccess);
  CHECK_FALSE(held.expired());
  cudaPointerAttributes attributes{};
  REQUIRE(partial_compact_copy.source);
  MMLTK_REQUIRE_CUDA(cudaPointerGetAttributes(&attributes, partial_compact_copy.source));
  CHECK(attributes.type == cudaMemoryTypeDevice);
  REQUIRE(partial_compact_copy.destination);
  MMLTK_REQUIRE_CUDA(cudaPointerGetAttributes(&attributes, partial_compact_copy.destination));
  CHECK(attributes.type == cudaMemoryTypeHost);
  CHECK(callbacks == 0);
  CHECK(config.samples->state().pending == 0);
  const auto capacity = common::system::clamp_worker_count_to_cpus(
                            kLiveSampleSlots - 1, common::system::allowed_cpu_set().size(), 2) +
                        1;
  std::stop_source cancel;
  auto reservations = test::launch_async([&] {
    std::vector<LiveSampleCollector::Credit> credits;
    for (int index = 0; index < capacity; ++index) {
      auto credit = config.samples->Reserve(cancel.get_token());
      if (!credit)
        break;
      credits.push_back(std::move(credit));
    }
    if (credits.size() == static_cast<std::size_t>(capacity)) {
      credits.front() = std::move(credits.back());
      credits.back() = config.samples->Reserve(cancel.get_token());
    }
    return credits;
  });
  test::ScopedTestCleanup wake([&] { cancel.request_stop(); });
  auto held_credits =
      test::await_test_future(reservations, "reclaim automatic credits after failed readback");
  REQUIRE(held_credits.size() == static_cast<std::size_t>(capacity));
  REQUIRE(held_credits.back());
  auto waiting = test::launch_async([&] { return config.samples->Reserve(cancel.get_token()); });
  test::ScopedTestCleanup wake_waiter([&] { cancel.request_stop(); });
  REQUIRE(changed.Wait([&] { return config.samples->state().pressure; }, 10s));
  config.samples->Shutdown();
  auto closed = test::await_test_future(waiting, "close automatic admission with issued credits");
  CHECK_FALSE(closed);
}

TEST_CASE("Stop cancels an in-progress provider installation and settles its worker",
          "[live][cuda][startup]") {
  MMLTK_SKIP_IF_NO_CUDA();
  CameraDataPlaneFixture fixture("live-cancel-provider");
  auto& plane = fixture.plane;
  std::promise<void> entered;
  std::atomic_bool cancelled{};
  REQUIRE(plane
              .start(single_model(
                  [&](auto, std::stop_token stop) -> std::shared_ptr<runtime::AnalysisProvider> {
                    std::mutex mutex;
                    std::condition_variable_any waking;
                    std::unique_lock lock(mutex);
                    entered.set_value();
                    waking.wait(lock, stop, [] { return false; });
                    cancelled = stop.stop_requested();
                    return {};
                  }))
              .running());
  auto started = entered.get_future();
  test::await_test_future(started, "provider entered");
  REQUIRE(plane.stop().ok());
  CHECK(cancelled.load());
  CHECK(plane.admitted_run_terminal()->fully_settled());
}

TEST_CASE("An unconfirmed provider release retains its lane and reports the first concrete failure",
          "[live][screen][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  capture::test_support::ScreenCaptureFixture desktop(
      {.pattern = {.width = 32, .height = 32, .stationary = true}});
  StartupOwner owner;
  auto config = owner.Configuration();
  config.source = LiveSource::Screen;
  config.screen_bus_address = desktop.bus_address();
  config.output_capacity = {32, 32};
  LiveMediaDataPlane plane(config);
  test::TestNotification changed;
  plane.set_revision_listener({&changed, &test::TestNotification::Notify});
  plane.set_admitted_run_terminal_listener(
      {&changed, [](void* context, const LivePhysicalTerminal&) noexcept {
         test::TestNotification::Notify(context);
       }});
  std::weak_ptr<PlaneTestProvider> held;
  const auto stop = start_scoped_plane(plane, nullptr, [&](auto stream, std::stop_token) {
    auto provider = std::make_shared<PlaneTestProvider>(
        stream.native_handle, PlaneInputs{.empty = true, .fail_release = true});
    held = provider;
    return provider;
  });
  REQUIRE(
      changed.Wait([&] { return plane.capture_facts().mode == LiveCaptureMode::Editing; }, 10s));
  REQUIRE(plane.edit(CancelLiveCrop{}));
  REQUIRE(changed.Wait([&] { return !plane.first_failure().ok(); }, 10s));
  CHECK_FALSE(plane.stop().ok());
  REQUIRE(plane.admitted_run_terminal());
  CHECK_FALSE(plane.admitted_run_terminal()->cleanup_status().ok());
  CHECK_FALSE(held.expired());
  CHECK(plane.first_failure().message.contains("700"));
}

TEST_CASE("A completed screen ingress slot remains immutable while newer input waits",
          "[live][screen][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable for Live screen fanout");
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  ScreenIngressFixture fixture(false, [](void* state, cudaError_t error) noexcept {
    *static_cast<cudaError_t*>(state) = error;
  });
  auto next_signal = [&] {
    auto signal = std::make_shared<std::promise<void>>();
    fixture.ingress.set_ready_listener([signal] { test::release_test_promise(*signal); });
    return signal->get_future();
  };
  fixture.ingress.start();
  auto input = fixture.screen.frame();
  const auto session = input.frame().geometry.identity.session;
  const LiveOutputGeometry output{
    {32, 32}, {LiveSource::Screen, {session, 1}, {32, 32}, {0, 0, 32, 32}, true}};
  for (std::uint64_t number = 1; number <= 4; ++number) {
    const auto sequence = input.frame().sequence;
    const auto captured = input.frame().capture_ns;
    const LiveFrameId issued{session, number};
    auto uploaded = next_signal();
    REQUIRE(fixture.ingress.ingest_screen(std::move(input), fixture.transfer, output, issued));
    capture::ScreenFrameLease newer;
    if (number < 4)
      fixture.screen.wait([&] {
        newer = fixture.screen.source.acquire(sequence);
        return bool(newer);
      });
    test::await_test_future(uploaded, "issued screen transfer completed");
    fixture.ingress.complete_screen(fixture.transfer);
    if (newer)
      CHECK_FALSE(fixture.ingress.ingest_screen(std::move(newer), fixture.transfer, output,
                                                {session, number + 1}));
    auto frame = fixture.ingress.take_latest();
    REQUIRE(frame);
    CHECK(frame->frame == issued);
    CHECK(frame->captured_ns == captured);
    MMLTK_REQUIRE_CUDA(cudaEventSynchronize(frame->ready));
    if (newer)
      CHECK_FALSE(fixture.ingress.ingest_screen(std::move(newer), fixture.transfer, output,
                                                {session, number + 1}));
    frame.reset();
    if (number < 4) {
      input = fixture.screen.source.acquire(sequence);
      REQUIRE(input);
    }
  }
  fixture.ingress.settle();
  REQUIRE(fixture.transfer.close().ok());
  CHECK(fixture.physical == cudaSuccess);
}

LiveCompositeOutputLease take_latest_composite(LiveCompositor& compositor) {
  const auto revision = compositor.newest_revision();
  REQUIRE(revision);
  LiveCompositeOutputLease lease;
  REQUIRE(compositor.try_acquire(
      *revision, &lease, &compositor,
      [](void* owner, PhysicalFrameRevision id) noexcept {
        static_cast<LiveCompositor*>(owner)->complete_output(id);
      },
      [](void* owner, PhysicalFrameRevision id) noexcept {
        static_cast<LiveCompositor*>(owner)->abandon_output(id);
      }));
  return lease;
}

void publish_manual_mask(ManualOverlayDocument& document, std::uint32_t capture_size,
                         std::uint32_t mask_size, std::uint8_t green) {
  ManualOverlayDocumentSnapshot snapshot{};
  snapshot.capture_width = snapshot.capture_height = capture_size;
  ManualOverlayInstance object{};
  object.instance_id = "manual";
  object.mask_region = {0, 0, mask_size, mask_size};
  object.mask.assign(static_cast<std::size_t>(mask_size) * mask_size, 1);
  object.style = ManualOverlayStyle{.g = green, .alpha = 255};
  snapshot.instances.push_back(std::move(object));
  document.publish_snapshot(std::move(snapshot));
}

TEST_CASE(
    "Stationary manual revisions preserve reader pixels through reversed completion or unproved "
    "retirement",
    "[live][cuda][planes]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool unproved = GENERATE(false, true);
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  ScreenIngressFixture fixture(true, [](void* context, cudaError_t error) noexcept {
    auto& first = *static_cast<cudaError_t*>(context);
    if (first == cudaSuccess)
      first = error;
  });
  // CLEANUP-IGNORE: This local input lease must retain custody through manual-overlay assertions; reading its session repeats no capture or transfer implementation.
  auto input = fixture.screen.frame();
  const auto session = input.frame().geometry.identity.session;
  const LiveOutputGeometry geometry{
    {32, 32}, {LiveSource::Screen, {session, 1}, {32, 32}, {0, 0, 32, 32}, false}};
  auto completed = std::make_shared<std::promise<void>>();
  fixture.ingress.set_ready_listener([completed] { test::release_test_promise(*completed); });
  fixture.ingress.start();
  REQUIRE(
      fixture.ingress.ingest_screen(std::move(input), fixture.transfer, geometry, {session, 1}));
  test::await_test_promise(*completed, "stationary screen completion");
  fixture.ingress.complete_screen(fixture.transfer);
  auto source = fixture.ingress.take_latest();
  REQUIRE(source);
  std::optional<DelayedLiveCallback> delayed;
  CUdeviceptr retained_pixel{};
  std::atomic_uint notifications{};
  const auto pixel = [](std::uintptr_t address) {
    std::array<std::uint8_t, 4> value{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(value.data(), reinterpret_cast<const void*>(address),
                                  value.size(), cudaMemcpyDeviceToHost));
    return value;
  };
  const auto publish_mask = [](ManualOverlayDocument& document, LiveManualOverlayWorker& manual,
                               std::uint32_t capture_size, std::uint32_t mask_size,
                               std::uint8_t green) {
    publish_manual_mask(document, capture_size, mask_size, green);
    REQUIRE(manual.render_pending());
    MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
    static_cast<void>(manual.render_pending());
  };
  {
    ManualOverlayDocument document;
    LiveCompletedFramePublication published;
    LiveManualOverlayWorker manual(document, 3, 32, 32, 4, LiveManualOverlayUploadLimits{},
                                   fixture.cuda);
    LiveCompositor compositor(nullptr, &manual, published, 4, 32, 32, fixture.cuda);
    compositor.set_completion_listener([&] { ++notifications; });
    manual.start();
    compositor.start();
    const auto acquire = [&] {
      return take_latest_composite(compositor);
    };
    REQUIRE(compositor.process({source}));
    CHECK_FALSE(compositor.process({source}));
    MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
    REQUIRE(compositor.drain_completions());
    auto original = acquire();
    CHECK(original.view().semantic_transparent);
    CHECK_FALSE(compositor.process({source}));
    const auto semantic_pixel = [&](const LiveCompositeOutputLease& lease) {
      return pixel(lease.view().semantic + lease.view().semantic_pitch_bytes + 4);
    };
    CHECK(semantic_pixel(original)[3] == 0);
    publish_mask(document, manual, 32, 4, 80);
    OverlayView view;
    REQUIRE(manual.try_acquire(manual.latest(), &view));
    retained_pixel = view.rgba + view.pitch_bytes + 4;
    manual.release(view.slot);
    view = {};
    delayed.emplace(unproved);
    REQUIRE(compositor.process({source}));
    REQUIRE(delayed->wait());
    if (!unproved) {
      publish_mask(document, manual, 32, 4, 180);
      REQUIRE(compositor.process({source}));
      MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
      REQUIRE(compositor.drain_completions());
      auto newest = acquire();
      CHECK(newest.frame_revision().frame == original.frame_revision().frame);
      CHECK_FALSE(newest.view().semantic_transparent);
      CHECK(semantic_pixel(newest)[1] == 180);
      delayed->complete();
      REQUIRE(compositor.drain_completions());
      REQUIRE(compositor.newest_revision());
      CHECK(compositor.newest_revision()->revision == newest.frame_revision().revision);
      CHECK(semantic_pixel(newest)[1] == 180);
      CHECK(semantic_pixel(original)[3] == 0);
      std::move(newest).Complete();
    }
    std::move(original).Complete();
    compositor.stop();
    manual.stop();
  }
  if (unproved) {
    const auto before = notifications.load();
    delayed->complete();
    CHECK(notifications.load() == before);
    CHECK(pixel(retained_pixel)[1] == 80);
    CHECK(fixture.physical == cudaErrorLaunchFailure);
  } else
    CHECK(fixture.physical == cudaSuccess);
  if (!unproved) {
    // Present two independently leased slots at each size; the next pass must
    // actually reuse both allocations, including the previously painted outer rows.
    {
      ManualOverlayDocument document;
      LiveCompletedFramePublication publication;
      LiveManualOverlayWorker manual(document, 2U, 32U, 32U, 2U, LiveManualOverlayUploadLimits{},
                                     fixture.cuda);
      LiveCompositor compositor(nullptr, &manual, publication, 2U, 32U, 32U, fixture.cuda);
      manual.start();
      compositor.start();
      using Image = std::array<std::uint8_t, 32 * 32 * 4>;
      std::array<std::uint8_t, 32 * 32 * 3> source_bytes{};
      MMLTK_REQUIRE_CUDA(cudaMemcpy2D(source_bytes.data(), 32 * 3,
                                      reinterpret_cast<const void*>(source->pixels),
                                      source->pitch_bytes, 32 * 3, 32, cudaMemcpyDeviceToHost));
      auto composed = test::allocate_cuda_test_object<Image>();
      test::ScopedTestStream stream;
      std::array<std::uintptr_t, 2> allocations{};
      std::uint64_t sequence = source->frame.sequence;

      struct Stage {
        unsigned size;
        bool dirty;
        bool clear;
      };

      for (const auto [size, dirty, clear] :
           std::array{Stage{32, false, true}, Stage{32, false, false}, Stage{32, true, false},
                      Stage{8, false, true}, Stage{8, false, false}, Stage{32, false, true},
                      Stage{32, false, false}}) {
        if (dirty)
          publish_mask(document, manual, 32, 32, 117);
        else if (size == 8 && clear) {
          ManualOverlayDocumentSnapshot empty{};
          empty.capture_width = empty.capture_height = 32;
          document.publish_snapshot(std::move(empty));
          REQUIRE(manual.render_pending());
          MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
          static_cast<void>(manual.render_pending());
        }
        std::array<LiveCompositeOutputLease, 2> outputs;
        for (auto& output : outputs) {
          auto crop = std::make_shared<DeviceFrameView>(*source);
          crop->frame.sequence = ++sequence;
          crop->width = crop->height = size;
          crop->region.width = crop->region.height = size;
          crop->capture.sampled.width = crop->capture.sampled.height = size;
          std::size_t cleared{};
          REQUIRE(compositor.process({crop}, &cleared));
          MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
          REQUIRE(compositor.drain_completions());
          output = take_latest_composite(compositor);
          const auto& view = output.view();
          const auto slot = output.frame_revision().slot;
          REQUIRE(slot < allocations.size());
          auto& allocation = allocations[slot];
          if (!allocation)
            allocation = view.semantic;
          CHECK(allocation == view.semantic);
          CHECK(cleared == (clear ? size * size * 4U : 0U));
          CHECK(view.semantic_transparent == !dirty);
          REQUIRE(view.width == size);
          REQUIRE(view.height == size);
          Image clean{}, semantic{}, display{};
          const auto row = size * 4U;
          read_output_rgba(view, gpu::ImagePlaneKind::Clean, {size, size}, clean);
          read_output_rgba(view, gpu::ImagePlaneKind::Semantic, {size, size}, semantic);
          const auto dimension = static_cast<int>(size);
          REQUIRE(mmltk::backend::imaging::raster::finalize_rgba(
                      {.clean = {reinterpret_cast<const std::uint8_t*>(view.clean),
                                 view.clean_pitch_bytes, dimension, dimension},
                       .semantic = {reinterpret_cast<const std::uint8_t*>(view.semantic),
                                    view.semantic_pitch_bytes, dimension, dimension},
                       .destination = {reinterpret_cast<std::uint8_t*>(composed.get()), row,
                                       dimension, dimension},
                       .stream = {stream.get()}}) == cudaSuccess);
          MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(display.data(), composed.get(), row * size,
                                             cudaMemcpyDeviceToHost, stream.get()));
          MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(stream.get()));
          for (unsigned y = 0; y < size; ++y)
            for (unsigned x = 0; x < size; ++x) {
              const auto offset = y * row + x * 4U;
              const auto source_offset = (32U * y + x) * 3U;
              for (unsigned c = 0; c < 4U; ++c) {
                const auto expected = c == 3U ? 255U : source_bytes[source_offset + 2U - c];
                REQUIRE(clean[offset + c] == expected);
                if (!dirty)
                  REQUIRE(semantic[offset + c] == 0U);
                REQUIRE(display[offset + c] == (dirty ? semantic[offset + c] : expected));
              }
              if (dirty) {
                REQUIRE(semantic[offset + 1U] == 117U);
                REQUIRE(semantic[offset + 3U] == 255U);
              }
            }
        }
        REQUIRE(outputs[0].frame_revision().slot != outputs[1].frame_revision().slot);
        for (auto& output : outputs)
          std::move(output).Complete();
      }
      compositor.stop();
      manual.stop();
    }
    // One physical slot must recover its host staging after refused growth while
    // retaining the smaller device allocation; a different slot cannot mask it.
    ManualOverlayDocument document;
    LiveManualOverlayWorker manual(document, 1, 128, 128, 1, LiveManualOverlayUploadLimits{},
                                   fixture.cuda);
    manual.start();
    const auto check_mask = [&](std::uint8_t green) {
      OverlayView view;
      REQUIRE(manual.try_acquire(manual.latest(), &view));
      CHECK(view.slot == 0);
      CHECK(pixel(view.rgba)[1] == green);
      manual.release(view.slot);
    };
    publish_mask(document, manual, 128, 16, 80);
    check_mask(80);
    {
      LiveCompletedFramePublication publication;
      LiveCompositor compositor(nullptr, &manual, publication, 1, 32, 32, fixture.cuda);
      compositor.start();
      REQUIRE(compositor.process({source}));
    }
    publish_mask(document, manual, 128, 16, 120);
    check_mask(120);
    const test::ScopedTestCleanup disarm([] { refuse_allocation = RefuseAllocation::None; });
    refuse_allocation = RefuseAllocation::PortableHost;
    publish_mask(document, manual, 128, 128, 140);
    REQUIRE(refuse_allocation.load() == RefuseAllocation::None);
    CHECK(manual.latest().slot < 0);
    CHECK(fixture.physical == cudaSuccess);
    publish_mask(document, manual, 128, 16, 210);
    OverlayView held;
    REQUIRE(manual.try_acquire(manual.latest(), &held));
    manual.stop();
    CHECK(pixel(held.rgba)[1] == 210);
    manual.release(held.slot);
    CHECK(fixture.physical == cudaSuccess);
  }
  fixture.ingress.settle();
  REQUIRE(fixture.transfer.close().ok());
}

TEST_CASE("Monitor coordinate identity follows the selected source and its oriented pixels") {
  LiveRegion region({800, 700}, LiveSource::Screen, kDefaultLiveCrop, {{0, 0, kDefaultLiveCrop}});
  capture::ScreenGeometry source{{17, 1}, 1920, 1080, {0, 0, 1920, 1080}, 0};
  REQUIRE(region.observe(source));
  CHECK(region.facts().default_crop == VisualRegion{640, 220, 640, 640});
  CHECK(region.output().extent == VisualExtent{800, 450});
  auto first = region.facts().identity;
  CHECK_FALSE(region.edit(LiveCrop{first, {{UINT32_MAX, 0, 2, 2}}}));
  CHECK_FALSE(region.edit(LiveCrop{first, {{0, 0, 801, 1}}}));
  CHECK_FALSE(region.edit(UndoLiveCrop{first}));
  REQUIRE(region.edit(LiveCrop{first, {{1400, 800, 500, 200}}}));
  REQUIRE(region.facts().previous_crop == region.facts().default_crop);
  CHECK_FALSE(region.edit(UndoLiveCrop{{first.session + 1, first.generation}}));
  REQUIRE(region.edit(UndoLiveCrop{first}));
  CHECK(region.facts().committed == region.facts().default_crop);
  CHECK_FALSE(region.facts().previous_crop);
  CHECK_FALSE(region.edit(UndoLiveCrop{first}));
  REQUIRE(region.edit(BeginLiveCrop{}));
  REQUIRE(region.edit(LiveCrop{first, {{1400, 800, 500, 200}}}));
  REQUIRE(region.edit(BeginLiveCrop{}));
  source.identity.generation++;
  CHECK_FALSE(region.observe(source));
  CHECK(region.facts().identity == first);
  CHECK(region.facts().previous_crop == region.facts().default_crop);
  CHECK(region.facts().committed == VisualRegion{1400, 800, 500, 200});
  source.visible = {0, 0, 300, 400};
  source.transform = 1;
  REQUIRE(region.observe(source));
  CHECK(region.facts().identity != first);
  CHECK_FALSE(region.facts().previous_crop);
  CHECK(region.facts().crop_refusal.has_value());
  REQUIRE(region.facts().rejected_placements.size() == 1);
  CHECK(region.facts().rejected_placements.front().extent == VisualExtent{500, 200});
  CHECK_FALSE(region.edit(CancelLiveCrop{}));
  CHECK(region.facts().default_crop == VisualRegion{0, 0, 400, 300});
  CHECK_FALSE(region.edit(LiveCrop{first, {{0, 0, 2, 2}}}));
  auto previous = region.facts().identity;
  source.identity = {18, 1};
  REQUIRE(region.observe(source));
  CHECK(region.facts().crop_refusal.has_value());
  CHECK_FALSE(region.edit(LiveCrop{previous, {{0, 0, 2, 2}}}));
}

TEST_CASE("Camera regions start at full source and invalidate drafts when the source changes",
          "[live][camera][crop]") {
  LiveRegion region({1920, 1080}, LiveSource::VideoDevice);
  CHECK(region.facts().mode == LiveCaptureMode::WaitingForSource);
  REQUIRE(region.observe({17, 1}, {1920, 1080}));
  CHECK(region.facts().mode == LiveCaptureMode::Editing);
  CHECK(region.facts().default_crop == VisualRegion{640, 220, 640, 640});
  CHECK(region.output().extent == VisualExtent{1920, 1080});
  CHECK(region.output().capture.source == LiveSource::VideoDevice);
  const auto original = region.facts().identity;
  CHECK_FALSE(region.observe({17, 2}, {1920, 1080}));
  REQUIRE(region.edit(LiveCrop{original, {{901, 221, 641, 479}}}));
  CHECK(region.output().extent == VisualExtent{641, 479});
  CHECK_FALSE(region.output().capture.preview);
  CHECK(region.facts().previous_crop == VisualRegion{0, 0, 1920, 1080});
  REQUIRE(region.observe({17, 3}, {800, 600}));
  CHECK(region.facts().crop_refusal.has_value());
  CHECK_FALSE(region.facts().previous_crop);
  REQUIRE(region.facts().mode == LiveCaptureMode::Editing);
  CHECK_FALSE(region.edit(LiveCrop{original, {{0, 0, 100, 100}}}));
  REQUIRE(region.observe({18, 1}, {1920, 1080}));
  CHECK(region.facts().mode == LiveCaptureMode::Editing);
  CHECK(region.facts().committed == VisualRegion{0, 0, 1920, 1080});
}

TEST_CASE("Live centers the preferred crop within each source and receiver dimension",
          "[live][crop]") {
  LiveRegion region({120, 220}, LiveSource::VideoDevice, {300, 90});
  REQUIRE(region.observe({8, 1}, {100, 300}));
  CHECK(region.facts().default_crop == VisualRegion{0, 105, 100, 90});
  REQUIRE(region.observe({9, 1}, {200, 70}));
  CHECK(region.facts().default_crop == VisualRegion{40, 0, 120, 70});
  CHECK_FALSE(region.edit(LiveCrop{region.facts().identity, {}}));
}

static LiveRegion observed_video_layout(const std::vector<LiveCropPlacement>& placements) {
  LiveRegion region({1920, 1080}, LiveSource::VideoDevice, kDefaultLiveCrop, placements);
  REQUIRE(region.observe({8, 1}, {1920, 1080}));
  return region;
}

TEST_CASE("Live crop model assignments allow nested crops and survive undo and source resizing",
          "[live][crop][multicrop][models]") {
  const std::vector<LiveCropPlacement> placements{{0, 0, {350, 350}, {1}},
                                                  {0, 0, {100, 100}, {2, {"person"}}}};
  auto region = observed_video_layout(placements);
  const auto initial = region.facts();
  REQUIRE_FALSE(initial.crop_refusal);
  REQUIRE(initial.regions == std::vector<VisualRegion>{{785, 365, 350, 350}, {910, 490, 100, 100}});
  CHECK(initial.admitted_placements() == placements);
  CHECK(initial.default_routes == initial.routes);
  LiveCrop edit{initial.identity, initial.regions, initial.routes};
  edit.routes.pop_back();
  CHECK_FALSE(region.edit(edit));
  edit.routes.push_back({1});
  CHECK_FALSE(region.edit(edit));
  edit.routes.back().slot = kLiveModelSlots;
  CHECK_FALSE(region.edit(edit));
  edit.routes.back().slot = 3;
  REQUIRE(region.edit(edit));
  CHECK(region.facts().routes == edit.routes);
  REQUIRE(region.edit(UndoLiveCrop{initial.identity}));
  CHECK(region.facts().routes == initial.routes);
  REQUIRE(region.observe({8, 1}, {1280, 720}));
  CHECK(region.facts().admitted_placements() == placements);
}

TEST_CASE("Live crop layouts retain centered offsets and atomically edit and undo every region",
          "[live][crop][multicrop]") {
  const std::vector<LiveCropPlacement> placements{{0, -50}, {-450, 0}, {450, 0}};
  auto region = observed_video_layout(placements);
  const auto initial = region.facts();
  REQUIRE(initial.regions == std::vector<VisualRegion>{
                               {744, 274, 432, 432}, {294, 324, 432, 432}, {1194, 324, 432, 432}});
  CHECK(initial.committed == VisualRegion{294, 274, 1332, 482});
  const auto retained_geometry = region.output().capture;
  CHECK(std::ranges::equal(retained_geometry.crop_regions, initial.regions));
  CHECK(initial.admitted_placements() == placements);
  auto changed = initial.regions;
  changed[0].x += 10;
  changed.push_back({30, 20, 80, 90});
  REQUIRE(region.edit(LiveCrop{initial.identity, changed}));
  CHECK(region.facts().regions == changed);
  CHECK(std::ranges::equal(region.output().capture.crop_regions, changed));
  CHECK(std::ranges::equal(retained_geometry.crop_regions, initial.regions));
  CHECK(region.output().extent == VisualExtent{1596, 736});
  LiveRegion restored({1920, 1080}, LiveSource::VideoDevice, kDefaultLiveCrop,
                      region.facts().admitted_placements());
  REQUIRE(restored.observe({9, 1}, {1920, 1080}));
  CHECK(restored.facts().regions == changed);
  REQUIRE(region.edit(BeginLiveCrop{}));
  REQUIRE(
      region.edit(LiveCrop{initial.identity, changed, std::vector<LiveCropRoute>(changed.size())}));
  CHECK(region.facts().routes.empty());
  REQUIRE(region.edit(UndoLiveCrop{initial.identity}));
  CHECK(region.facts().regions == initial.regions);
  REQUIRE(region.edit(BeginLiveCrop{}));
  changed[2].x = 1900;
  CHECK_FALSE(region.edit(LiveCrop{initial.identity, changed}));
  CHECK(region.facts().regions == initial.regions);
}

TEST_CASE(
    "Live keeps rejected signed crops editable and commits full source without freezing dimensions",
    "[live][crop][dma_capture]") {
  const std::vector<LiveCropPlacement> invalid{{0, 0, {500, 500}},
                                               {-490, 0, {500, 500}},
                                               {INT32_MAX, 0, {UINT32_MAX, 500}},
                                               {0, INT32_MIN, {0, 1}}};
  LiveRegion region({1920, 1080}, LiveSource::VideoDevice, kDefaultLiveCrop, invalid);
  REQUIRE(region.edit(CancelLiveCrop{}));
  REQUIRE(region.observe({5, 1}, {1920, 1080}));
  const auto stale = region.facts().identity;
  CHECK(region.output().capture.preview);
  CHECK(region.facts().rejected_placements == invalid);
  REQUIRE(region.facts().crop_refusal ==
          "Saved Live crop falls outside the source. Correct its size or offset.");
  const auto cancel = region.edit(CancelLiveCrop{});
  CHECK_FALSE(cancel);
  CHECK(cancel.message == *region.facts().crop_refusal);
  REQUIRE(region.observe({5, 2}, {1919, 1079}));
  CHECK(region.facts().rejected_placements == invalid);
  CHECK(region.facts().regions.empty());
  CHECK_FALSE(region.edit(LiveCrop{stale, {}}));
  REQUIRE(region.observe({5, 3}, {1920, 1080}));
  const auto id = region.facts().identity;
  const LiveCrop touching{id, {{710, 290, 500, 500}, {210, 290, 500, 500}, {1210, 290, 500, 500}}};
  auto overlap = touching;
  ++overlap.regions[1].x;
  CHECK_FALSE(region.edit(overlap));
  CHECK(region.facts().rejected_placements == invalid);
  REQUIRE(region.edit(touching));
  CHECK_FALSE(region.facts().crop_refusal);
  CHECK(region.facts().rejected_placements.empty());
  CHECK_FALSE(region.facts().previous_crop);
  REQUIRE(region.edit(BeginLiveCrop{}));
  REQUIRE(region.edit(LiveCrop{id, {}}));
  CHECK(region.facts().full_source);
  CHECK(region.facts().regions == std::vector<VisualRegion>{{0, 0, 1920, 1080}});
  REQUIRE(region.edit(UndoLiveCrop{id}));
  CHECK(region.facts().regions == touching.regions);
  REQUIRE(region.edit(BeginLiveCrop{}));
  REQUIRE(region.edit(LiveCrop{id, {}}));
  REQUIRE(region.observe({5, 4}, {800, 600}));
  CHECK(region.facts().committed == VisualRegion{0, 0, 800, 600});
  CHECK(region.facts().full_source);
}

TEST_CASE(
    "An empty Live request follows source geometry independently of authored full-size rectangles",
    "[live][crop][dma_capture]") {
  const std::vector<LiveCropPlacement> saved{{0, 0, {40, 30}}};
  LiveRegion region({80, 60}, LiveSource::Screen, kDefaultLiveCrop, saved);
  REQUIRE(region.observe({7, 1}, {80, 60}));
  const auto first = region.facts().identity;
  REQUIRE(region.edit(LiveCrop{first, {}}));
  CHECK(region.facts().admitted_placements().empty());
  REQUIRE(region.edit(BeginLiveCrop{}));
  REQUIRE(region.edit(LiveCrop{first, {{0, 0, 80, 60}}}));
  CHECK(region.facts().admitted_placements() == std::vector<LiveCropPlacement>{{0, 0, {80, 60}}});
  CHECK(region.facts().previous_full_source);
  REQUIRE(region.edit(UndoLiveCrop{first}));
  CHECK(region.facts().admitted_placements().empty());
  REQUIRE(region.observe({7, 2}, {100, 60}));
  const auto& refused = region.facts();
  REQUIRE(refused.crop_refusal == "Live image exceeds receiver capacity. Select a smaller crop.");
  CHECK(refused.full_source);
  CHECK(refused.rejected_placements.empty());
  CHECK(refused.regions.empty());
  CHECK_FALSE(refused.committed.valid());
  CHECK_FALSE(refused.default_regions.empty());
  CHECK_THROWS_AS(static_cast<void>(refused.admitted_placements()), std::invalid_argument);
  CHECK(region.output().capture.preview);
  CHECK(region.output().capture.crop_regions.empty());
  CHECK_FALSE(region.edit(CancelLiveCrop{}));
  CHECK_FALSE(region.edit(UndoLiveCrop{refused.identity}));
  REQUIRE(region.observe({7, 3}, {70, 50}));
  CHECK_FALSE(region.facts().crop_refusal);
  CHECK(region.facts().committed == VisualRegion{0, 0, 70, 50});
  REQUIRE(region.edit(CancelLiveCrop{}));
  CHECK(region.facts().mode == LiveCaptureMode::Processing);
  REQUIRE(region.observe({8, 1}, {70, 50}));
  CHECK(region.facts().admitted_placements() == saved);
}

TEST_CASE(
    "Live playback advances on distinct processed intervals and eases toward available history",
    "[live][tracking][timing]") {
  const auto fps = GENERATE(60U, 120U);
  LivePlaybackClock clock;
  const auto step = [&](std::uint64_t i, unsigned target,
                        unsigned available = kLiveTrackingHistory) {
    const capture::SourceArrival arrival{1, 1 + i * 3, 1 + i * 1'000'000'000ULL / fps};
    REQUIRE(clock.advance(arrival, target, available));
    CHECK_FALSE(clock.advance(arrival, target, available));
    return i - clock.depth();
  };
  CHECK_FALSE(clock.needs_copy());
  CHECK(step(0, 5) == 0);
  for (unsigned i = 1; i <= 40; ++i) {
    CHECK(clock.needs_copy() == (i >= 8));
    CHECK(step(i, 5) == i - i / 8);
  }
  const auto settled = step(41, 5);
  for (unsigned i = 1; i <= fps; ++i)
    CHECK(step(41 + i, 5) == settled + i);
  for (unsigned i = 1; i <= 16; ++i)
    CHECK(step(41 + fps + i, 5, 3) == settled + fps + i + i / 8);
  CHECK(clock.depth() == 3);
  for (unsigned i = 1; i <= 8; ++i)
    static_cast<void>(step(57 + fps + i, 2));
  CHECK(clock.depth() == 2);
  for (unsigned i = 1; i <= 16; ++i)
    static_cast<void>(step(65 + fps + i, 0));
  CHECK(clock.depth() == 0);
  CHECK_FALSE(clock.needs_copy());
  REQUIRE(clock.advance({2, 1}, 5, 5));
  CHECK(clock.depth() == 0);
}

TEST_CASE("Live pacing preserves measured age and the unpaced freshness limit",
          "[live][tracking][telemetry]") {
  const LivePacing delay{5, 5, 15, 41.67};
  LivePerformance metrics;
  auto& timing = metrics.timing;
  timing.source_session = 7;
  timing.newest_ordinal = 46;
  const capture::SourceArrival arrival{7, 21, 1'000'000};
  LiveSourceProgress progress;
  progress.install(3);
  progress.arrived({7, 46});
  CHECK_FALSE(progress.admits(arrival, 3));
  CHECK(progress.admits(arrival, 3, delay));
  CHECK_FALSE(progress.admits(arrival, 4, delay));
  CHECK_FALSE(progress.admits({8, 21}, 3, delay));
  CHECK_FALSE(progress.admits(arrival, 3, {kLiveTrackingHistory + 1, 5, 15}));
  progress.arrived({7, 47});
  CHECK_FALSE(progress.admits(arrival, 3, delay));
  performance::DisplayTiming display;
  display.committed({arrival, 1, 50'000'000, 3, 1, 1, delay}, {5'000'000, false});
  display.merge(metrics);
  CHECK(timing.pacing.frames == 0);
  REQUIRE(display.presented(
      timing, {7, 1, 55'000'000, LivePresentationStatus::Presented, 1, 1, 0, 0, 1}, 60'000'000));
  display.merge(metrics);
  CHECK(timing.pacing == delay);
  CHECK(timing.source_to_display.latest_ms == 54);
  CHECK(timing.display_frames_behind == 25);
  REQUIRE(display.retire_peer(61'000'000));
  display.merge(metrics);
  CHECK(timing.pacing == LivePacing{});
}

TEST_CASE("Hold next consumes a new empty analysis without resubmitting stationary pixels",
          "[live][cuda][tracking]") {
  MMLTK_SKIP_IF_NO_CUDA();
  StartupOwner owner;
  auto config = owner.AnalyzerConfiguration();
  gpu::ResourceOwnerCommandAuthority commands{config.resource_worker};
  std::atomic<cudaError_t> physical{cudaSuccess};
  LivePhysicalCudaContext cuda(commands.binding(), observed_cuda_device(physical),
                               gpu::cuda_runtime_device_api());
  test::TestNotification changed;
  auto stream = std::make_shared<test::ScopedTestStream>(0);
  LiveAnalyzerWorker worker(config, changed.sink(), {0});
  LiveCompletedFramePublication published;
  LiveCompositor compositor(&worker, nullptr, published, 2, 1, 1, cuda);
  compositor.start();
  const test::ScopedTestCleanup stop([&] { worker.stop(); });
  worker.configure(true, {});
  worker.replace(single_model([](auto lane, std::stop_token) {
                   auto provider = std::make_shared<PlaneTestProvider>(lane.native_handle,
                                                                       PlaneInputs{.empty = true});
                   provider->startup_primed = true;
                   return provider;
                 }),
                 cuda.release_status());
  for (std::uint64_t sequence : {1U, 2U}) {
    const capture::SourceArrival arrival{1, sequence, sequence};
    worker.arrived(arrival);
    worker.offer(single_pixel_input(stream, sequence, {}, arrival));
    REQUIRE(changed.Wait(
        [&] {
          const auto input = worker.latest_completed();
          return input.source() && input.source()->frame.sequence == sequence;
        },
        10s));
    REQUIRE(compositor.process(worker.latest_completed()));
    MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
    REQUIRE(compositor.drain_completions());
    auto lease = take_latest_composite(compositor);
    REQUIRE(lease.frame_revision().frame.sequence == sequence);
    REQUIRE(lease.view().analysis->analyzed());
    CHECK(lease.view().analysis->decisions()->candidates.empty());
    std::move(lease).Complete();
    if (sequence == 1) {
      worker.configure(true, {}, false);
      REQUIRE(worker.latest_completed().source());
      CHECK_FALSE(compositor.process(worker.latest_completed()));
    }
  }
  CHECK(physical.load() == cudaSuccess);
}

struct PlaybackFixture final {
  StartupOwner owner;
  LiveDataPlaneConfig config = owner.AnalyzerConfiguration();
  test::TestNotification changed;
  std::shared_ptr<test::ScopedTestStream> stream = std::make_shared<test::ScopedTestStream>(0);
  std::shared_ptr<LiveCudaReleaseStatus> release =
      std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  std::array<std::weak_ptr<const LiveDetectionCompletion>, 160> samples;
  LiveAnalyzerWorker worker{config, changed.sink(), {0}};

  PlaybackFixture() {
    config.analysis_slots = config.composite_slots = 1;
    config.detection_completed = [this](const auto& result) {
      samples.at(result->frame().sequence) = result;
    };
  }

  LiveAnalyzedInput offer(std::uint64_t n) {
    const capture::SourceArrival arrival{1, 2 * n, 1 + n * 8'333'333};
    worker.arrived(arrival);
    worker.offer(single_pixel_input(
        stream, n, std::array<std::uint8_t, 3>{static_cast<std::uint8_t>(n), 12, 35}, arrival));
    LiveAnalyzedInput selected;
    REQUIRE(changed.Wait(
        [&] {
          selected = worker.latest_completed();
          return selected.source() &&
                 selected.source()->arrival.ordinal + selected.pacing.source_frames ==
                     arrival.ordinal;
        },
        10s));
    REQUIRE(selected.HasFinalDecisions());
    CHECK(selected.completion == samples.at(selected.source()->frame.sequence).lock());
    CHECK(selected.source()->frame.sequence + selected.pacing.frames == n);
    CHECK(selected.pacing.source_frames == 2 * selected.pacing.frames);
    return selected;
  }
};

TEST_CASE(
    "Live playback budgets varying device planes and retained assistance while readers retire",
    "[live][cuda][tracking]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool assist = GENERATE(false, true);
  PlaybackFixture fixture;
  auto& worker = fixture.worker;
  // Five two-candidate images fit without assistance. Refined masks and
  // previews leave room for four. Two readers and the current frame are
  // independent of playback. Smaller single-candidate images fit full depth.
  fixture.config.playback_bytes = 548;
  worker.configure(
      true, {.tracking = {.smooth_boxes = true, .pace_to_annotations = true, .history_frames = 4}});
  if (assist) {
    auto policy = std::make_shared<LivePolicyRead>();
    policy->policy.layers = {additive_color_layer({.id = {1}})};
    worker.configure_policy(policy, {1, {LiveAssistView::Combined}});
  }
  std::uint64_t submitted{};
  const test::ScopedTestCleanup stop([&] { worker.stop(); });
  worker.replace(
      single_model([&](auto lane, std::stop_token) {
        auto provider = std::make_shared<PlaneTestProvider>(
            lane.native_handle,
            PlaneInputs{.submitted = [&](LiveFrameId frame) { submitted = frame.sequence; },
                        .allocation =
                            [&](auto& output) {
                              const bool small =
                                  submitted <= 48 ? submitted % 2 != 0 : submitted <= 96;
                              output.count.SetKnown(small ? 1 : 2, output.value_capacity);
                            },
                        .names = {"one", "two"},
                        .categories = {0, 1},
                        .boxes = {{0, 0, 1, 1}, {0, 0, 1, 1}}});
        provider->startup_primed = true;
        return provider;
      }),
      fixture.release);
  std::shared_ptr<const LiveCandidateProduct> reader;
  LiveRetainedMasks escaped;
  DeviceFrameLease clean;
  for (unsigned n = 1; n <= 144; ++n) {
    CAPTURE(n, assist);
    const auto shown = fixture.offer(n);
    REQUIRE(fixture.samples.at(n).lock());
    CHECK(worker.state().error.empty());
    CHECK(shown.pacing.requested_frames == 4);
    if (assist) {
      REQUIRE(shown.preview);
      REQUIRE(shown.decisions->Refinement(0));
      CHECK(shown.decisions->preview_applied);
    }
    if ((n >= 25 && n <= 48) || n >= 128) {
      CHECK(shown.pacing.limited);
      CHECK(shown.pacing.frames == (assist ? 1U : 2U));
    }
    if (n >= 88 && n <= 96) {
      CHECK_FALSE(shown.pacing.limited);
      CHECK(shown.pacing.frames == 4);
    }
    if (n == 25) {
      reader = shown.completion->candidates();
      escaped = reader->regions().front().masks;
      clean = shown.source();
    }
    if (n == 32) {
      REQUIRE(reader.use_count() == 1);
      test::launch_async([last = std::move(reader)]() mutable { last.reset(); }).get();
    }
    if (n > 32 && clean) {
      CHECK(shown.source()->pixels != clean->pixels);
      CHECK(shown.completion->candidates()->regions().front().masks.plane.address !=
            escaped.plane.address);
      if (n == 47) {
        std::uint8_t marker{};
        MMLTK_REQUIRE_CUDA(cudaMemcpy(&marker, reinterpret_cast<const void*>(clean->pixels), 1,
                                      cudaMemcpyDeviceToHost));
        CHECK(marker == clean->frame.sequence);
        test::launch_async([source = std::move(clean), mask = std::move(escaped)]() mutable {
          source.reset();
          mask = {};
        }).get();
      }
    }
  }
  const auto generation = worker.latest_completed().generation();
  auto hidden = worker.latest_completed().display;
  hidden.labels = hidden.boxes = hidden.skeletons = false;
  hidden.neon_masks = true;
  hidden.mask_opacity = 0;
  worker.configure(true, hidden);
  for (unsigned n = 145; n <= 152; ++n) {
    const auto shown = fixture.offer(n);
    CHECK(shown.pacing.requested_frames == 0);
    CHECK(shown.pacing.frames == (assist ? 1U : 2U) - (n == 152));
  }
  // A capture recovery can preserve session and geometry. Input retirement
  // alone must still prevent any old image from entering the next generation.
  worker.reset_input();
  hidden.boxes = true;
  worker.configure(true, hidden);
  const auto restarted = fixture.offer(153);
  CHECK(restarted.generation() != generation);
  CHECK(restarted.pacing.frames == 0);
  CHECK(fixture.samples.at(152).expired());
  CHECK(fixture.release->status() == cudaSuccess);
}

TEST_CASE("Live pacing selects one clean GPU image with its exact observations and mask custody",
          "[live][cuda][tracking]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto history = GENERATE(4U, 5U);
  PlaybackFixture fixture;
  auto& worker = fixture.worker;
  const auto& release = fixture.release;
  LiveDisplaySettings display{.tracking = {.enabled = history == 4,
                                           .smooth_boxes = true,
                                           .pace_to_annotations = true,
                                           .history_frames = history}};
  worker.configure(true, display);
  REQUIRE(fixture.config.result_slot_count() < history);
  std::uint64_t submitted{};
  std::uintptr_t first_copied_boxes{};
  std::array<float, 4> box{};
  const auto x = [](std::uint64_t n) {
    return n % 3 == 0 ? .125F : 0.F;
  };
  const test::ScopedTestCleanup stop([&] { worker.stop(); });
  worker.replace(
      single_model([&](auto lane, std::stop_token) {
        const auto work = reinterpret_cast<cudaStream_t>(lane.native_handle);
        auto provider = std::make_shared<PlaneTestProvider>(
            lane.native_handle,
            PlaneInputs{.submitted = [&](LiveFrameId frame) { submitted = frame.sequence; },
                        .allocation =
                            [&, work](auto& output) {
                              if (submitted == 9) {
                                first_copied_boxes = output.boxes_xyxy.address;
                                output.proposals_available = false;
                              }
                              if (submitted > 55 && submitted <= 95) {
                                output.count.SetKnown(0, output.value_capacity);
                                return;
                              }
                              box = {x(submitted), 0, 1, 1};
                              gpu::ensure_cuda_ok(
                                  cudaMemcpyAsync(
                                      reinterpret_cast<void*>(output.boxes_xyxy.address),
                                      box.data(), sizeof(box), cudaMemcpyHostToDevice, work),
                                  "place playback detection");
                              gpu::ensure_cuda_ok(
                                  cudaMemsetAsync(reinterpret_cast<void*>(output.masks.address),
                                                  static_cast<int>(submitted), 1, work),
                                  "mark playback mask");
                            },
                        .categories = {0},
                        .boxes = {{0, 0, 1, 1}}});
        provider->startup_primed = true;
        return provider;
      }),
      release);
  const auto offer = [&](std::uint64_t n, std::uint32_t depth) {
    auto selected = fixture.offer(n);
    REQUIRE(selected.pacing.frames == depth);
    return selected;
  };
  LiveAnalyzedInput held;
  for (std::uint32_t n = 1; n <= 55; ++n) {
    const auto depth = std::min(history, (n - 1) / 8);
    if (n == 43 || n == 47 || n == 51) {
      display.labels = display.boxes = false;
      display.neon_masks = true;
      display.mask_opacity = n == 47 ? 0.F : .25F;
      worker.configure(true, display);
      const auto stationary = worker.latest_completed();
      REQUIRE(stationary.source());
      CHECK(stationary.pacing.frames == history);
      CHECK(stationary.display == display);
    }
    auto selected = offer(n, depth);
    CHECK(selected.pacing.requested_frames == (n >= 47 && n < 51 ? 0U : history));
    const auto id = n - depth;
    CHECK(selected.source()->arrival.ordinal == id * 2);
    if (id == 9) {
      REQUIRE(first_copied_boxes);
      const auto& detached = selected.annotations()->front();
      CHECK(detached.boxes_xyxy.address != 0);
      CHECK(detached.boxes_xyxy.address != first_copied_boxes);
      CHECK(detached.proposals_xyxy.address == 0);
      CHECK(detached.proposals_xyxy.capacity_bytes == 0);
    }
    CHECK_FALSE(selected.pacing.limited);
    const auto& decision = selected.decisions->candidates.at(0);
    CHECK((decision.track_id != 0) == display.tracking.enabled);
    CHECK(decision.raw == .9F);
    CHECK(selected.completion->candidates()->regions().front().boxes_xyxy.front()[0] == x(id));
    if (depth == history) {
      const auto endpoints = x(id - 2) + x(id + 2);
      const auto expected =
          (x(id - 1) + x(id) + x(id + 1) + (history == 4 ? .5F : 1.F) * endpoints) /
          static_cast<float>(history);
      REQUIRE(decision.display_box);
      CHECK(std::abs(decision.display_box->front() - expected) < 1e-6F);
      if (!held.source())
        held = selected;
    }
  }
  REQUIRE(held.source());
  const auto identity = held.source()->frame.sequence;
  for (std::uint32_t n = 56; n <= 95; ++n) {
    const auto depth = history - std::min(history, (n - 55) / 8);
    const auto loss = offer(n, depth);
    CHECK(loss.pacing.requested_frames == 0);
    if (n - depth > 55) {
      CHECK(loss.decisions->candidates.empty());
      if (depth)
        runtime::visit_analysis_planes(loss.annotations()->front(),
                                       [&]<std::meta::info>(auto, const auto& plane) {
                                         CHECK(plane.address == 0);
                                         CHECK(plane.capacity_bytes == 0);
                                       });
    }
  }
  {
    // At zero depth the display reader holds a provider slot. Release it
    // after withdrawal so the next two offers can overlap playback retirement.
    const auto acquired = offer(96, 0);
    CHECK(acquired.pacing.requested_frames == history);
    worker.configure(true, display, false);
    CHECK_FALSE(worker.latest_completed().source());
    CHECK_FALSE(worker.display(acquired));
  }
  worker.configure(true, display);
  {
    const auto resumed = offer(97, 0);
    CHECK(resumed.source()->frame.sequence == 97);
  }
  worker.reset_input();
  CHECK_FALSE(worker.latest_completed().source());
  {
    const auto reset = offer(98, 0);
    CHECK(reset.generation() != held.generation());
  }
  worker.stop();
  std::uint8_t clean{}, mask{};
  MMLTK_REQUIRE_CUDA(cudaMemcpy(&clean, reinterpret_cast<const void*>(held.source()->pixels), 1,
                                cudaMemcpyDeviceToHost));
  MMLTK_REQUIRE_CUDA(cudaMemcpy(&mask,
                                held.completion->candidates()->regions().front().Instance(0).mask,
                                1, cudaMemcpyDeviceToHost));
  CHECK(clean == identity);
  CHECK(mask == identity);
  LiveAnalysisProduct selected, repainted;
  test_support::LiveAnalysisFixture::Display(selected, held);
  HeldReceiverFixture renderer;
  REQUIRE(renderer.Render(selected, repainted, held.decisions->request, {}, display, {}).valid());
  CHECK(repainted.completion() == held.completion);
  CHECK(repainted.decisions()->candidates == held.decisions->candidates);
  auto disabled = display;
  disabled.tracking.enabled = disabled.tracking.smooth_boxes = false;
  LiveAnalysisProduct hidden, restored;
  REQUIRE(renderer.Render(repainted, hidden, held.decisions->request, {}, disabled, {}).valid());
  CHECK(hidden.decisions()->candidates.front().track_id == 0);
  CHECK_FALSE(hidden.decisions()->candidates.front().display_box);
  REQUIRE(renderer.Render(hidden, restored, held.decisions->request, {}, display, {}).valid());
  CHECK(restored.completion() == held.completion);
  CHECK(restored.decisions()->candidates == held.decisions->candidates);
  CHECK(release->status() == cudaSuccess);
}

TEST_CASE(
    "Live tracking preserves identities through weak detections and loss while smoothing only "
    "display boxes",
    "[live][cuda][tracking]") {
  MMLTK_SKIP_IF_NO_CUDA();
  Fixture values;
  TrackingFixture tracking_fixture;
  auto& policy = tracking_fixture.source.policy;
  policy->inherited_confidence = .1F;
  const auto process = [&](float x, float confidence = .9F, bool empty = false,
                           std::uint64_t generation = 1) {
    *values.count = empty ? 0 : 2;
    values.boxes = {{{x, 10, x + 20, 30}, {60, 50, 80, 70}}};
    values.classes = {0, 0};
    values.scores = {confidence, confidence};
    auto annotation = values.Boxes({0, 0, 100, 100});
    return tracking_fixture.Process(
        generation, {100, 100},
        {values.catalog, data::catalog::ClassReferenceDomain::Foreground, 2},
        std::span{&annotation, 1},
        {.enabled = true, .smooth_boxes = true, .history_frames = 3, .lost_frames = 4});
  };
  const auto first = process(10);
  const auto id = first.decisions->candidates[0].track_id;
  REQUIRE(id != 0);
  CHECK(first.decisions->candidates[1].track_id != id);
  auto second = process(12, .15F);
  REQUIRE(second.decisions->candidates[0].track_id == id);
  CHECK(second.decisions->candidates[1].track_id == first.decisions->candidates[1].track_id);
  REQUIRE(second.decisions->candidates[0].display_box);
  CHECK(second.decisions->candidates[0].display_box->at(0) == 11.F);
  CHECK(second.completion->candidates()->regions()[0].boxes_xyxy[0][0] == 12.F);
  tracking_fixture.worker.Evaluate(second, policy, {});
  CHECK(second.decisions->candidates[0].display_box->at(0) == 11.F);
  CHECK(process(14, .9F, true).decisions->candidates.empty());
  auto recovered = process(16);
  CHECK(recovered.decisions->candidates[0].track_id == id);
  CHECK(std::abs(recovered.decisions->candidates[0].display_box->at(0) - 38.F / 3) < 1e-5F);
  CHECK(process(18, .9F, false, 2).decisions->candidates[0].track_id != id);
  const auto weak = process(10, .26F, false, 3);
  auto moved = process(14, .26F, false, 3);
  CHECK(moved.decisions->candidates[0].track_id == weak.decisions->candidates[0].track_id);
  REQUIRE(moved.decisions->candidates[0].display_box);
  CHECK(moved.decisions->candidates[0].display_box->at(0) == 12.F);
  SECTION("Region building remains visible as tracked proposals cross strict admission") {
    policy = std::make_shared<LivePolicyRead>(*policy);
    const auto binding = spatial_binding(moved.completion->capture());
    const auto key = LiveCompiledPolicy::Key(*values.catalog, 0);
    const imaging::VisualRegion area{10, 10, 30, 20};
    policy->policy.regions.push_back({{1}, LiveRuleKind::Allowed, true, key, binding, area});
    auto build =
        additive_color_layer({.id = {1}, .target = key, .binding = binding, .domain = area});
    build.create_mask = true;
    policy->policy.layers.push_back(build);
    for (const auto x : {8.F, 12.F, 16.F, 8.F, 12.F}) {
      CAPTURE(x);
      const auto next = process(x);
      REQUIRE(next.decisions->assist_failure.empty());
      if (x < 10) {
        REQUIRE(next.decisions->authored.size() == 1);
        CHECK(next.decisions->authored.front().mask.bounds == area);
        CHECK_FALSE(next.decisions->candidates[0].display);
      } else {
        CHECK(next.decisions->authored.empty());
        // CLEANUP-IGNORE: Tracked admission must independently prove a refinement exists and retains the allowed region; the cleanup branch checks different bounds.
        REQUIRE(next.decisions->Refinement(0));
        CHECK(next.decisions->Refinement(0)->bounds == area);
        CHECK(next.decisions->candidates[0].display);
        CHECK(next.decisions->candidates[0].display_box == std::array<float, 4>{10, 10, 40, 30});
      }
    }
    return;
  }
  bool clipped{};
  SECTION("Recipe edits use the new refined bounds without old smoothing history") {
  }
  SECTION("Held recipe edits retain identity without stretching the newly cleaned mask") {
    moved = Fixture::RetainDecision(std::move(moved));
  }
  SECTION("Class cutoff feeds scoped cleanup and stable tracking on subsequent frames") {
    clipped = true;
  }
  const auto retained_id = moved.decisions->candidates[0].track_id;
  policy = std::make_shared<LivePolicyRead>(*policy);
  LiveAssistLayer cleanup;
  cleanup.recipe.morphology = imaging::AssistMorphology::Shrink;
  cleanup.recipe.radius = 2;
  cleanup.mask_operation = imaging::AssistMaskOperation::Replace;
  if (clipped) {
    const auto binding = spatial_binding(moved.completion->capture());
    const auto key = LiveCompiledPolicy::Key(*values.catalog, 0);
    const imaging::VisualRegion area{16, 10, 8, 20};
    policy->policy.regions.push_back({{1}, LiveRuleKind::Allowed, true, key, binding, area, true});
    cleanup.target = key;
    cleanup.binding = binding;
    cleanup.domain = area;
  }
  policy->policy.layers.push_back(cleanup);
  ++policy->edit_revision;
  tracking_fixture.worker.Evaluate(moved, policy, {});
  REQUIRE(moved.decisions->refined);
  REQUIRE(moved.decisions->candidates[0].display_box);
  CHECK(moved.decisions->candidates[0].track_id == retained_id);
  CHECK(*moved.decisions->candidates[0].display_box == moved.decisions->groups[0].box);
  if (clipped) {
    REQUIRE(moved.decisions->Refinement(0));
    const auto bounds = moved.decisions->Refinement(0)->bounds;
    CHECK(bounds == imaging::VisualRegion{18, 12, 4, 16});
    for (const auto x : {8.F, 12.F, 16.F}) {
      const auto next = process(x);
      REQUIRE(next.decisions->Refinement(0));
      CHECK(next.decisions->Refinement(0)->bounds == bounds);
      CHECK(next.decisions->candidates[0].display);
      CHECK(*next.decisions->candidates[0].display_box == std::array<float, 4>{18, 12, 22, 28});
    }
  }
}

TEST_CASE("Live stitches crop-edge fragments into one stable tracked object",
          "[live][cuda][tracking][multicrop]") {
  MMLTK_SKIP_IF_NO_CUDA();
  TrackingFixture tracking_fixture;
  auto& policy = tracking_fixture.source.policy;
  SECTION("Unedited observations") {
  }
  SECTION("Refined fragments retain the stitched smoothing transform on a held frame") {
    LiveAssistLayer cleanup;
    cleanup.recipe.remove_islands = true;
    cleanup.mask_operation = imaging::AssistMaskOperation::Replace;
    policy->policy.layers.push_back(cleanup);
  }
  std::array<Fixture, 3> values;
  bool vertical{};
  float second_y{};
  const auto process = [&](bool side_wins, float shift, int extra_class = -1, float start = 70,
                           float end = 138, bool tracking = true) {
    std::array<Fixture::RuntimeAnnotation, 3> annotations;
    for (std::uint32_t r = 0; r < values.size(); ++r) {
      auto& value = values[r];
      *value.count = extra_class < 0 ? 1 : 2;
      const auto x = static_cast<float>(r * 64);
      value.boxes[0] = {std::max(0.F, start + shift - x), 10, std::min(80.F, end + shift - x), 50};
      value.classes[0] = 0;
      value.scores[0] = r == (side_wins ? 0U : 1U) ? .9F : .7F;
      value.boxes[1] = value.boxes[0];
      value.boxes[1][1] += second_y;
      value.boxes[1][3] += second_y;
      if (vertical)
        for (auto& box : value.boxes) {
          std::swap(box[0], box[1]);
          std::swap(box[2], box[3]);
        }
      value.classes[1] = extra_class;
      value.scores[1] = .6F;
      annotations[r] = value.Boxes(vertical ? runtime::AnalysisRegion{0, r * 64, 100, 80}
                                            : runtime::AnalysisRegion{r * 64, 0, 80, 100});
    }
    return tracking_fixture.Process(
        1, vertical ? VisualExtent{100, 208} : VisualExtent{208, 100},
        {values[0].catalog, data::catalog::ClassReferenceDomain::Foreground, 2}, annotations,
        {.enabled = tracking, .smooth_boxes = tracking, .history_frames = 3});
  };
  std::uint64_t identity{};
  for (const auto side_wins : {false, true, false, true}) {
    auto input = process(side_wins, 0);
    const auto& candidates = input.decisions->candidates;
    REQUIRE(std::ranges::count(candidates, true, &LiveDecision::display) == 1);
    CHECK(std::ranges::count(candidates, true, &LiveDecision::duplicate) == 2);
    const auto& shown = *std::ranges::find(candidates, true, &LiveDecision::display);
    REQUIRE(shown.display_box);
    CHECK(*shown.display_box == std::array<float, 4>{70, 10, 138, 50});
    if (!identity)
      identity = shown.track_id;
    CHECK(shown.track_id == identity);
    CHECK(input.completion->candidates()->regions()[0].boxes_xyxy[0][2] == 80.F);
  }
  const auto moved = process(false, 3);
  const auto& shown = *std::ranges::find(moved.decisions->candidates, true, &LiveDecision::display);
  CHECK(shown.track_id == identity);
  REQUIRE(shown.display_box);
  CHECK(*shown.display_box == std::array<float, 4>{71, 10, 139, 50});
  auto held = Fixture::RetainDecision(moved);
  tracking_fixture.worker.Evaluate(held, policy, {});
  const auto& retained =
      *std::ranges::find(held.decisions->candidates, true, &LiveDecision::display);
  CHECK(retained.track_id == shown.track_id);
  CHECK(retained.display_box == shown.display_box);
  const auto duplicate = process(false, 3, 0);
  CHECK(std::ranges::count(duplicate.decisions->candidates, true, &LiveDecision::display) == 1);
  CHECK(std::ranges::count(duplicate.decisions->candidates, true, &LiveDecision::duplicate) == 5);
  const auto distinct = process(false, 3, 1);
  CHECK(std::ranges::count(distinct.decisions->candidates, true, &LiveDecision::display) == 2);
  CHECK(std::ranges::count(distinct.decisions->candidates, true, &LiveDecision::duplicate) == 4);
  // No crop contains this object. Match its common pixels across each seam,
  // including the third crop reached through the middle fragment.
  for (const bool transpose : {false, true}) {
    vertical = transpose;
    for (const auto side_wins : {true, false}) {
      const auto spanning = process(side_wins, 0, -1, 10, 198, false);
      REQUIRE(std::ranges::count(spanning.decisions->candidates, true, &LiveDecision::display) ==
              1);
      REQUIRE(spanning.decisions->groups.size() == 1);
      CHECK(spanning.decisions->Members(spanning.decisions->groups.front()).size() == 3);
      const auto& merged =
          *std::ranges::find(spanning.decisions->candidates, true, &LiveDecision::display);
      REQUIRE(merged.display_box);
      const std::array<float, 4> expected =
          vertical ? std::array<float, 4>{10, 10, 50, 198} : std::array<float, 4>{10, 10, 198, 50};
      CHECK(*merged.display_box == expected);
      CHECK(merged.track_id == 0);  // Stitching is independent of tracking and smoothing.
    }
    const auto classes = process(true, 0, 1, 10, 198, false);
    CHECK(std::ranges::count(classes.decisions->candidates, true, &LiveDecision::display) == 2);
    second_y = 45;
    const auto neighbors = process(true, 0, 0, 10, 198, false);
    CHECK(std::ranges::count(neighbors.decisions->candidates, true, &LiveDecision::display) == 2);
    second_y = 0;
  }
}

TEST_CASE("Live final merging absorbs nested boxes and retains every mask member",
          "[live][cuda][tracking][multicrop]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto layout = GENERATE(std::string_view{"nested"}, std::string_view{"other class"},
                               std::string_view{"neighbor"}, std::string_view{"overlap"});
  const bool combine = layout == "nested" || layout == "overlap";
  WhitePixelSourceFixture pixels;
  std::array<Fixture, runtime::kMaximumAnalysisRegions> values;
  std::array<Fixture::RuntimeAnnotation, runtime::kMaximumAnalysisRegions> annotations;
  for (std::size_t r = 0; r < values.size(); ++r) {
    auto& value = values[r];
    value.boxes = {{{10, 10, 90, 90}, {30, 30, 40, 40}}};
    if (layout == "neighbor")
      value.boxes[1] = {92, 30, 99, 40};
    if (layout == "overlap")
      value.boxes[1] = {30, 10, 99, 90};
    value.classes = {0, layout == "other class" ? 1 : 0};
    value.scores = {.8F, .9F};  // The smaller duplicate may have higher confidence.
    annotations[r] = value.Boxes({0, 0, 100, 100});
  }
  const runtime::AnalysisCatalog catalog{values[0].catalog,
                                         data::catalog::ClassReferenceDomain::Foreground, 2};
  const auto completion =
      Fixture::WhitePixelCompletion({1, 1}, {100, 100}, pixels.stream.get(), pixels.execution,
                                    pixels.compiler, pixels.policy, 1, catalog, annotations);
  const auto& decisions = *completion->initial();
  REQUIRE(std::ranges::count(decisions.candidates, true, &LiveDecision::display) ==
          (combine ? 1 : 2));
  REQUIRE(decisions.groups.size() == (combine ? 1 : 2));
  CHECK(decisions.Members(decisions.groups.front()).size() == values.size() * (combine ? 2 : 1));
  // Membership remains owned after held-frame decisions are copied.
  const auto copied = decisions;
  CHECK(std::ranges::equal(copied.Members(copied.groups.front()),
                           decisions.Members(decisions.groups.front())));
  if (combine) {
    const auto shown = std::ranges::find(decisions.candidates, true, &LiveDecision::display);
    CHECK(shown->raw == .9F);
    REQUIRE(shown->display_box);
    CHECK(*shown->display_box ==
          std::array<float, 4>{10, 10, layout == "overlap" ? 99.F : 90.F, 90});
  }
  LiveDecisionWorker capped_worker(
      0, pixels.execution, std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0}));
  for (const std::uint32_t maximum : {1U, 0U}) {
    auto capped_policy = std::make_shared<LivePolicyRead>(*pixels.policy);
    capped_policy->policy.classes.push_back(
        {LiveCompiledPolicy::Key(*catalog.catalog, 0), .25F, maximum});
    LiveAnalyzedInput capped{.completion = completion};
    capped_worker.Evaluate(capped, capped_policy, {});
    const auto& selected = *capped.decisions;
    const auto expected = !maximum ? (combine ? 1 : 2) : (layout == "other class" ? 2 : 1);
    CHECK(std::ranges::count(selected.candidates, true, &LiveDecision::display) == expected);
    CHECK(selected.groups.size() == decisions.groups.size());
    CHECK(selected.group_members == decisions.group_members);
    for (std::size_t i = 0; i < selected.candidates.size(); ++i) {
      CHECK(selected.candidates[i].training == decisions.candidates[i].training);
      CHECK(selected.candidates[i].raw == decisions.candidates[i].raw);
      if (maximum && selected.candidates[i].display && selected.candidates[i].class_reference == 0)
        CHECK(selected.candidates[i].adjusted == (layout == "other class" ? .8F : .9F));
    }
  }
}

TEST_CASE("Live class limits rank allowed objects after region filtering and stitching",
          "[live][cuda][policy][limits]") {
  MMLTK_SKIP_IF_NO_CUDA();
  WhitePixelSourceFixture pixels;
  Fixture values;
  values.boxes = {{{9, 10, 31, 30}, {10, 10, 30, 30}}};
  values.classes = {0, 0};
  values.scores = {.99F, .7F};
  auto annotation = values.Boxes({0, 0, 64, 64});
  const runtime::AnalysisCatalog catalog{values.catalog,
                                         data::catalog::ClassReferenceDomain::Foreground, 2};
  const auto completion = Fixture::WhitePixelCompletion(
      {1, 1}, {64, 64}, pixels.stream.get(), pixels.execution, pixels.compiler, pixels.policy, 1,
      catalog, std::span{&annotation, 1});
  const auto key = LiveCompiledPolicy::Key(*values.catalog, 0);
  auto policy = std::make_shared<LivePolicyRead>();
  policy->policy.classes = {{key, .25F, 1}};
  policy->policy.regions = {{{1},
                             LiveRuleKind::Allowed,
                             true,
                             key,
                             spatial_binding(completion->capture()),
                             {10, 10, 20, 20}}};
  LiveDecisionWorker worker(0, pixels.execution,
                            std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0}));
  LiveAnalyzedInput input{.completion = completion};
  worker.Evaluate(input, policy, {});
  REQUIRE(input.decisions->candidates.size() == 2);
  CHECK_FALSE(input.decisions->candidates[0].display);
  CHECK(input.decisions->candidates[1].display);
  CHECK_FALSE(input.decisions->candidates[1].duplicate);
  CHECK(input.decisions->candidates[1].raw == .7F);
  LiveAnalysisProduct final;
  Fixture::Display(final, input);
  const auto admitted = final.decisions();
  for (const auto mismatch : {0, 1, 2, 3, 4}) {
    CAPTURE(mismatch);
    auto unfinished = input;
    auto decisions = std::make_shared<LiveFrameDecisions>(*input.decisions);
    if (mismatch == 0)
      unfinished.decisions.reset();
    else {
      if (mismatch == 1)
        ++decisions->frame.sequence;
      if (mismatch == 2)
        ++decisions->model;
      if (mismatch == 3)
        decisions->source.reset();
      if (mismatch == 4)
        decisions->refinement_complete = false;
      unfinished.decisions = std::move(decisions);
    }
    CHECK_THROWS_AS(Fixture::Display(final, unfinished), std::invalid_argument);
    CHECK(final.decisions() == admitted);
    LiveInstanceDrawing drawing;
    CHECK_THROWS_AS(drawing.Prepare(unfinished), std::invalid_argument);
    CHECK(drawing.Enqueue(unfinished, 0, 0, 0, 0, nullptr) == cudaErrorInvalidValue);
  }
  policy = std::make_shared<LivePolicyRead>(*policy);
  policy->policy.regions[0].allow_cutoff = true;
  worker.Evaluate(input, policy, {});
  CHECK(input.decisions->candidates[0].display);
  CHECK_FALSE(input.decisions->candidates[1].display);
  CHECK(input.decisions->candidates[1].duplicate);
  const std::array<float, 4> clipped_box{10, 10, 30, 30};
  REQUIRE(input.decisions->candidates[0].display_box);
  CHECK(*input.decisions->candidates[0].display_box == clipped_box);
  REQUIRE(input.decisions->Refinement(0));
  CHECK(input.decisions->Refinement(0)->bounds == imaging::VisualRegion{10, 10, 20, 20});
  LiveTrainingSample(completion, input.decisions).VisitCandidates([&](const auto& candidate) {
    CHECK(candidate.Instance().box == clipped_box);
  });
}

static std::filesystem::path saved_sample_path(
    const LiveSampleCollector& writer,
    const std::shared_ptr<const LiveDetectionCompletion>& frame) {
  const auto receipt = writer.Find(frame);
  REQUIRE(receipt);
  return receipt->path;
}

TEST_CASE(
    "Native learning crops retain independent labels and negatives across nested observations",
    "[live][cuda][collection][multicrop]") {
  MMLTK_SKIP_IF_NO_CUDA();
  WhitePixelSourceFixture pixels;
  std::array<Fixture, 2> values;
  std::array<Fixture::RuntimeAnnotation, 2> annotations;
  for (std::size_t i = 0; i < values.size(); ++i) {
    auto& input = values[i];
    *input.count = 1;
    input.boxes[0] = i ? std::array{0.F, 0.F, 4.F, 4.F} : std::array{1.F, 1.F, 5.F, 5.F};
    if (i) {
      input.scores[0] = .7F;
      // RF-DETR delivers source-space keypoints even when boxes are crop-local.
      input.joints[0].x = 2.25F;
      input.joints[0].y = 2.5F;
      input.joints[1].x = 3.F;
      input.joints[1].y = 3.5F;
    }
    auto& region = annotations[i];
    region = input.Annotation(false);
    region.source_region =
        i ? runtime::AnalysisRegion{1, 1, 4, 4} : runtime::AnalysisRegion{0, 0, 6, 6};
    region.masks = {};
    region.masks_available = false;
  }
  auto proposals = values[1].boxes;
  proposals[0] = {-.5F, 0.F, 4.5F, 4.F};
  annotations[1].proposals_xyxy = Fixture::Buffer(proposals, {2, 4}, Fixture::Element::Float32);
  annotations[1].proposals_available = true;
  const runtime::AnalysisCatalog catalog{values[0].catalog,
                                         data::catalog::ClassReferenceDomain::Foreground, 2};
  const LiveSpatialBinding binding{LiveSource::VideoDevice, {1, 1}, {6, 6}, {0, 0, 6, 6}};
  auto create = additive_color_layer({.id = {2},
                                      .target = LiveCompiledPolicy::Key(*catalog.catalog, 1),
                                      .binding = binding,
                                      .domain = imaging::VisualRegion{0, 0, 3, 3}});
  create.create_mask = true;
  auto policy = std::make_shared<LivePolicyRead>();
  policy->policy.layers = {
    additive_color_layer({.id = {1}, .target = LiveCompiledPolicy::Key(*catalog.catalog, 0)}),
    create};
  const auto frame = [&](std::uint64_t seq) {
    return Fixture::WhitePixelCompletion({1, seq}, {6, 6}, pixels.stream.get(), pixels.execution,
                                         pixels.compiler, policy, 1, catalog, annotations);
  };
  const auto source = frame(1);
  const auto selected = source->initial();
  REQUIRE(selected->refinement_complete);
  REQUIRE(selected->candidates[1].duplicate);
  REQUIRE_FALSE(selected->candidates[1].training);
  const LiveCropProfileLookup lookup = [](imaging::VisualExtent size) -> LiveCropProfile {
    static const std::string names[]{"manual", "person", "box"};
    if (size == imaging::VisualExtent{6, 6})
      return {"outer", std::span{names}.subspan(1, 1)};
    if (size == imaging::VisualExtent{4, 4})
      return {"inner", names};
    return {};
  };
  {
    const LiveTrainingSample sample(source, selected, 1, lookup);
    std::size_t evidence{};
    const LiveTrainingSample::Projection projection(
        sample, [&](const LiveTrainingSample::Candidate& candidate) {
          CHECK(candidate.decision == selected->CropDecision(1));
          const auto facts = candidate.facts();
          CHECK(facts.region_xywh == std::array{0U, 0U, 4U, 4U});
          CHECK(facts.proposal_xyxy == std::array<std::optional<float>, 4>{-.5F, 0.F, 4.5F, 4.F});
          CHECK(facts.visible_xyxy == std::array<std::optional<float>, 4>{0.F, 0.F, 4.F, 4.F});
          ++evidence;
        });
    CHECK(evidence == 1);
    REQUIRE(projection.instances().size() == 2);
    CHECK(projection.mask_count() == 2);
    CHECK(projection.authored_count() == 1);
    CHECK(projection.joint_slots() == 2);
    const data::SampleGeometry native({4, 4}, {4, 4}, imaging::resample::ImageResizeMode::Stretch);
    imaging::raster::TrainingSampleImage workspace(
        gpu::DeviceContext(0, gpu::cuda_image_copy_backend(),
                           gpu::DeviceContextMode::PrimaryInterop, -1, pixels.execution));
    auto support =
        workspace.PrepareMasks(sample.image(), native, projection.instances(), sample.custody(), 3);
    REQUIRE(support.size() == 2);
    std::size_t visited{};
    projection.VisitObjects(native, support, [&](const LiveTrainingSample::Object& object) {
      REQUIRE(object.runs);
      REQUIRE(support.at(visited));
      const auto runs = *object.runs;
      CHECK(runs.data() == support[visited]->data());
      if (visited == 0) {
        CHECK(object.category == 1);
        CHECK(object.origin == LiveCandidateOrigin{source->frame(), source->generation(), {1, 0}});
        CHECK(object.shape.box == std::array<double, 4>{0, 0, 4, 4});
        using data::catalog::KeypointVisibility;
        CHECK(object.shape.joints == std::vector<data::catalog::KeypointAnnotation>{
                                       {1.25F, 1.5F, KeypointVisibility::Visible},
                                       {2.F, 2.5F, KeypointVisibility::Visible}});
        REQUIRE(runs.size() == 1);
        CHECK(runs[0].start == 0);
        CHECK(runs[0].length == 16);
      } else {
        CHECK(object.category == 2);
        CHECK(object.origin ==
              LiveCandidateOrigin{source->frame(), source->generation(), {}, create.id.value});
        CHECK(object.shape.box == std::array<double, 4>{0, 0, 2, 2});
        CHECK(object.shape.joints.empty());
        REQUIRE(runs.size() == 2);
        CHECK(runs[0].start == 0);
        CHECK(runs[1].start == 4);
        for (const auto run : runs)
          CHECK(run.length == 2);
      }
      ++visited;
    });
    REQUIRE(visited == 2);
    support[1]->clear();
    visited = 0;
    projection.VisitObjects(native, support, [&](const LiveTrainingSample::Object& object) {
      CHECK_FALSE(object.origin.authored_layer);
      ++visited;
    });
    CHECK(visited == 1);
  }
  test::ScopedTempDir root("native-crop-segments");
  test::TestNotification changed;
  LiveSampleCollector writer(changed.sink());
  LiveSampleDestination destination{.directory = root.path().string(),
                                    .size = LiveSaveSize::Custom,
                                    .extent = {2, 2},
                                    .learning_crop = 1,
                                    .profile_for_crop = lookup};
  const auto wait_for = [&](std::uint64_t total) {
    REQUIRE(changed.Wait(
        [&] {
          const auto state = writer.state();
          return (state.saved == total && !state.pending) || state.failed;
        },
        10s));
    INFO(writer.state().detail);
    REQUIRE_FALSE(writer.state().failed);
  };
  writer.Configure(destination);
  auto incomplete = std::make_shared<LiveFrameDecisions>(*selected);
  incomplete->refinement_complete = false;
  CHECK_THROWS_AS(writer.Keep(source, incomplete), std::invalid_argument);
  CHECK_THROWS_AS(LiveTrainingSample(source, selected, 2, lookup), std::invalid_argument);
  const auto inner = writer.Keep(source, selected);
  CHECK(inner.crop == 1);
  wait_for(1);
  const auto path = saved_sample_path(writer, source);
  CHECK(path.parent_path() == root / "inner");
  const auto classes = nlohmann::json::parse(std::ifstream(path / "categories.json")).at("classes");
  REQUIRE(classes.size() == 3);
  CHECK(classes[0].at("name") == "manual");
  CHECK(classes[1].at("keypoints") == nlohmann::json::array({"left", "right"}));
  std::ifstream labels(path / "train/000001.jsonl");
  const auto person = test::read_json_line(labels);
  CHECK(person.at("class") == "person");
  CHECK(person.at("keypoints") == nlohmann::json::array({1.25, 1.5, 2, 2, 2.5, 2}));
  CHECK(person.at("bbox_xyxy") == nlohmann::json::array({0, 0, 4, 4}));
  CHECK(person.at("mask_rle") == "0:16");
  const auto authored = test::read_json_line(labels);
  CHECK(authored.at("class") == "box");
  CHECK(authored.at("bbox_xyxy") == nlohmann::json::array({0, 0, 2, 2}));
  CHECK(authored.at("mask_rle") == "0:2 4:2");
  const auto provenance =
      nlohmann::json::parse(std::ifstream(path / "train/000001.provenance.json"));
  REQUIRE(provenance.at("candidates").size() == 1);
  const auto& inner_facts = provenance.at("candidates").front();
  CHECK(inner_facts.at("region_xywh") == nlohmann::json::array({0, 0, 4, 4}));
  CHECK(inner_facts.at("proposal_xyxy") == nlohmann::json::array({-.5, 0, 4.5, 4}));
  CHECK(inner_facts.at("visible_xyxy") == nlohmann::json::array({0, 0, 4, 4}));
  CHECK(provenance.at("objects") ==
        nlohmann::json::array({{{"line", 1}, {"region", 1}, {"candidate", 0}},
                               {{"line", 2}, {"authored_layer", create.id.value}}}));
  const auto image = test::read_rgba_image(path / "train/000001.png");
  CHECK(image.width == 4);
  CHECK(image.height == 4);
  CHECK(image.pixels.get()[0] == 0);
  destination.learning_crop = 0;
  writer.Configure(destination);
  CHECK_FALSE(writer.Find(source));
  const auto outer = writer.Keep(source, selected);
  CHECK(outer.crop == 0);
  CHECK(outer.segment != inner.segment);
  wait_for(2);
  const auto other = saved_sample_path(writer, source);
  CHECK(other.parent_path() == root / "outer");
  CHECK(test::read_rgba_image(other / "train/000001.png").pixels.get()[0] == 255);
  CHECK(nlohmann::json::parse(std::ifstream(other / "train/000001.jsonl")).at("class") == "person");
  policy = std::make_shared<LivePolicyRead>(*policy);
  policy->policy.crops = {{true, true}, {true, true}};
  writer.Start(catalog);
  const auto negatives = frame(2);
  writer.Reserve({}).Complete(negatives);
  wait_for(2);
  writer.Stop();
  for (const auto crop : {0U, 1U}) {
    destination.learning_crop = crop;
    writer.Configure(destination);
    const auto negative = saved_sample_path(writer, negatives);
    CHECK(negative.parent_path() == root / (crop ? "inner" : "outer"));
    CHECK(std::filesystem::file_size(negative / "train/000001.jsonl") == 0);
    const auto evidence =
        nlohmann::json::parse(std::ifstream(negative / "train/000001.provenance.json"));
    CHECK(evidence.at("objects").empty());
    REQUIRE(evidence.at("candidates").size() == 1);
    CHECK(evidence.at("candidates")[0].at("decision").at("region") == crop);
    CHECK(test::read_rgba_image(negative / "train/000001.png").width == (crop ? 4 : 6));
  }
}

TEST_CASE("A detection outside the HUD catalog can qualify its negative sample",
          "[live][cuda][collection][multicrop]") {
  MMLTK_SKIP_IF_NO_CUDA();
  WhitePixelSourceFixture pixels;
  Fixture input;
  *input.count = 1;
  input.classes[0] = 1;  // box
  input.boxes[0] = {10, 10, 20, 20};
  auto annotation = input.Boxes({0, 0, 100, 100});
  const runtime::AnalysisCatalog catalog{input.catalog,
                                         data::catalog::ClassReferenceDomain::Foreground, 2};
  const LiveSpatialBinding binding{LiveSource::VideoDevice, {1, 1}, {100, 100}, {0, 0, 100, 100}};
  auto policy = std::make_shared<LivePolicyRead>();
  const bool whole_crop = GENERATE(false, true);
  if (whole_crop)
    policy->policy.crops = {{true, true}};
  else
    policy->policy.regions = {{{1}, LiveRuleKind::Background, true, {}, binding, {5, 5, 20, 20}}};
  const auto frame = Fixture::WhitePixelCompletion(
      {1, 1}, binding.source_extent, pixels.stream.get(), pixels.execution, pixels.compiler, policy,
      1, catalog, std::span{&annotation, 1});
  REQUIRE(frame->initial()->CropDecision(0).collect);
  REQUIRE(frame->initial()->negative_crops.size() == (whole_crop ? 1U : 0U));
  test::ScopedTempDir root("hud-negative");
  test::TestNotification changed;
  LiveSampleCollector writer(changed.sink());
  const LiveCropProfileLookup lookup = [](imaging::VisualExtent size) -> LiveCropProfile {
    const auto* profile = models::rfdetr::find_learning_profile(size.width, size.height);
    return profile ? LiveCropProfile{profile->key, profile->classes} : LiveCropProfile{};
  };
  writer.Configure(LiveSampleDestination{
    .directory = root.path().string(), .learning_crop = 0, .profile_for_crop = lookup});
  writer.Start(catalog);
  writer.Reserve({}).Complete(frame);
  REQUIRE(changed.Wait(
      [&] {
        const auto state = writer.state();
        return !state.pending && (state.saved || state.failed);
      },
      10s));
  REQUIRE(writer.state().saved == 1);
  const auto path = saved_sample_path(writer, frame);
  CHECK(path.parent_path() == root / "hud");
  CHECK(std::filesystem::file_size(path / "train/000001.jsonl") == 0);
  CHECK(test::read_rgba_image(path / "train/000001.png").width == 100);
}

TEST_CASE("Live collects only selected background crops as resized unlabeled Directory images",
          "[live][cuda][collection][multicrop]") {
  MMLTK_SKIP_IF_NO_CUDA();
  test::ScopedTempDir root("live-negative-crops");
  WhitePixelSourceFixture pixels;
  std::array<Fixture, 3> values;
  std::array<Fixture::RuntimeAnnotation, 3> annotations;
  for (std::size_t i = 0; i < values.size(); ++i) {
    auto& value = values[i];
    *value.count = 1;
    value.boxes[0] = {0, 0, 4, 4};
    value.classes[0] = 0;
    value.scores[0] = .9F;
    annotations[i] = value.Boxes({i == 0 ? 4U : i == 1 ? 0U : 8U, 0, 4, 4});
  }
  auto policy = std::make_shared<LivePolicyRead>();
  policy->policy.crops = {{false, false}, {true, true}, {true, true}};
  const runtime::AnalysisCatalog catalog{values[0].catalog,
                                         data::catalog::ClassReferenceDomain::Foreground, 2};
  const bool routed = GENERATE(false, true);
  const std::array models{LiveModelSlotState{.phase = LiveModelPhase::Ready, .catalog = catalog}};
  std::array routes{LiveCropRoute{0}, LiveCropRoute{0}, LiveCropRoute{0, {"person"}}};
  auto routing = routed ? std::make_shared<const LiveClassRouting>(models, routes) : nullptr;
  const auto frame = [&](std::uint64_t sequence) {
    return Fixture::WhitePixelCompletion({1, sequence}, {12, 4}, pixels.stream.get(),
                                         pixels.execution, pixels.compiler, policy, 1, catalog,
                                         annotations, 0, {}, true, {}, routing);
  };
  test::TestNotification changed;
  LiveSampleCollector samples(changed.sink());
  samples.Configure(LiveSampleDestination{.directory = root.path().string(),
                                          .size = LiveSaveSize::Custom,
                                          .extent = {2, 2},
                                          .resize = imaging::resample::ImageResizeMode::Letterbox});
  samples.Start(catalog);
  const auto first = frame(1);
  REQUIRE(first->initial()->negative_crops.size() == 2);
  CHECK(first->initial()->negative_crops[0] == 1);
  CHECK(first->initial()->negative_crops[1] == 2);
  CHECK(first->initial()->candidates[0].display);
  CHECK_FALSE(first->initial()->candidates[1].display);
  CHECK(first->initial()->Clip().size() == 2);
  samples.Reserve({}).Complete(first);
  const auto await_saved = [&](std::uint64_t count) {
    REQUIRE(changed.Wait(
        [&] {
          const auto s = samples.state();
          return (s.saved == count && !s.pending) || s.failed;
        },
        10s));
    CHECK(samples.state().failed == 0);
    CHECK(samples.state().saved == count);
  };
  await_saved(2);
  // Changing a crop's eligibility uses the next decision without restarting.
  policy = std::make_shared<LivePolicyRead>(*policy);
  policy->policy.crops[1].save_false_positives = false;
  const auto second = frame(2);
  CHECK(second->provenance() == first->provenance());
  REQUIRE(second->initial()->negative_crops.size() == 1);
  CHECK(second->initial()->negative_crops[0] == 2);
  samples.Reserve({}).Complete(second);
  await_saved(3);
  if (routed) {
    routes[2].classes.push_back("box");
    routing = std::make_shared<const LiveClassRouting>(models, routes);
    const auto next = frame(3);
    REQUIRE(next->catalog() == first->catalog());
    REQUIRE(next->provenance() != first->provenance());
    samples.Reserve({}).Complete(next);
    await_saved(4);
  }
  policy = std::make_shared<LivePolicyRead>(*policy);
  policy->policy.crops[2].background = false;
  const auto third = frame(routed ? 4 : 3);
  CHECK(third->initial()->negative_crops.empty());
  CHECK(third->initial()->candidates[2].display);
  samples.Reserve({}).Complete(third);
  samples.Stop();
  CHECK(samples.state().saved == (routed ? 4 : 3));
  CHECK(samples.state().pending == 0);
  CHECK_FALSE(samples.Find(first));  // A cropped negative is not a kept whole frame.
  std::size_t segments{};
  for (const auto& entry : std::filesystem::directory_iterator(root.path())) {
    // Writers retain hidden staging directories until their segment is released.
    if (entry.path().filename().string().starts_with('.'))
      continue;
    ++segments;
    const auto segment = entry.path();
    const auto provenance =
        nlohmann::json::parse(std::ifstream(segment / "train/000001.provenance.json"));
    const auto manifest = nlohmann::json::parse(std::ifstream(segment / "segment.json"));
    CHECK(manifest.at("save_size") == nlohmann::json{{"width", 2}, {"height", 2}});
    CHECK(manifest.at("content_xywh") == nlohmann::json::array({0, 0, 2, 2}));
    CHECK(provenance.at("sample_region").at("width") == 4);
    CHECK(provenance.at("sample_region").at("height") == 4);
    const auto crop = provenance.at("crop").get<unsigned>();
    REQUIRE((crop == 1 || crop == 2));
    CHECK(provenance.at("sample_region").at("x") == (crop == 1 ? 0 : 8));
    const auto count = crop == 1 || provenance.at("frame") == 3 ? 1 : 2;
    CHECK(nlohmann::json::parse(std::ifstream(segment / "categories.json"))
              .at("splits")
              .at("train")
              .at("total") == count);
    for (int n = 1; n <= count; ++n) {
      const auto base = segment / "train" / std::format("{:06}", n);
      CHECK(std::filesystem::file_size(base.string() + ".jsonl") == 0);
      const auto image = test::read_rgba_image(base.string() + ".png");
      CHECK(image.width == 2);
      CHECK(image.height == 2);
      CHECK((image.pixels.get()[0] > 0) == (crop == 1));
    }
  }
  CHECK(segments == (routed ? 3 : 2));
}

static void check_independent_streams(std::span<const std::uintptr_t> streams) {
  REQUIRE(streams.size() == 3);
  CHECK(streams[0] != streams[1]);
  CHECK(streams[0] != streams[2]);
  CHECK(streams[1] != streams[2]);
}

TEST_CASE(
    "Live isolates a failed model and keeps healthy crop contexts through replacement and "
    "reassignment",
    "[live][cuda][multicrop][models]") {
  MMLTK_SKIP_IF_NO_CUDA();
  enum class Failure {
    Install,
    Submit,
    Count,
    Class,
    EmptyCatalog
  };
  const auto failure = GENERATE(Failure::Install, Failure::Submit, Failure::Count, Failure::Class,
                                Failure::EmptyCatalog);
  const bool fail_install = failure == Failure::Install;
  StartupOwner owner;
  auto config = owner.AnalyzerConfiguration();
  auto release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  auto producer = std::make_shared<test::ScopedTestStream>(0);
  const auto source = single_pixel_input(producer, 1);
  const VisualRegion full{0, 0, 1, 1};
  const std::array crops{full, full, full};
  std::array routes{LiveCropRoute{0}, LiveCropRoute{1}, LiveCropRoute{2}};
  auto pixel = std::make_shared<DeviceFrameView>(*source);
  pixel->capture.crop_regions.assign_range(crops);
  std::array<std::atomic_uint, 3> installed{}, submitted{};
  std::array<std::uintptr_t, 3> streams{};
  LiveAnalysisProviders models{};
  const auto select = [&](std::size_t slot, bool fail) {
    models[slot].identity = std::make_shared<const std::size_t>(slot);
    models[slot].create = [&, slot, fail](auto stream, std::stop_token) {
      ++installed[slot];
      if (fail && fail_install)
        throw std::runtime_error("missing Live model");
      streams[slot] = stream.native_handle;
      auto provider = std::make_shared<PlaneTestProvider>(
          stream.native_handle,
          PlaneInputs{.empty = fail && failure == Failure::EmptyCatalog,
                      .calls = &submitted[slot],
                      .allocation =
                          [fail, failure](auto& output) {
                            if (fail && failure == Failure::EmptyCatalog)
                              output.class_catalog.reset();
                            if (!fail || failure != Failure::Count)
                              return;
                            auto count = std::make_shared<std::int64_t>(2);
                            output.count.PublishPending(count.get(), count.get(), count,
                                                        output.value_capacity);
                          },
                      .names = {"class-" + std::to_string(slot)},
                      .categories = {fail && failure == Failure::Class ? 1 : 0},
                      .boxes = {{0, 0, 1, 1}}});
      provider->startup_primed = true;
      provider->fail_submission = fail && failure == Failure::Submit;
      return provider;
    };
  };
  for (std::size_t slot = 0; slot < routes.size(); ++slot)
    select(slot, slot == 1);
  test::TestNotification changed;
  LiveAnalyzerWorker analyzer(config, changed.sink(), {0});
  const auto result = [&] {
    REQUIRE(changed.Wait([&] { return analyzer.latest_completed().HasFinalDecisions(); }, 10s));
    auto latest = analyzer.latest_completed();
    REQUIRE(latest.completion->frame() == pixel->frame);
    REQUIRE(latest.completion->candidates()->regions().size() == crops.size());
    return latest.completion;
  };
  auto policy = std::make_shared<LivePolicyRead>();
  policy->policy.crops.push_back({.background = true, .save_false_positives = true});
  analyzer.configure_policy(policy);
  analyzer.configure_regions(crops, full, routes);
  analyzer.replace(models, release);
  analyzer.offer(pixel);
  const auto partial = result();
  CHECK_FALSE(partial->complete());
  const auto state = analyzer.state();
  CHECK(state.phase == LiveModelPhase::Ready);
  CHECK(state.slots[1].phase == LiveModelPhase::Failed);
  CHECK_FALSE(state.slots[1].error.empty());
  CHECK(partial->candidates()->regions()[1].count == 0);
  CHECK_FALSE(partial->candidates()->regions()[1].executed);
  const auto& rejected = analyzer.latest_completed().annotations()->at(1);
  CHECK_FALSE(rejected.masks_available);
  CHECK_FALSE(rejected.masks.address);
  REQUIRE_FALSE(partial->initial()->negative_crops.empty());
  test::ScopedTempDir directory("live-incomplete-crop");
  LiveSampleCollector samples;
  samples.Configure(LiveSampleDestination{
    .directory = directory.path().string(), .size = LiveSaveSize::Capture, .extent = {1, 1}});
  samples.Start(partial->catalog());
  samples.Reserve({}).Complete(partial);
  CHECK_THROWS_AS(samples.Keep(partial, partial->initial()), std::invalid_argument);
  samples.Stop();
  CHECK(samples.state().pending == 0);
  CHECK(samples.state().saved == 0);
  CHECK(samples.state().failed == 0);
  CHECK(std::filesystem::is_empty(directory.path()));
  for (const auto slot : {0U, 2U}) {
    CHECK(state.slots[slot].phase == LiveModelPhase::Ready);
    const auto& region = partial->candidates()->regions()[slot];
    CHECK(region.model_slot == slot);
    CHECK(region.count == 1);
    CHECK(region.masks_available);
  }
  select(1, false);
  analyzer.replace(models, release);
  const auto complete = result();
  CHECK(complete->complete());
  CHECK(complete->generation() > partial->generation());
  check_independent_streams(streams);
  REQUIRE(complete->catalog().catalog->size() == crops.size());
  analyzer.reset_input();
  std::swap(routes.front(), routes.back());
  analyzer.configure_regions(crops, full, routes);
  analyzer.offer(pixel);
  const auto reordered = result();
  REQUIRE(reordered->complete());
  REQUIRE(complete->provenance());
  CHECK(reordered->provenance() != complete->provenance());
  CHECK(std::ranges::equal(reordered->provenance()->routes, routes));
  CHECK(complete->provenance()->routes.front().slot == 0);
  for (std::size_t i = 0; i < crops.size(); ++i) {
    const auto& region = reordered->candidates()->regions()[i];
    REQUIRE(region.count == 1);
    CHECK(region.model_slot == routes[i].slot);
    CHECK(region.class_references.front() == static_cast<std::int32_t>(routes[i].slot));
    CHECK(installed[i] == (i == 1 ? 2U : 1U));
    CHECK(submitted[i] == (i == 1 && fail_install ? 2U : 3U));
  }
  CHECK_FALSE(partial->complete());
  CHECK(complete->candidates()->regions().front().model_slot == 0);
  analyzer.stop();
  CHECK(release->status() == cudaSuccess);
}

TEST_CASE("Live crop engines submit together and stitch one retained frame",
          "[live][cuda][multicrop]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool spanning = GENERATE(false, true);
  bool moving{}, region_built{}, paced{};
  SECTION("Stitched crop boundaries") {
  }
  SECTION("Moving masks stay paired while output buffers are reused") {
    moving = true;
  }
  SECTION("Paced moving masks follow their own retained source across skipped draws") {
    moving = paced = true;
  }
  SECTION("Scoped masks keep their position across model and authored frames") {
    moving = region_built = true;
  }
  test::ScopedTempDir directory("live-multicrop");
  // Advance only after checking the previous result and its retained pixels.
  test_support::LiveCaptureFixture camera(directory / "capture.fifo", 1);
  StartupOwner owner;
  auto config = owner.Configuration(&camera);
  config.capture.width = 96;
  config.capture.height = 64;
  config.crop_placements = {{-32, -16, {32, 32}}, {0, -16, {32, 32}}, {32, 0, {32, 32}}};
  std::atomic_uint installed{}, submitted{};
  std::atomic_uint64_t analyzed{};
  std::atomic_bool concurrent{true}, verify_submission_order{true};
  std::vector<std::uintptr_t> streams;
  test::TestNotification changed;
  std::atomic_uint64_t completed{};
  if (paced)
    config.detection_completed = [&](const auto&) {
      ++completed;
      changed.notify();
    };
  LiveMediaDataPlane plane(config);
  plane.configure_model(
      true, {.labels = false,
             .boxes = !moving,
             .tracking = {.enabled = true, .smooth_boxes = true, .pace_to_annotations = paced}});
  if (moving && spanning && !region_built) {
    auto policy = std::make_shared<LivePolicyRead>();
    LiveAssistLayer layer;
    layer.mask_operation = imaging::AssistMaskOperation::Replace;
    layer.recipe.morphology = imaging::AssistMorphology::Shrink;
    layer.recipe.radius = 1;
    policy->policy.layers.push_back(layer);
    plane.configure_policy(policy, {});
  }
  const auto stop = start_scoped_plane(plane, &changed, [&](auto stream, std::stop_token) {
    const auto index = installed++;
    streams.push_back(stream.native_handle);
    const std::array<float, 4> box = spanning ? (index == 0   ? std::array<float, 4>{8, 20, 32, 30}
                                                 : index == 1 ? std::array<float, 4>{0, 20, 32, 30}
                                                              : std::array<float, 4>{0, 4, 24, 14})
                                              : (index == 0   ? std::array<float, 4>{20, 10, 28, 25}
                                                 : index == 1 ? std::array<float, 4>{4, 10, 12, 25}
                                                              : std::array<float, 4>{4, 4, 20, 20});
    std::vector boxes{box};
    std::vector<std::int32_t> classes{0};
    std::function<void(runtime::AnalysisAnnotationStorage&)> masks;
    if (!moving && spanning && index == 0) {
      boxes.push_back({10, 22, 15, 28});
      classes.push_back(0);
      masks = [stream](auto& output) {
        auto* main = reinterpret_cast<std::uint8_t*>(output.masks.address);
        const auto pitch = output.source_region.width;
        auto* small = main + pitch * output.source_region.height;
        const auto work = reinterpret_cast<cudaStream_t>(stream.native_handle);
        gpu::ensure_cuda_ok(cudaMemset2DAsync(main + 22 * pitch + 10, pitch, 0, 6, 7, work),
                            "clear main mask patch");
        gpu::ensure_cuda_ok(cudaMemsetAsync(small, 0, pitch * output.source_region.height, work),
                            "clear nested mask");
        gpu::ensure_cuda_ok(cudaMemset2DAsync(small + 22 * pitch + 10, pitch, 1, 6, 7, work),
                            "fill nested mask patch");
      };
    }
    auto position = std::make_shared<std::array<float, 4>>();
    std::function<void(LiveFrameId)> advance = [&](LiveFrameId frame) {
      analyzed = frame.sequence;
    };
    if (moving) {
      advance = [position, region_built, &analyzed](LiveFrameId frame) {
        analyzed = frame.sequence;
        const auto x = 4.F + (region_built ? 4.F : 2.F) * static_cast<float>(frame.sequence % 3);
        *position = {x, 8, x + 8, 16};
      };
      masks = [position, stream, region_built](auto& output) {
        const auto work = reinterpret_cast<cudaStream_t>(stream.native_handle);
        auto* mask = reinterpret_cast<std::uint8_t*>(output.masks.address);
        const auto pitch = output.source_region.width;
        gpu::ensure_cuda_ok(
            cudaMemcpyAsync(reinterpret_cast<void*>(output.boxes_xyxy.address), position->data(),
                            sizeof(*position), cudaMemcpyHostToDevice, work),
            "move crop fixture box");
        if (region_built) {
          gpu::ensure_cuda_ok(
              cudaMemcpyAsync(reinterpret_cast<void*>(output.proposals_xyxy.address),
                              position->data(), sizeof(*position), cudaMemcpyHostToDevice, work),
              "move crop fixture proposal");
          output.count.SetKnown((*position)[0] == 12 ? 0 : 1, output.value_capacity);
        }
        gpu::ensure_cuda_ok(cudaMemsetAsync(mask, 0, pitch * output.source_region.height, work),
                            "clear moving crop mask");
        gpu::ensure_cuda_ok(
            cudaMemset2DAsync(mask + 8 * pitch + static_cast<unsigned>((*position)[0]), pitch, 1, 8,
                              8, work),
            "fill moving crop mask");
      };
    }
    auto provider = std::make_shared<PlaneTestProvider>(
        stream.native_handle, PlaneInputs{.calls = &submitted,
                                          .submitted = std::move(advance),
                                          .allocation = std::move(masks),
                                          .categories = std::move(classes),
                                          .boxes = std::move(boxes)});
    provider->startup_primed = true;
    provider->physical_completion = [&] {
      if (verify_submission_order && submitted.load() % 3 != 0)
        concurrent = false;
    };
    return provider;
  });
  REQUIRE(changed.Wait(
      [&] {
        return plane.capture_facts().mode == LiveCaptureMode::Editing &&
               plane.model_state().phase == LiveModelPhase::Ready;
      },
      10s));
  REQUIRE(plane.edit(CancelLiveCrop{}));
  LiveCompositeOutputLease frame;
  const bool first_ready = wait_for_output(plane, changed, &frame, analyzed_output);
  const auto state = plane.model_state();
  CAPTURE(spanning, moving, region_built, submitted.load(), analyzed.load(), state.error,
          state.progress->latest().ordinal, state.performance.model_dropped,
          state.performance.ingress_dropped);
  REQUIRE(first_ready);
  CHECK(installed == 3);
  CHECK(concurrent);
  check_independent_streams(streams);
  if (moving) {
    if (region_built) {
      const auto& capture = frame.view().capture;
      const auto binding = spatial_binding(capture);
      const auto key =
          LiveCompiledPolicy::Key(*frame.view().analysis->completion()->catalog().catalog, 0);
      const imaging::VisualRegion area{capture.sampled.x + 8, capture.sampled.y + 8, 8, 8};
      auto policy = std::make_shared<LivePolicyRead>();
      policy->policy.crops = {{}, {true, false}, {true, false}};
      policy->policy.regions = {{{1}, LiveRuleKind::Allowed, true, key, binding, area}};
      auto layer =
          additive_color_layer({.id = {1}, .target = key, .binding = binding, .domain = area});
      layer.allow_cutoff = layer.create_mask = true;
      layer.recipe.smooth_mask = true;
      layer.recipe.density_threshold = .19F;
      policy->policy.layers.push_back(layer);
      plane.configure_policy(policy, {});
      std::move(frame).Complete();
      REQUIRE(wait_for_output(plane, changed, &frame, [&](const auto&, const auto& view) {
        return view.analysis->decisions() && view.analysis->decisions()->request == policy;
      }));
    }
    LiveCompositeOutputLease retained;
    std::vector<std::uint8_t> previous;
    bool saw_model{}, saw_authored{};
    const auto pixels = [](const LiveCompositeOutputLease& lease) {
      const auto& view = lease.view();
      std::vector<std::uint8_t> result(std::size_t(view.width) * view.height * 4);
      MMLTK_REQUIRE_CUDA(cudaEventSynchronize(reinterpret_cast<cudaEvent_t>(view.ready_event)));
      read_output_rgba(view, gpu::ImagePlaneKind::Semantic, {view.width, view.height}, result);
      return result;
    };
    for (unsigned n = 0; n < (paced ? 48U : 24U); ++n) {
      const auto& view = frame.view();
      const auto& decisions = *view.analysis->decisions();
      if (paced) {
        const auto delay = n ? std::min(5U, (n - 1) / 7) : 0U;
        REQUIRE(view.pacing.frames == delay);
        REQUIRE(view.arrival == view.analysis->completion()->arrival());
        CHECK(view.analysis->frame() == frame.frame_revision().frame);
        CHECK(view.analysis->regions().front().boxes_xyxy.front()[0] ==
              4.F + 2.F * static_cast<float>(view.analysis->frame().sequence % 3));
        CHECK(completed.load() == n + delay + 1);
      }
      REQUIRE(decisions.assist_failure.empty());
      if (region_built) {
        saw_model |= std::ranges::any_of(decisions.candidates, &LiveDecision::display);
        saw_authored |= !decisions.authored.empty();
        CHECK(decisions.authored.size() +
                  std::ranges::count(decisions.candidates, true, &LiveDecision::display) ==
              1);
        for (const auto& d : decisions.candidates)
          if (d.display)
            CHECK(d.display_box == std::array<float, 4>{8, 8, 16, 16});
        for (const auto& a : decisions.authored)
          CHECK(a.mask.bounds == imaging::VisualRegion{8, 8, 8, 8});
      } else
        REQUIRE(decisions.groups.size() == 3);
      const auto actual = pixels(frame);
      bool paired = true;
      for (unsigned y = 0; y < view.height; ++y)
        for (unsigned x = 0; x < view.width; ++x) {
          const bool covered =
              std::ranges::any_of(decisions.candidates,
                                  [&](const auto& d) {
                                    if (!d.display)
                                      return false;
                                    const auto& b = *d.display_box;
                                    return float(x) + .5F >= b[0] && float(x) + .5F < b[2] &&
                                           float(y) + .5F >= b[1] && float(y) + .5F < b[3];
                                  }) ||
              std::ranges::any_of(decisions.authored, [&](const auto& a) {
                const auto b = a.mask.bounds;
                return x >= b.x && y >= b.y && x < b.x + b.width && y < b.y + b.height;
              });
          paired &= actual[(std::size_t(y) * view.width + x) * 4 + 3] == (covered ? 115 : 0);
        }
      CAPTURE(n, view.analysis->frame().sequence);
      CHECK(paired);
      if (retained) {
        CHECK(pixels(retained) == previous);
        std::move(retained).Complete();
      }
      previous = actual;
      const auto id = view.analysis->frame();
      retained = std::move(frame);
      if (paced && n && n <= 35 && n % 7 == 0) {
        // On a ramp step the next completion retains this display for a second
        // interval. Advance the source on decision completion, independent of draw.
        const auto before = completed.load();
        camera.emit();
        REQUIRE(changed.Wait([&] { return completed.load() > before; }, 10s));
      }
      camera.emit();
      REQUIRE(wait_for_output(plane, changed, &frame, {}, [&](const auto& revision) {
        return revision.frame.sequence > id.sequence;
      }));
    }
    std::move(retained).Complete();
    std::move(frame).Complete();
    if (region_built) {
      CHECK(saw_model);
      CHECK(saw_authored);
    }
    return;
  }
  const auto& product = *frame.view().analysis;
  REQUIRE(product.regions().size() == 3);
  CHECK(product.regions()[1].source_region == runtime::AnalysisRegion{32, 0, 32, 32});
  const auto right_box =
      spanning ? std::array<float, 4>{64, 20, 88, 30} : std::array<float, 4>{68, 20, 84, 36};
  CHECK(product.regions()[2].Instance(0).box == right_box);
  REQUIRE(product.decisions());
  // Final class-aware merging combines the nested same-class box while
  // retaining both mask members; separate crops remain three visible objects.
  CHECK(std::ranges::count(product.decisions()->candidates, true, &LiveDecision::display) == 3);
  CHECK(std::ranges::count(product.decisions()->candidates, true, &LiveDecision::duplicate) ==
        (spanning ? 1 : 0));
  CHECK(product.decisions()->groups.size() == 3);
  CHECK(product.decisions()->group_members.size() == (spanning ? 4 : 3));
  REQUIRE(std::ranges::all_of(product.decisions()->candidates, [](const auto& d) {
    return !d.display || (d.track_id && d.display_box.has_value());
  }));
  const auto& view = frame.view();
  // Neighbouring crops have no shared pixels. Keep each outer stroke, both
  // mask interiors and the nested mask at x=12 in the first region.
  const auto points = spanning ? std::array{std::array{7U, 25U, 255U}, std::array{89U, 25U, 255U},
                                            std::array{40U, 25U, 115U}, std::array{76U, 25U, 115U},
                                            std::array{12U, 25U, 115U}}
                               : std::array{std::array{19U, 10U, 255U}, std::array{35U, 10U, 255U},
                                            std::array{24U, 18U, 115U}, std::array{76U, 28U, 115U},
                                            std::array{40U, 20U, 115U}};
  for (const auto point : points) {
    CAPTURE(spanning, point);
    std::array<std::uint8_t, 4> pixel{};
    MMLTK_REQUIRE_CUDA(cudaEventSynchronize(reinterpret_cast<cudaEvent_t>(view.ready_event)));
    MMLTK_REQUIRE_CUDA(cudaMemcpy(
        pixel.data(),
        reinterpret_cast<const void*>(view.semantic + point[1] * view.semantic_pitch_bytes +
                                      point[0] * 4),
        pixel.size(), cudaMemcpyDeviceToHost));
    CHECK(pixel[3] == point[2]);
  }
  auto retained = product.completion();
  std::move(frame).Complete();
  REQUIRE(plane.edit(BeginLiveCrop{}));
  auto facts = plane.capture_facts();
  facts.regions[2].y += 1;
  REQUIRE(plane.edit(LiveCrop{facts.identity, facts.regions}));
  CHECK(installed == 3);
  verify_submission_order = false;
  const auto await_regions = [&](std::size_t count) {
    camera.emit();
    REQUIRE(wait_for_output(plane, changed, nullptr, [&](const auto&, const auto& output) {
      return output.analysis && output.analysis->analyzed() &&
             output.analysis->regions().size() == count;
    }));
  };
  REQUIRE(plane.edit(BeginLiveCrop{}));
  facts = plane.capture_facts();
  facts.regions.push_back({32, 32, 32, 32});
  REQUIRE(plane.edit(LiveCrop{facts.identity, facts.regions}));
  await_regions(4);
  CHECK(installed == 4);
  REQUIRE(plane.edit(BeginLiveCrop{}));
  facts = plane.capture_facts();
  facts.regions.resize(2);
  REQUIRE(plane.edit(LiveCrop{facts.identity, facts.regions}));
  await_regions(2);
  CHECK(installed == 4);
  REQUIRE(plane.stop().ok());
  CHECK(retained->candidates()->regions().size() == 3);
}

TEST_CASE("Live screen leases preserve one permission and exact preview and crop-local analysis",
          "[live][cuda][screen]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA unavailable for Live screen processing");
  namespace fixture = capture::test_support;
  fixture::ScreenCaptureFixture desktop(
      {.pattern = {.width = 83, .height = 71, .stationary = true}});
  StartupOwner owner;
  auto config = owner.Configuration();
  config.source = LiveSource::Screen;
  config.composite_slots = 1;
  config.output_capacity = {64, 48};
  config.crop_placements = {{0, 0, {64, 48}}};
  config.screen_bus_address = desktop.bus_address();

  struct Signals {
    test::TestNotification changed;
    std::atomic_uint analysis{}, admissions{};
    std::atomic_uint64_t analyzed_frame{};
  } signals;

  config.detection_completed = [&](auto completion) {
    signals.analyzed_frame.store(completion->frame().sequence);
    signals.changed.notify();
  };
  LiveMediaDataPlane plane(config);
  const auto stop = start_scoped_plane(
      plane, &signals.changed, [&signals](runtime::BorrowedCommandStream stream, std::stop_token) {
        ++signals.admissions;
        return std::make_shared<PlaneTestProvider>(stream.native_handle,
                                                   PlaneInputs{.calls = &signals.analysis});
      });
  std::uint64_t previous = 0;
  auto output = [&] {
    LiveCompositeOutputLease lease;
    REQUIRE(wait_for_output(
        plane, signals.changed, &lease,
        [&](const auto& revision, const auto& view) {
          if (view.capture.preview || view.analysis->analyzed())
            return true;
          previous = revision.revision;
          return false;
        },
        [&](const auto& revision) { return revision.revision > previous; }, 12s));
    previous = lease.frame_revision().revision;
    return lease;
  };
  auto preview = output();
  auto facts = plane.capture_facts();
  REQUIRE(facts.mode == LiveCaptureMode::Editing);
  CHECK(facts.default_crop == VisualRegion{9, 11, 64, 48});
  CHECK(preview.view().capture.identity == facts.identity);
  CHECK(preview.view().capture.preview);
  CHECK(preview.view().analysis == nullptr);
  CHECK(preview.view().capture.sampled == VisualRegion{0, 0, 83, 71});
  CHECK(preview.view().width == 56);
  CHECK(preview.view().height == 48);
  CHECK(signals.analysis == 0);
  LiveCompositeOutputLease final_output;
  SECTION("Stop closes the monitor before a retained output finishes its read") {
    auto stopping = test::launch_async([&] { return plane.stop(); });
    const test::ScopedTestCleanup complete([&] {
      if (preview)
        std::move(preview).Complete();
    });
    CHECK(desktop.wait_for_close());
    CHECK_FALSE(plane.admitted_run_terminal());
    std::array<std::uint8_t, 4> pixel{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(pixel.data(), reinterpret_cast<const void*>(preview.view().clean),
                                  pixel.size(), cudaMemcpyDeviceToHost));
    std::move(preview).Complete();
    CHECK(test::await_test_future(stopping, "screen Stop after retained read").ok());
    REQUIRE(plane.admitted_run_terminal());
    CHECK(plane.admitted_run_terminal()->cleanup_status().ok());
  }
  SECTION(
      "A stationary monitor recomposes the exact admitted mask without resubmitting or burning "
      "clean pixels") {
    REQUIRE(signals.changed.Wait([&] { return plane.model_state().phase == LiveModelPhase::Ready; },
                                 10s));
    const auto preview_generation = plane.model_state().generation;
    CHECK(preview.view().model_generation == 0);
    std::move(preview).Complete();
    REQUIRE(plane.edit(LiveCrop{facts.identity, {{2, 3, 32, 32}}}));
    auto masked = output();
    const auto original = masked.frame_revision().frame;
    const auto generation = masked.view().model_generation;
    CHECK(generation > preview_generation);
    CHECK(plane.model_state().generation == generation);
    const auto calls = signals.analysis.load();
    const auto read = [](CUdeviceptr base, std::size_t pitch) {
      std::array<std::uint8_t, 4> rgba;
      MMLTK_REQUIRE_CUDA(cudaMemcpy(rgba.data(),
                                    reinterpret_cast<const void*>(base + pitch * 12 + 12 * 4), 4,
                                    cudaMemcpyDeviceToHost));
      return rgba;
    };
    const auto check_semantic = [&](const LiveCompositeOutputLease& lease,
                                    std::array<std::uint8_t, 4> expected) {
      MMLTK_REQUIRE_CUDA(
          cudaEventSynchronize(reinterpret_cast<cudaEvent_t>(lease.view().ready_event)));
      CHECK(read(lease.view().semantic, lease.view().semantic_pitch_bytes) == expected);
    };
    check_semantic(masked, {255, 0, 0, 115});
    CHECK(read(masked.view().clean, masked.view().clean_pitch_bytes) ==
          fixture::MonitorPattern::rgba(14, 15));
    plane.configure_model(true, {.neon_masks = true});
    std::move(masked).Complete();
    auto neon = output();
    check_semantic(neon, {0, 255, 0, 179});
    CHECK(neon.frame_revision().frame == original);
    CHECK(signals.analysis == calls);
    plane.configure_model(true, {.neon_masks = true, .mask_opacity = .4F});
    std::move(neon).Complete();
    auto translucent = output();
    check_semantic(translucent, {0, 255, 0, 102});
    plane.configure_model(true, {.masks = false});
    std::move(translucent).Complete();
    auto plain = output();
    check_semantic(plain, {});
    CHECK(plain.frame_revision().frame == original);
    CHECK(plain.view().model_generation == generation);
    CHECK(plain.view().analysis->regions().front().count == 1);
    CHECK(read(plain.view().clean, plain.view().clean_pitch_bytes) ==
          fixture::MonitorPattern::rgba(14, 15));
    CHECK(signals.analysis == calls);
    const auto dirty_slot = plain.frame_revision().slot;
    const auto dirty_allocation = plain.view().semantic;
    CHECK_FALSE(plain.view().semantic_transparent);
    std::move(plain).Complete();
    plane.configure_model(true,
                          {.labels = false, .masks = false, .boxes = false, .skeletons = false});
    auto empty = output();
    CHECK(empty.frame_revision().frame == original);
    CHECK(empty.view().semantic_transparent);
    const auto& view = empty.view();
    MMLTK_REQUIRE_CUDA(cudaEventSynchronize(reinterpret_cast<cudaEvent_t>(view.ready_event)));
    std::array<std::uint8_t, 32U * 32U * 4U> bytes{};
    read_output_rgba(view, gpu::ImagePlaneKind::Semantic, {32, 32}, bytes);
    CHECK(std::ranges::all_of(bytes, [](auto byte) { return byte == 0U; }));
    if (empty.frame_revision().slot == dirty_slot)
      CHECK(view.semantic == dirty_allocation);
    CHECK(signals.analysis == calls);
    final_output = std::move(empty);
  }
  SECTION(
      "Withdrawing Apply during transfer preparation retains the crop across a same-coordinate "
      "replacement") {
    test::TestGate preparing{"reserve larger transfer pages"};
    registering_transfer = &preparing;
    std::stop_source withdrawn;
    auto applying = test::launch_async([&] {
      return plane.edit(LiveCrop{facts.identity, {{0, 0, 64, 48}}}, withdrawn.get_token());
    });
    const test::ScopedTestCleanup release([&] {
      registering_transfer = nullptr;
      withdrawn.request_stop();
      preparing.Release();
    });
    REQUIRE(preparing.WaitEntered(8s));
    withdrawn.request_stop();
    preparing.Release();
    const auto status = test::await_test_future(applying, "withdraw prepared crop");
    REQUIRE(status.code == capture::StatusCode::kNotReady);
    CHECK(plane.first_failure().ok());
    CHECK(plane.capture_facts() == facts);
    std::move(preview).Complete();
    desktop.change({.width = 83, .height = 71, .rgb = true, .stationary = true});
    auto replacement = output();
    REQUIRE(replacement.view().capture.preview);
    CHECK(replacement.view().capture.identity == facts.identity);
    std::move(replacement).Complete();
    REQUIRE(plane.edit(CancelLiveCrop{}).ok());
    auto resumed = output();
    CHECK(resumed.view().capture.sampled == facts.committed);
    final_output = std::move(resumed);
  }
  SECTION("Processing or transfer capacity refusal keeps the preview and admits a smaller crop") {
    const auto allocation = GENERATE(RefuseAllocation::Graph, RefuseAllocation::Transfer);
    const test::ScopedTestCleanup disarm([] { refuse_allocation = RefuseAllocation::None; });
    refuse_allocation = allocation;
    const auto refused = plane.edit(LiveCrop{facts.identity, {facts.default_crop}});
    CHECK(refused.code == capture::StatusCode::kCapacityRefused);
    CHECK(refused.message.contains(
        allocation == RefuseAllocation::Graph ? "processing extent" : "screen transfer pages"));
    REQUIRE(refuse_allocation.load() == RefuseAllocation::None);
    CHECK(plane.capture_facts() == facts);
    CHECK(plane.first_failure().ok());
    const auto retained = plane.newest_revision();
    REQUIRE(retained);
    CHECK(retained->revision == preview.frame_revision().revision);
    CHECK(retained->frame == preview.frame_revision().frame);
    CHECK(retained->ready_event == preview.frame_revision().ready_event);
    CHECK(preview.view().capture.identity == facts.identity);
    std::array<std::uint8_t, 4> preview_pixel{};
    MMLTK_REQUIRE_CUDA(cudaMemcpy(preview_pixel.data(),
                                  reinterpret_cast<const void*>(preview.view().clean + 4 * 17), 4,
                                  cudaMemcpyDeviceToHost));
    CHECK(preview_pixel == fixture::MonitorPattern::rgba(17 * 83 / 56, 0));
    std::move(preview).Complete();
    const VisualRegion smaller{2, 3, 32, 32};
    REQUIRE(plane.edit(LiveCrop{facts.identity, {smaller}}));
    auto resized = output();
    CHECK(resized.view().capture.sampled == smaller);
    CHECK(resized.view().analysis->analyzed());
    CHECK(signals.admissions == 1);
    CHECK(desktop.observations().published == 1);
    final_output = std::move(resized);
  }
  SECTION("Held slots across transitions and source loss") {
    REQUIRE(plane.edit(CancelLiveCrop{}));
    // The single run-wide lease can still read the old preview during processing.
    std::array<std::uint8_t, 4> origin{};
    const auto check_clean_origin = [&](const LiveCompositeOutputLease& lease) {
      MMLTK_REQUIRE_CUDA(cudaMemcpy(origin.data(),
                                    reinterpret_cast<const void*>(lease.view().clean), 4,
                                    cudaMemcpyDeviceToHost));
      CHECK(origin == fixture::MonitorPattern::rgba(facts.default_crop.x, facts.default_crop.y));
    };
    MMLTK_REQUIRE_CUDA(cudaMemcpy(origin.data(), reinterpret_cast<void*>(preview.view().clean), 4,
                                  cudaMemcpyDeviceToHost));
    CHECK(origin == std::array<std::uint8_t, 4>{0, 0, 0, 255});
    std::move(preview).Complete();
    auto cropped = output();
    CHECK_FALSE(cropped.view().capture.preview);
    CHECK(cropped.view().capture.sampled == facts.default_crop);
    CHECK(cropped.view().analysis->analyzed());
    auto original_completion = cropped.view().analysis->completion();
    REQUIRE(original_completion);
    const auto original = original_completion->capture_frame();
    REQUIRE(original.valid());
    const auto initial_calls = signals.analysis.load();
    REQUIRE(plane.edit(BeginLiveCrop{}));
    REQUIRE(plane.edit(CancelLiveCrop{}));
    // A second command crosses the worker after it has attempted crop reentry.
    CHECK_FALSE(plane.edit(LiveCrop{facts.identity, {facts.default_crop}}));
    CHECK_FALSE(plane.newest_revision());
    // Capture and the first new submission progress even with a held compositor slot.
    REQUIRE(signals.changed.Wait(
        [&] { return signals.analyzed_frame.load() > original_completion->frame().sequence; },
        12s));
    CHECK(cropped.view().analysis->completion() == original_completion);
    check_clean_origin(cropped);
    std::move(cropped).Complete();
    auto resumed = output();
    REQUIRE(resumed.view().analysis->completion());
    CHECK(resumed.view().analysis->completion()->frame() != original_completion->frame());
    CHECK(resumed.view().analysis->completion()->capture_frame() == original);
    original_completion.reset();
    CHECK(resumed.view().capture.sampled == facts.default_crop);
    CHECK_FALSE(resumed.view().capture.preview);
    check_clean_origin(resumed);
    CHECK(signals.analysis >= initial_calls + 1);
    std::move(resumed).Complete();
    for (const unsigned offset : {2U, 7U}) {
      REQUIRE(plane.edit(BeginLiveCrop{}));
      const auto paused = signals.analysis.load();
      auto editing = output();
      REQUIRE(editing.view().capture.preview);
      std::move(editing).Complete();
      CHECK(signals.analysis == paused);
      CHECK_FALSE(plane.edit(LiveCrop{{facts.identity.session + 1, 1}, {{0, 0, 32, 32}}}));
      CHECK(plane.capture_facts().mode == LiveCaptureMode::Editing);
      const VisualRegion region{offset, 5, 32, 32};
      REQUIRE(plane.edit(LiveCrop{facts.identity, {region}}));
      auto held = output();
      const auto& view = held.view();
      REQUIRE(view.capture.sampled == region);
      REQUIRE(view.width == 32);
      REQUIRE(view.height == 32);
      REQUIRE(view.analysis->analyzed());
      const auto semantic = view.analysis->regions().front();
      CHECK(semantic.source_region.x == 0);
      CHECK(semantic.source_region.y == 0);
      CHECK(semantic.source_region.width == 32);
      CHECK(semantic.source_region.height == 32);
      std::array<std::uint8_t, 4> first{};
      MMLTK_REQUIRE_CUDA(
          cudaMemcpy(first.data(), reinterpret_cast<void*>(view.clean), 4, cudaMemcpyDeviceToHost));
      CHECK(first == fixture::MonitorPattern::rgba(offset, 5));
      std::move(held).Complete();
    }
    CHECK(signals.admissions == 1);
    CHECK(desktop.observations().monitor_selections == 1);
    CHECK(desktop.observations().published == 1);
    // CLEANUP-IGNORE: A new monitor frame tests held analyzed-source continuity; the other change occurs while an unapplied crop is being withdrawn.
    desktop.change({.width = 83, .height = 71, .rgb = true, .stationary = true});
    // CLEANUP-IGNORE: Acquiring and checking a completion precedes separate new-capture and retained-capture identity assertions.
    auto advanced = output();
    REQUIRE(advanced.view().analysis->completion());
    CHECK(advanced.view().analysis->completion()->capture_frame().session == original.session);
    CHECK(advanced.view().analysis->completion()->capture_frame().sequence > original.sequence);
    std::move(advanced).Complete();
    REQUIRE(plane.edit(BeginLiveCrop{}));
    auto last = output();
    desktop.remove_source();
    {
      REQUIRE(signals.changed.Wait([&] { return !plane.newest_revision(); }, 5s));
    }
    auto edit = test::launch_async([&] { return plane.edit(CancelLiveCrop{}); });
    const test::ScopedTestCleanup complete([&] {
      if (last)
        std::move(last).Complete();
    });
    CHECK_FALSE(test::await_test_future(edit, "edit during source retirement"));
    CHECK_FALSE(plane.admitted_run_terminal());
    // The copied product retains its own storage after the source session closes.
    REQUIRE(desktop.wait_for_close());
    CHECK(desktop.observations().session_closes == 1);
    MMLTK_REQUIRE_CUDA(cudaMemcpy(origin.data(), reinterpret_cast<void*>(last.view().clean), 4,
                                  cudaMemcpyDeviceToHost));
    std::move(last).Complete();
    CHECK_FALSE(plane.stop().ok());
    REQUIRE(plane.admitted_run_terminal());
    CHECK(plane.admitted_run_terminal()->cleanup_status().ok());
    REQUIRE(desktop.wait_for_close());
  }
  if (final_output) {
    CHECK(desktop.observations().monitor_selections == 1);
    std::move(final_output).Complete();
    REQUIRE(plane.stop().ok());
  }
}

TEST_CASE("Live media leases keep capture clean beside masks boxes and manual alpha",
          "[live][cuda][planes]") {
  const int mode = GENERATE(0, 1, 2);  // Capture only, completed zero, completed mask/box.
  CAPTURE(mode);
  test::ScopedTempDir directory("live-media-planes");
  test_support::LiveCaptureFixture capture(directory / "capture.fifo", 16);
  StartupOwner owner;
  auto config = owner.Configuration();
  config.capture.device_path = capture.path();
  config.capture.device_api = capture.api();
  config.raw_history_slots = 16;
  CameraReadback readback;
  LiveMediaDataPlane plane(config);
  std::mutex mutex;
  std::condition_variable changed;
  std::uint64_t generation = 0;

  struct Notification {
    std::mutex* mutex;
    std::condition_variable* changed;
    std::uint64_t* generation;
  } notification{&mutex, &changed, &generation};

  plane.set_revision_listener({&notification, [](void* context) noexcept {
                                 auto& state = *static_cast<Notification*>(context);
                                 {
                                   std::scoped_lock lock(*state.mutex);
                                   ++*state.generation;
                                 }
                                 state.changed->notify_one();
                               }});
  ManualOverlayDocumentSnapshot manual{};
  manual.capture_width = manual.capture_height = 32;
  ManualOverlayInstance object{};
  object.instance_id = "manual";
  object.mask_region = {8, 8, 8, 8};
  object.mask.assign(64, 1);
  object.style = ManualOverlayStyle{.r = 0, .g = 100, .b = 0, .alpha = 128};
  manual.instances.push_back(std::move(object));
  plane.publish_manual_overlay(std::move(manual));
  LiveAnalysisProviderFactory factory;
  if (mode)
    factory = plane_factory({.empty = mode == 1});
  REQUIRE(plane.start(single_model(factory)).running());
  const test::ScopedTestCleanup cleanup([&] { static_cast<void>(plane.stop()); });
  REQUIRE(plane.edit(CancelLiveCrop{}).ok());
  LiveCompositeOutputLease held;
  std::array<std::uint8_t, 32 * 32 * 4> clean{}, semantic{};
  std::uint64_t observed = 0;
  const auto deadline = std::chrono::steady_clock::now() + 20s;
  const auto acquire_next = [&](LiveCompositeOutputLease& output, std::string_view stage) {
    INFO(stage);
    for (;;) {
      {
        std::unique_lock lock(mutex);
        REQUIRE(changed.wait_until(lock, deadline, [&] { return generation != observed; }));
        observed = generation;
      }
      const auto revision = plane.newest_revision();
      if (revision && plane.try_acquire_output(*revision, &output))
        return;
    }
  };
  for (;;) {
    acquire_next(held, "clean and annotated planes");
    const auto view = held.view();
    MMLTK_REQUIRE_CUDA(cudaEventSynchronize(reinterpret_cast<cudaEvent_t>(view.ready_event)));
    read_output_rgba(view, gpu::ImagePlaneKind::Clean, {32, 32}, clean);
    read_output_rgba(view, gpu::ImagePlaneKind::Semantic, {32, 32}, semantic);
    const auto center = (10 * 32 + 10) * 4;
    if (semantic[center + 1] && (!mode || view.analysis->analyzed()))
      break;
    std::move(held).Complete();
  }
  for (std::size_t y = 0; y < 32; ++y)
    for (std::size_t x = 0; x < 32; ++x) {
      const auto offset = (y * 32 + x) * 4;
      CHECK(clean[offset] == 16);
      CHECK(clean[offset + 1] == 24);
      CHECK(clean[offset + 2] == (((x / 16 + y / 16) % 2) ? 48 : 96));
      CHECK(clean[offset + 3] == 255);
    }
  CHECK(held.view().analysis->analyzed() == (mode != 0));
  if (mode)
    CHECK(held.view().analysis->regions().front().count == (mode == 2 ? 1 : 0));
  const auto center = (10 * 32 + 10) * 4;
  CHECK(semantic[center + 3] == (mode == 2 ? 185 : 128));
  CHECK(semantic[center] == (mode == 2 ? 78 : 0));
  CHECK(semantic[center + 1] == (mode == 2 ? 69 : 100));
  if (mode == 2) {
    // Box strokes extend outside the bounds; the inside corner remains mask.
    CHECK(semantic[(4 * 32 + 3) * 4] == 255);
    CHECK(semantic[(4 * 32 + 3) * 4 + 3] == 255);
    CHECK(semantic[(4 * 32 + 4) * 4 + 3] == 115);
    const auto& geometry = held.view().capture;
    const auto binding = spatial_binding(geometry);
    auto policy = std::make_shared<LivePolicyRead>();
    policy->policy.regions.push_back({{1},
                                      LiveRuleKind::Background,
                                      true,
                                      {},
                                      binding,
                                      {geometry.sampled.x + 3, geometry.sampled.y + 3, 12, 12}});
    LiveAssistLayer invalid{.id = {1}};
    invalid.recipe.color.enabled = true;
    invalid.recipe.color.swatch.saturation = 2;
    policy->policy.layers.push_back(invalid);
    // A visualization-only layer does not affect model confidence. Request its
    // preview to exercise the invalid recipe and retain the clean/model planes.
    const LiveViewRequest requested{1, {LiveAssistView::Layer, {1}, .75F}};
    plane.configure_policy(policy, requested);
    LiveCompositeOutputLease updated;
    for (;;) {
      acquire_next(updated, "invalid preview fallback");
      const auto decision = updated.view().analysis->decisions();
      if (decision && !decision->assist_failure.empty())
        break;
      std::move(updated).Complete();
    }
    const auto& clipped = *updated.view().analysis->decisions();
    REQUIRE(clipped.candidates.size() == 1);
    CHECK(clipped.candidates.front().evidence_available);
    CHECK(clipped.candidates.front().overlap);
    CHECK(clipped.candidates.front().training);
    CHECK(clipped.candidates.front().raw == clipped.candidates.front().adjusted);
    auto clipped_ink = semantic;
    read_output_rgba(updated.view(), gpu::ImagePlaneKind::Semantic, {32, 32}, clipped_ink);
    CHECK(clipped_ink[(4 * 32 + 3) * 4 + 3] == 0);      // Part of a crossing box.
    CHECK(clipped_ink[(4 * 32 + 4) * 4 + 3] == 0);      // Its mask at the inside corner.
    CHECK(clipped_ink[(10 * 32 + 10) * 4 + 3] == 128);  // Manual ink remains inside the rule.
    CHECK(clipped_ink[(20 * 32 + 20) * 4 + 3] > 0);
    const auto active_policy = clipped.policy;
    CHECK(active_policy->revision != held.view().analysis->decisions()->policy->revision);
    std::move(updated).Complete();
    HeldReceiverFixture renderer;
    LiveAnalysisProduct projected;
    auto drawn = renderer.Render(*held.view().analysis, projected, policy, requested,
                                 held.view().display, {});
    REQUIRE(drawn.valid());
    REQUIRE(projected.decisions());
    CHECK(projected.decisions()->policy == active_policy);
    CHECK(projected.decisions()->view == requested);
    CHECK_FALSE(projected.decisions()->preview_applied);
    CHECK(projected.decisions()->candidates.front().evidence_available);
    CHECK_FALSE(projected.decisions()->assist_failure.empty());
    CHECK(projected.decisions()->candidates.front().adjusted ==
          projected.decisions()->candidates.front().raw);
    CHECK(projected.decisions()->candidates.front().training);
    const auto check_plane = [&](std::size_t index, const auto& expected) {
      auto actual = expected;
      const auto plane_view = drawn.plane(index).plane();
      REQUIRE(plane_view.descriptor.width == 32);
      REQUIRE(plane_view.descriptor.height == 32);
      REQUIRE(plane_view.descriptor.row_bytes() == 128);
      MMLTK_REQUIRE_CUDA(gpu::test_support::read_runtime_plane(
          plane_view, std::as_writable_bytes(std::span{actual})));
      CHECK(actual == expected);
    };
    check_plane(0, clean);
    check_plane(1, clipped_ink);
    const auto held_semantic = drawn.plane(1).plane();
    std::array<std::uint8_t, 4> ink{};
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(ink.data(),
                   reinterpret_cast<const void*>(held_semantic.data +
                                                 10 * held_semantic.descriptor.pitch_bytes + 40),
                   4, cudaMemcpyDeviceToHost));
    CHECK(ink[3] == 128);
    auto recovered = std::make_shared<LivePolicyRead>(*policy);
    recovered->policy.layers[0].recipe.color.swatch.saturation = 0;
    drawn = {};
    const auto retried = renderer.Render(*held.view().analysis, projected, recovered, requested,
                                         held.view().display, {});
    CHECK(retried.valid());
    CHECK(projected.decisions()->view == requested);
    CHECK(projected.decisions()->preview_applied);
    CHECK(projected.decisions()->candidates.front().evidence_available);
    CHECK(projected.decisions()->assist_failure.empty());
    plane.configure_policy(recovered, requested);
    for (;;) {
      acquire_next(updated, "recovered preview");
      const auto decision = updated.view().analysis->decisions();
      std::move(updated).Complete();
      if (decision && decision->request == recovered && decision->assist_failure.empty()) {
        CHECK(decision->policy == projected.decisions()->policy);
        CHECK(decision->view == requested);
        CHECK(decision->preview_applied);
        break;
      }
    }
    CHECK(plane.model_state().phase == LiveModelPhase::Ready);
  }
  namespace raster = mmltk::backend::imaging::raster;
  test::ScopedTestStream composite_stream;
  auto output = test::allocate_cuda_test_object<decltype(clean)>();
  REQUIRE(raster::finalize_rgba(
              {.clean = {reinterpret_cast<const std::uint8_t*>(held.view().clean),
                         held.view().clean_pitch_bytes, 32, 32},
               .semantic = {reinterpret_cast<const std::uint8_t*>(held.view().semantic),
                            held.view().semantic_pitch_bytes, 32, 32},
               .destination = {reinterpret_cast<std::uint8_t*>(output.get()), 128, 32, 32},
               .stream = {composite_stream.get()}}) == cudaSuccess);
  decltype(clean) composite;
  MMLTK_REQUIRE_CUDA(cudaMemcpyAsync(composite.data(), output.get(), composite.size(),
                                     cudaMemcpyDeviceToHost, composite_stream.get()));
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(composite_stream.get()));
  CHECK(composite[center] == (mode == 2 ? 60 : 7));
  CHECK(composite[center + 1] == (mode == 2 ? 56 : 62));
  CHECK(composite[center + 2] == (mode == 2 ? 26 : 47));
  CHECK(composite[center + 3] == 255);
  const auto& raw =
      readback.Read(plane, held.frame_revision().frame, "Live clean raw readback", 2s);
  CHECK(raw[0] == 96);
  CHECK(raw[1] == 24);
  CHECK(raw[2] == 16);
  auto stop = test::launch_async([&] { return plane.stop(); });
  test::ScopedTestCleanup release_held([&] {
    if (held)
      std::move(held).Complete();
  });
  // The exact acquired slot keeps both physical planes alive during Stop.
  read_output_rgba(held.view(), gpu::ImagePlaneKind::Clean, {32, 32}, clean);
  CHECK(clean[0] == 16);
  std::move(held).Complete();
  CHECK(test::await_test_future(stop, "Live plane retirement").ok());
}

TEST_CASE("Live capture custody and pending physical release cannot prove no-custody recovery",
          "[live][cuda][startup]") {
  StartupOwner owner;
  test::ScopedTempDir directory("live-pending-release");
  test_support::LiveCaptureFixture camera(directory / "capture.fifo");
  test::TestGate release_gate{"Live capture host release"};
  std::atomic_uint released{};
  auto config = owner.Configuration(&camera);
  test_support::LiveCaptureIntercept intercept(
      camera,
      [](auto forward, int, unsigned long request, void*) noexcept {
        if (request == VIDIOC_STREAMON) {
          errno = EIO;
          return -1;
        }
        return forward();
      },
      [&](std::uint32_t slot) noexcept {
        if (slot == 0)
          release_gate.ArriveAndWait();
        ++released;
      });
  config.capture.device_api = intercept.api();
  LiveMediaDataPlane plane(config);
  auto startup = test::launch_async([&] { return plane.start(); });
  const auto release = release_on_exit(release_gate);
  REQUIRE(release_gate.WaitEntered(20s));
  CHECK_FALSE(plane.no_custody_start_settlement().ok());
  CHECK_FALSE(plane.admitted_run_terminal());
  CHECK(released == 0);
  release_gate.Release();
  const auto start = test::await_test_future(startup, "Live capture startup", 20s);
  REQUIRE(start.valid());
  REQUIRE(start.has_custody());
  CHECK_FALSE(plane.no_custody_start_settlement().ok());
  CHECK_FALSE(plane.stop().ok());
  const auto terminal = plane.admitted_run_terminal();
  REQUIRE(terminal);
  CHECK(terminal->valid());
  CHECK(terminal->capture_terminal().kind == capture::CaptureStopKind::kStartupFailed);
  CHECK(released == config.capture.v4l2_buffer_count);
  CHECK_FALSE(plane.no_custody_start_settlement().ok());
}

TEST_CASE(
    "Live rejects placement belonging to a different capture receiver before allocating resources",
    "[live][numa]") {
  int owner = 0;
  LiveDataPlaneConfig config;
  config.source = LiveSource::VideoDevice;
  config.resource_worker = mmltk::frameworks::gpu::ResourceOwnerWorkerCapability{
    &owner, 1, [](const void*, std::uintptr_t) noexcept { return true; },
    [](const void*, std::uintptr_t) noexcept { return true; }};
  config.capture.cuda_device_index = 0;
  config.capture.execution = mmltk::frameworks::gpu::DeviceExecution{
    .device = 1, .placement = {.numa_node = 3, .cpus = {17}}};
  REQUIRE_THROWS_AS(LiveMediaDataPlane(config), std::invalid_argument);
}

constexpr PhysicalFrameRevision kRevision{
  .revision = 3U,
  .frame = {.session = 4U, .sequence = 5U},
  .slot = 1U,
  .ready_event = 6U,
};
const LiveOutputFrame kView{
  .clean = 7U,
  .clean_pitch_bytes = 32U,
  .semantic = 8U,
  .semantic_pitch_bytes = 32U,
  .width = 8U,
  .height = 2U,
  .ready_event = 6U,
};

struct LeaseProbe final {
  std::size_t completions = 0U;
  std::size_t abandonments = 0U;
  PhysicalFrameRevision observed{};

  [[nodiscard]] LiveCompositeOutputLease Lease(LiveOutputFrame view = kView,
                                               PhysicalFrameRevision revision = kRevision) & {
    return LiveCompositeOutputLease::Create(this, &Complete, &Abandon, std::move(view), revision);
  }

  static void Complete(void* context, const PhysicalFrameRevision revision) noexcept {
    auto& probe = *static_cast<LeaseProbe*>(context);
    ++probe.completions;
    probe.observed = revision;
  }

  static void Abandon(void* context, const PhysicalFrameRevision revision) noexcept {
    auto& probe = *static_cast<LeaseProbe*>(context);
    ++probe.abandonments;
    probe.observed = revision;
  }
};

TEST_CASE("Live output leases admit only completed semantics for their exact physical frame") {
  LiveAnalysisFixture source;
  LiveAnalysisProduct product;
  source.Deliver(product, kRevision.frame);
  auto view = kView;
  view.analysis = &product;
  LeaseProbe probe;
  auto lease = probe.Lease(view);
  REQUIRE(lease);
  CHECK(lease.view().analysis->frame() == lease.frame_revision().frame);
  CHECK(lease.view().analysis->regions()[0].keypoint_counts[0] == 2);
  std::move(lease).Complete();
  CHECK(probe.completions == 1);
  product.Reset({4, 6});
  CHECK_FALSE(probe.Lease(view));
  CHECK(probe.abandonments == 0);
}

TEST_CASE("completed Live output lease releases its exact source revision once") {
  LeaseProbe probe;
  auto lease = probe.Lease();
  std::move(lease).Complete();
  CHECK(probe.completions == 1U);
  CHECK(probe.abandonments == 0U);
  CHECK(probe.observed.revision == kRevision.revision);
  CHECK_FALSE(lease);
}

TEST_CASE("abandoned Live output lease terminalizes its exact source revision once") {
  LeaseProbe probe;
  {
    auto lease = probe.Lease();
    REQUIRE(lease);
  }
  CHECK(probe.completions == 0U);
  CHECK(probe.abandonments == 1U);
  CHECK(probe.observed.slot == kRevision.slot);
}

TEST_CASE("moving over an active Live output lease abandons only the displaced slot") {
  LeaseProbe first;
  LeaseProbe second;
  auto displaced = first.Lease();
  auto replacement_view = kView;
  replacement_view.ready_event = 8U;
  auto replacement = second.Lease(replacement_view, PhysicalFrameRevision{
                                                      .revision = 4U,
                                                      .frame = {.session = 4U, .sequence = 6U},
                                                      .slot = 2U,
                                                      .ready_event = 8U,
                                                    });
  REQUIRE(displaced);
  REQUIRE(replacement);
  displaced = std::move(replacement);
  std::move(displaced).Complete();
  CHECK(first.abandonments == 1U);
  CHECK(second.completions == 1U);
  CHECK(second.abandonments == 0U);
}

TEST_CASE("Live retirement claims every occupied state and preserves inert states",
          "[live][retirement]") {
  const auto initial = GENERATE(SlotState::Free, SlotState::Uploading, SlotState::Published,
                                SlotState::Acquired, SlotState::Completing, SlotState::Terminal);
  std::atomic<std::uint32_t> state{slot_state_value(initial)};
  const bool occupied = initial != SlotState::Free && initial != SlotState::Terminal;
  CHECK(claim_live_slot_retirement(state) == occupied);
  CHECK(slot_state_is(state, occupied ? SlotState::Completing : initial));
}

TEST_CASE("Live single-attempt claim preserves a concurrently replaced state",
          "[live][retirement]") {
  const auto observed = GENERATE(SlotState::Uploading, SlotState::Published, SlotState::Acquired);
  const auto replacement = GENERATE(SlotState::Free, SlotState::Completing, SlotState::Terminal);
  std::atomic<std::uint32_t> state{slot_state_value(observed)};
  // Model the state changing between the retirement acquire-load and its
  // single compare-exchange; a losing claim must not retry on the new state.
  publish_live_slot_state(state, replacement);
  CHECK_FALSE(claim_live_slot(state, observed));
  CHECK(slot_state_is(state, replacement));
}

void check_live_product_scrub(SlotState initial, SlotState released) {
  CAPTURE(initial, released);
  std::atomic<std::uint32_t> state{slot_state_value(initial)};
  PhysicalFrameRevision product = kRevision;
  REQUIRE(claim_live_slot(state, initial));
  if (initial == SlotState::Published)
    CHECK_FALSE(transition_slot_state(state, SlotState::Published, SlotState::Acquired));
  bool exclusive = false;
  publish_live_owner_slot(state, released, [&] noexcept {
    exclusive = slot_state_is(state, SlotState::Completing);
    product = {};
  });
  CHECK(exclusive);
  CHECK_FALSE(product.valid());
  CHECK(slot_state_is(state, released));
}

TEST_CASE("Live source slot publishes Free only after product scrub") {
  check_live_product_scrub(SlotState::Acquired, SlotState::Free);
}

TEST_CASE("Live fanout slot publishes Free only after completion scrub") {
  check_live_product_scrub(SlotState::Published, SlotState::Free);
}

struct CallbackWakeProbe final {
  std::size_t wakes = 0U;

  static void Wake(void* context) noexcept { ++static_cast<CallbackWakeProbe*>(context)->wakes; }
};

TEST_CASE("Live output callback guard protects source work after slot release") {
  const auto released = GENERATE(SlotState::Free, SlotState::Terminal);
  CallbackWakeProbe wake;
  LiveOutputCallbackLifetime lifetime{1U, &wake, &CallbackWakeProbe::Wake};
  REQUIRE(lifetime.acquire());
  std::atomic<std::uint32_t> state{slot_state_value(SlotState::Acquired)};
  {
    LiveOutputCallbackGuard callback{lifetime};
    REQUIRE(claim_live_slot(state, SlotState::Acquired));
    publish_live_owner_slot(state, released, [] noexcept {});
    CHECK(slot_state_is(state, released));
    CHECK_FALSE(lifetime.idle());
  }
  CHECK(lifetime.idle());
  CHECK(wake.wakes == 1U);
}

TEST_CASE("Live incomplete fanout release publishes Terminal after scrub") {
  check_live_product_scrub(SlotState::Acquired, SlotState::Terminal);
}

struct RevisionSnapshotProbe final {
  std::atomic<std::size_t> calls{0U};
  PhysicalFrameRevision revision{};

  static std::optional<PhysicalFrameRevision> Snapshot(void* context) noexcept {
    auto& probe = *static_cast<RevisionSnapshotProbe*>(context);
    probe.calls.fetch_add(1U, std::memory_order_acq_rel);
    return probe.revision.valid() ? std::optional<PhysicalFrameRevision>{probe.revision}
                                  : std::nullopt;
  }
};

struct GatedRevisionSnapshotProbe final {
  std::atomic<std::size_t> calls{0U};
  test::TestGate checked{"Live checked revision snapshot"};
  PhysicalFrameRevision revision{};

  static std::optional<PhysicalFrameRevision> Snapshot(void* context) noexcept {
    auto& probe = *static_cast<GatedRevisionSnapshotProbe*>(context);
    const std::size_t call = probe.calls.fetch_add(1U, std::memory_order_acq_rel);
    const PhysicalFrameRevision checked = probe.revision;
    if (call == 0U) {
      probe.checked.ArriveAndWait();
    }
    return checked.valid() ? std::optional<PhysicalFrameRevision>{checked} : std::nullopt;
  }
};

class GatedRevisionWait final {
public:
  GatedRevisionWait() { revisions.Reset(); }

  ~GatedRevisionWait() {
    stop.request_stop();
    probe.checked.Release();
    if (result.valid())
      result.wait();
  }

  void Start() {
    result = test::launch_async([this] {
      return revisions.Wait(stop.get_token(), &probe, &GatedRevisionSnapshotProbe::Snapshot);
    });
    REQUIRE(probe.checked.WaitEntered(2s));
  }

  void Notify(auto notify) {
    std::promise<void> started;
    auto notifier = test::launch_async([&] {
      started.set_value();
      notify();
    });
    const auto release_snapshot = release_on_exit(probe.checked);
    test::await_test_promise(started, "Live notifier started");
    probe.checked.Release();
    test::await_test_future(notifier, "Live notification settlement");
  }

  LiveRevisionWait revisions;
  GatedRevisionSnapshotProbe probe;
  std::stop_source stop;
  std::future<std::optional<PhysicalFrameRevision>> result;
};

TEST_CASE("Live revision notification is retained after checked snapshot") {
  GatedRevisionWait wait;
  wait.Start();
  wait.probe.revision = kRevision;
  wait.Notify([&] { wait.revisions.RevisionReady(); });
  const auto observed = test::await_test_future(wait.result, "Live revision settlement");
  REQUIRE(observed.has_value());
  CHECK(observed->revision == kRevision.revision);
  CHECK(wait.probe.calls.load(std::memory_order_acquire) == 2U);
}

TEST_CASE("Live admitted-run terminal notification is retained after checked snapshot") {
  GatedRevisionWait wait;
  wait.Start();

  struct TypedTerminalProbe final {
    LiveRevisionWait* revisions = nullptr;
    std::size_t notifications = 0U;

    static void Notify(void* context, const LivePhysicalTerminal&) noexcept {
      auto& probe = *static_cast<TypedTerminalProbe*>(context);
      ++probe.notifications;
      probe.revisions->Fail();
    }
  } terminal_probe{&wait.revisions};

  auto capture_terminal = std::make_shared<capture::CaptureStopTerminal>();
  capture_terminal->identity = {.session = 1U, .generation = 1U};
  LivePhysicalTerminal terminal{std::move(capture_terminal),
                                {capture::StatusCode::kInternalError, "post-start failure"}};
  LiveAdmittedRunTerminalListener listener{&terminal_probe, &TypedTerminalProbe::Notify};
  wait.Notify([&] { listener(terminal); });
  CHECK_FALSE(test::await_test_future(wait.result, "Live revision settlement").has_value());
  CHECK(wait.revisions.failed());
  CHECK(terminal_probe.notifications == 1U);
  CHECK(wait.probe.calls.load(std::memory_order_acquire) == 1U);
}

TEST_CASE("Live no-custody start failure is synchronous and has no admitted terminal") {
  const capture::CaptureSessionStartResult rejected{
    capture::CaptureSessionStartPhase::NoCustody,
    {capture::StatusCode::kNoDevice, "capture unavailable"},
    {}};
  CHECK_FALSE(rejected.running());
  CHECK_FALSE(rejected.has_custody());
}

TEST_CASE("Live revision wait returns one checked snapshot without refetch") {
  LiveRevisionWait revisions;
  revisions.Reset();
  RevisionSnapshotProbe probe;
  probe.revision = kRevision;
  const auto observed = revisions.Wait(std::stop_token{}, &probe, &RevisionSnapshotProbe::Snapshot);
  REQUIRE(observed.has_value());
  CHECK(observed->revision == kRevision.revision);
  CHECK(probe.calls.load(std::memory_order_acquire) == 1U);
}

TEST_CASE("Live terminal race refuses one observed output without borrowing") {
  struct AcquireProbe final {
    std::size_t calls = 0U;

    static bool Acquire(void* context, PhysicalFrameRevision, LiveCompositeOutputLease*) {
      ++static_cast<AcquireProbe*>(context)->calls;
      return false;
    }
  } probe;

  LiveCompositeOutputLease lease;
  CHECK_FALSE(try_acquire_live_output(&probe, kRevision, &AcquireProbe::Acquire, &lease));
  CHECK(probe.calls == 1U);
  CHECK_FALSE(lease);
}

struct LiveCommandFailure {
  unsigned reports{};
  cudaError_t first = cudaSuccess;

  void record(cudaError_t status) noexcept {
    if (!reports++)
      first = status;
  }

  gpu::CudaDeviceOwner owner() noexcept {
    return gpu::make_cuda_device_owner<LiveCommandFailure, &LiveCommandFailure::record>(this, 0);
  }
};

TEST_CASE("Retained Live allocations settle with an independent caller context",
          "[live][retirement][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  LiveCommandFailure failure;
  auto release = std::make_shared<LiveCudaReleaseStatus>(failure.owner());
  auto storage = std::make_unique<LiveRetainedCudaStorage>(0, release);
  auto& handles = storage->handles();
  MMLTK_REQUIRE_CUDA(cudaStreamCreateWithFlags(&handles.stream, cudaStreamNonBlocking));
  MMLTK_REQUIRE_CUDA(cudaEventCreateWithFlags(&handles.event, cudaEventDisableTiming));
  REQUIRE(handles.allocation.AllocateCandidate([](void*& p) { return cudaMalloc(&p, 64U); })
              .released());
  REQUIRE(handles.allocation.PromoteCandidate(cudaFree).released());
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(handles.stream));
  const bool isolated = GENERATE(false, true);
  std::optional<gpu::DeviceContext> caller;
  if (isolated)
    caller.emplace(0, gpu::cuda_image_copy_backend(), gpu::DeviceContextMode::Isolated);
  else
    REQUIRE(cuCtxSetCurrent(nullptr) == CUDA_SUCCESS);
  CUcontext previous{};
  REQUIRE(cuCtxGetCurrent(&previous) == CUDA_SUCCESS);
  release->detach();
  storage.reset();
  CUcontext current{};
  REQUIRE(cuCtxGetCurrent(&current) == CUDA_SUCCESS);
  CHECK(current == previous);
  CHECK(release->status() == cudaSuccess);
  CHECK(failure.reports == 0U);
  REQUIRE(cuCtxSetCurrent(nullptr) == CUDA_SUCCESS);
}

TEST_CASE("Live CUDA command reports its first failure through device entry and restoration",
          "[live][retirement]") {
  struct Device {
    cudaError_t entry = cudaSuccess;
    std::array<cudaError_t, 2> restore{cudaErrorContextIsDestroyed, cudaErrorContextIsDestroyed};
    unsigned queries{}, restores{};
  } device;

  cudaError_t operation = cudaSuccess;
  cudaError_t expected = cudaErrorContextIsDestroyed;
  bool worker_failed = true;
  SECTION("Entry loses its context") {
    device.entry = cudaErrorContextIsDestroyed;
  }
  SECTION("Both restoration attempts lose the context") {
  }
  SECTION("A successful retry reports the first restoration failure") {
    device.restore = {cudaErrorInvalidDevice, cudaSuccess};
    expected = cudaErrorInvalidDevice;
    worker_failed = false;
  }
  SECTION("A terminal retry preserves the first restoration failure") {
    device.restore[0] = cudaErrorInvalidDevice;
    expected = cudaErrorInvalidDevice;
  }
  SECTION("A failed release precedes context loss during restoration") {
    operation = expected = cudaErrorInvalidResourceHandle;
  }
  const gpu::CudaDeviceApi api{&device,
                               [](void* state, int* previous) noexcept {
                                 auto& selector = *static_cast<Device*>(state);
                                 ++selector.queries;
                                 *previous = 0;
                                 return selector.entry;
                               },
                               [](void* state, int) noexcept {
                                 auto& selector = *static_cast<Device*>(state);
                                 return selector.restores < selector.restore.size()
                                            ? selector.restore[selector.restores++]
                                            : cudaErrorUnknown;
                               }};
  StartupOwner worker;
  gpu::ResourceOwnerCommandAuthority commands{worker.Configuration().resource_worker};
  LiveCommandFailure failure;
  LivePhysicalCudaContext cuda(commands.binding(), failure.owner(), api);
  {
    auto scope = cuda.scope();
    REQUIRE(static_cast<bool>(scope) == (device.entry == cudaSuccess));
    if (scope) {
      {
        auto nested = cuda.scope();
        REQUIRE(nested);
      }
      CHECK(scope.Record(operation) == operation);
    }
  }
  CHECK(device.queries == 1U);
  CHECK(device.restores == (device.entry == cudaSuccess ? 2U : 0U));
  CHECK(failure.first == expected);
  CHECK(failure.reports == 1U);
  CHECK(worker.failed.load() == worker_failed);
}

TEST_CASE("Settled Live resources retain failed releases and detach their callbacks",
          "[live][retirement][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  MMLTK_REQUIRE_CUDA(cudaSetDevice(0));
  const auto operation = GENERATE(Operation::Event, Operation::Allocation, Operation::Stream);
  StartupOwner worker;
  gpu::ResourceOwnerCommandAuthority commands{worker.Configuration().resource_worker};
  LiveCommandFailure failure;
  LivePhysicalCudaContext cuda(commands.binding(), failure.owner(), gpu::cuda_runtime_device_api());
  std::optional<LiveReleaseFault> fault;
  std::optional<DelayedLiveCallback> delayed;
  std::weak_ptr<const void> backing;
  unsigned notifications{};
  const auto notify = [&] {
    ++notifications;
  };
  if (operation == Operation::Allocation) {
    ManualOverlayDocument document;
    LiveManualOverlayWorker manual(document, 1, 4, 4, 1, LiveManualOverlayUploadLimits{}, cuda);
    manual.start();
    publish_manual_mask(document, 4, 4, 100);
    REQUIRE(manual.render_pending());
    MMLTK_REQUIRE_CUDA(cudaDeviceSynchronize());
    static_cast<void>(manual.render_pending());
    OverlayView view;
    REQUIRE(manual.try_acquire(manual.latest(), &view));
    backing = view.custody;
    manual.release(view.slot);
    view = {};
    manual.set_ready_listener(notify);
    delayed.emplace(false);
    publish_manual_mask(document, 4, 4, 180);
    REQUIRE(manual.render_pending());
    REQUIRE(delayed->wait());
    fault.emplace(operation);
  } else {
    // Both owners receive the same real one-pixel input and event. Only the
    // slot's source lease keeps the view alive after the submitting call.
    auto input = single_pixel_input();
    backing = input;
    delayed.emplace(false);
    if (operation == Operation::Event) {
      LiveCompletedFramePublication publication;
      LiveCompositor compositor(nullptr, nullptr, publication, 1, 1, 1, cuda);
      compositor.set_completion_listener(notify);
      compositor.start();
      REQUIRE(compositor.process({std::move(input)}));
      REQUIRE(delayed->wait());
      fault.emplace(operation);
    } else {
      LiveRawFrameCache cache(1, cuda, notify);
      REQUIRE(cache.begin_raw_readback({{1, 1}, 3, std::move(input)}));
      REQUIRE(delayed->wait());
      fault.emplace(operation);
    }
  }
  REQUIRE(fault->identity());
  REQUIRE_FALSE(backing.expired());
  REQUIRE(delayed->synchronized);
  CHECK(failure.first == LiveReleaseFault::failure);
  CHECK(failure.reports == 1);
  CHECK(fault->calls(Operation::Stream) == 1);
  if (operation == Operation::Event) {
    CHECK(cudaEventQuery(static_cast<cudaEvent_t>(fault->identity())) == cudaSuccess);
    CHECK(fault->calls(Operation::Allocation) == 2);
  } else if (operation == Operation::Allocation) {
    cudaPointerAttributes attributes{};
    MMLTK_REQUIRE_CUDA(cudaPointerGetAttributes(&attributes, fault->identity()));
    CHECK(attributes.devicePointer == fault->identity());
    CHECK(fault->calls(Operation::Allocation) == 2);
    CHECK(fault->calls(Operation::Event) == 1);
  } else {
    CHECK(fault->identity() == delayed->stream);
    CHECK(cudaStreamQuery(delayed->stream) == cudaSuccess);
  }
  const auto before = notifications;
  delayed->callback(delayed->data);
  CHECK(notifications == before);
  CHECK(fault->attempts() == 1);
}

TEST_CASE("Each settled compositor slot attempts every independent CUDA release",
          "[live][retirement][cuda]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const auto operation = GENERATE(Operation::Event, Operation::Stream, Operation::Allocation);
  StartupOwner worker;
  gpu::ResourceOwnerCommandAuthority commands{worker.Configuration().resource_worker};
  LiveCommandFailure failure;
  LiveCompletedFramePublication publication;
  LivePhysicalCudaContext cuda(commands.binding(), failure.owner(), gpu::cuda_runtime_device_api());
  std::optional<LiveReleaseFault> fault;
  {
    LiveCompositor compositor(nullptr, nullptr, publication, 2, 1, 1, cuda);
    fault.emplace(operation);
  }
  CHECK(fault->attempts() == 1);
  CHECK(fault->calls(Operation::Event) == 2);
  CHECK(fault->calls(Operation::Stream) == 2);
  CHECK(fault->calls(Operation::Allocation) == 4);
  CHECK(failure.first == LiveReleaseFault::failure);
}

TEST_CASE("Live terminal custody consumes the local owner and retains its rejected handle") {
  gpu::TerminalCudaRetirementOwner retirement(1);
  auto custody = gpu::ReserveTerminalCudaLease(retirement);
  auto owner = std::make_shared<std::uintptr_t>(41);
  std::weak_ptr<std::uintptr_t> retained = owner;
  unsigned attempts{};
  std::uintptr_t attempted{};
  const auto failure = release_live_cuda_handle(*owner, [&](std::uintptr_t identity) {
    ++attempts;
    attempted = identity;
    return cudaErrorNotPermitted;
  });
  REQUIRE(failure == cudaErrorNotPermitted);
  std::move(custody).Install(gpu::TerminalCudaCustody::Share(std::move(owner)), failure);
  REQUIRE_FALSE(owner);
  REQUIRE_FALSE(custody);
  REQUIRE_FALSE(retained.expired());
  CHECK(*retained.lock() == 41U);
  CHECK(retirement.fact().first_failure == failure);
  CHECK(attempts == 1);
  CHECK(attempted == 41U);
}

struct DetectionEvidence {
  std::uint64_t begin{}, before{}, after{}, end{}, digest{};
  std::int64_t count{};
};

LiveAnalysisProviderFactory generated_detector(
    std::shared_ptr<DetectionEvidence> device, unsigned passes,
    std::function<void(std::shared_ptr<DetectionEvidence>)> captured = {}) {
  struct Graphs {
    cudaGraph_t forward{}, selection{};
    std::unique_ptr<gpu::PinnedHostBuffer> count = gpu::PinnedHostBuffer::ForCurrentDevice();
    std::shared_ptr<DetectionEvidence> evidence;

    ~Graphs() {
      if (selection)
        static_cast<void>(cudaGraphDestroy(selection));
      if (forward)
        static_cast<void>(cudaGraphDestroy(forward));
    }
  };

  std::shared_ptr input{test::allocate_cuda_test_object<std::array<float, 384 * 384 * 3>>()};
  if (device)
    MMLTK_REQUIRE_CUDA(cudaMemset(device.get(), 0, sizeof(*device)));
  return [device, input, passes, captured](auto stream, std::stop_token) {
    const auto lane = reinterpret_cast<cudaStream_t>(stream.native_handle);
    auto provider =
        std::make_shared<PlaneTestProvider>(stream.native_handle, PlaneInputs{.empty = true});
    provider->startup_primed = true;
    provider->binding = {.tensor = {input.get(), sizeof(*input), {4, {1, 3, 384, 384}}},
                         .stddev = {1, 1, 1}};
    provider->capture = [device, input, passes, captured, lane,
                         catalog = provider->catalog()](runtime::AnalysisAnnotationStorage output) {
      auto graphs = std::make_shared<Graphs>();
      const auto check = [](cudaError_t status,
                            const char* operation = "USB delayed detection graph") {
        gpu::ensure_cuda_ok(status, operation);
      };
      // Match the real provider's pinned scalar destination. A pageable D2H
      // readback can hold CUDA submission while the inference stream drains.
      graphs->count->ensure_bytes(sizeof(std::int64_t));
      auto* completed = std::construct_at(static_cast<std::int64_t*>(graphs->count->data()), 0);
      graphs->evidence =
          captured ? test::allocate_cuda_test_object<DetectionEvidence>(check) : device;
      const auto record = graphs->evidence;
      check(cudaMemset(record.get(), 0, sizeof(*record)));
      check(cudaStreamBeginCapture(lane, cudaStreamCaptureModeThreadLocal));
      check(detail::stamp_frame(&record->begin, lane));
      // Finite data-dependent forward work on the actual prepared tensor.
      // No polling, host release, USB event or transport dependency.
      for (unsigned pass = 0; pass < passes; ++pass)
        check(detail::fingerprint(input.get(), sizeof(*input), &record->digest, lane));
      check(cudaStreamEndCapture(lane, &graphs->forward));
      check(cudaStreamBeginCapture(lane, cudaStreamCaptureModeThreadLocal));
      check(cudaMemsetAsync(&record->count, 0, sizeof(record->count), lane));
      check(detail::stamp_frame(&record->end, lane));
      check(cudaStreamEndCapture(lane, &graphs->selection));
      output.class_catalog = catalog.catalog;
      output.class_domain = catalog.domain;
      output.masks_available = true;
      output.count.PublishPending(&record->count, completed, graphs, output.value_capacity);
      if (captured)
        captured(record);
      return runtime::CapturedAnalysis{reinterpret_cast<std::uintptr_t>(graphs->forward),
                                       reinterpret_cast<std::uintptr_t>(graphs->selection), graphs,
                                       std::move(output)};
    };
    return provider;
  };
}

TEST_CASE("Live settles a failed producer delivery across subscriber withdrawal",
          "[live][cuda][dma_capture][dma_fault]") {
  MMLTK_SKIP_IF_NO_CUDA();
  const bool withdraw = GENERATE(false, true);
  const test::ScopedEnvironmentVariable comparison("MMLTK_LIVE_DISPATCH_COMPARISON", "Device");
  StartupOwner owner;
  auto config = owner.AnalyzerConfiguration();
  auto producer = std::make_shared<test::ScopedTestStream>(0);
  std::shared_ptr admission{
    test::allocate_zeroed_cuda_test_object<detail::DeviceFrameAdmission>(producer->get())};
  auto release = std::make_shared<LiveCudaReleaseStatus>(gpu::CudaDeviceOwner{0});
  test::TestNotification changed;
  LiveAnalyzerWorker worker(config, changed.sink(), {0});
  worker.replace(
      single_model(generated_detector(test::allocate_cuda_test_object<DetectionEvidence>(), 1)),
      release);
  std::future<void> withdrawing;
  std::weak_ptr<const DeviceFrameView> delivered;
  bool concurrent{};
  std::size_t bytes{};
  // Setup and rearming can overlap the next arrival. Only an offer to an
  // armed subscriber uploads on this producer thread. Await each host result.
  for (std::uint64_t ordinal = 1; !bytes && ordinal <= 16; ++ordinal) {
    auto frame = single_pixel_input(producer, ordinal, std::array<std::uint8_t, 3>{1, 2, 3},
                                    {1, ordinal, 1, 1}, admission);
    delivered = frame;
    worker.arrived(frame->arrival);
    {
      const test::ScopedTestCleanup clear([] { refuse_publication = {}; });
      refuse_publication = [&](std::size_t size) {
        bytes = size;
        if (withdraw) {
          withdrawing = test::launch_async([&] {
            worker.cancel();
            worker.reset_input();
          });
          // reset_input released the rolling latest. The offer and the checked-out
          // delivery must both still retain this generation until submission ends.
          concurrent =
              withdrawing.wait_for(10s) == std::future_status::ready && delivered.use_count() >= 2;
        }
      };
      worker.offer(std::move(frame));
    }
    if (bytes)
      break;
    REQUIRE(changed.Wait(
        [&] {
          const auto product = worker.latest_completed();
          return (product.source() && product.source()->frame.sequence == ordinal) ||
                 worker.state().phase == LiveModelPhase::Failed;
        },
        10s));
    const auto state = worker.state();
    INFO(state.error);
    INFO(state.dispatch.reason);
    REQUIRE(state.phase == LiveModelPhase::Ready);
    REQUIRE(state.dispatch.device_eligible);
  }
  REQUIRE(bytes == sizeof(detail::DeviceFrameContinuation) -
                       offsetof(detail::DeviceFrameContinuation, publication));
  if (withdraw) {
    test::await_test_future(withdrawing, "withdraw during producer delivery");
    CHECK(concurrent);
  } else {
    REQUIRE(changed.Wait([&] { return worker.state().phase == LiveModelPhase::Failed; }, 10s));
    CHECK(worker.state().error ==
          gpu::CudaError(cudaErrorInvalidValue, "grant producer generation").what());
  }
  worker.stop();
  CHECK(delivered.expired());
  CHECK(release->status() == cudaSuccess);
}
}  // namespace

namespace test_support {
void verify_generated_usb_overlap(capture::CaptureSession& camera,
                                  capture::CaptureSessionIdentity identity, int ordinal,
                                  const std::function<void()>& receive,
                                  const std::function<std::array<std::uint64_t, 3>()>& counters) {
  const test::ScopedEnvironmentVariable comparison("MMLTK_LIVE_DISPATCH_COMPARISON", "Device");
  StartupOwner owner;
  auto config = owner.AnalyzerConfiguration();
  config.capture.cuda_device_index = ordinal;
  config.capture.execution =
      gpu::resolve_device_execution(ordinal, common::system::NumaTopology::Capture());
  auto device_api = config.device_api;
  config.device_api = {
    &device_api,
    [](void* context, int* device) noexcept {
      const auto& api = *static_cast<gpu::CudaDeviceApi*>(context);
      return observed_ingress_cuda("get_device", [&] { return api.get(api.context, device); });
    },
    [](void* context, int device) noexcept {
      const auto& api = *static_cast<gpu::CudaDeviceApi*>(context);
      return observed_ingress_cuda("set_device", [&] { return api.set(api.context, device); });
    }};
  std::atomic<cudaError_t> physical{cudaSuccess};
  const auto physical_device = observed_cuda_device(physical, ordinal);
  auto release = std::make_shared<LiveCudaReleaseStatus>(physical_device);
  gpu::ResourceOwnerCommandAuthority commands(config.resource_worker);
  LivePhysicalCudaContext cuda(commands.binding(), physical_device, config.device_api, release);
  const auto format = camera.snapshot_format();
  const VisualExtent extent{format.width, format.height};
  const VisualRegion full{0, 0, extent.width, extent.height};
  const LiveOutputGeometry geometry{extent,
                                    {LiveSource::VideoDevice,
                                     {identity.session, identity.generation},
                                     extent,
                                     full,
                                     false,
                                     {full}}};
  test::TestNotification changed;
  const auto wake = changed.sink();
  LiveVideoIngress::CameraTransfers transfers(camera, cuda, 3, extent, wake);
  LiveVideoIngress ingress(&transfers, extent, 4, cuda, nullptr);
  ingress.start();
  bool witnessing{};
  unsigned observations{};
  const auto observed = [&](const char* phase, auto operation) {
    const auto before = std::chrono::steady_clock::now();
    operation();
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - before)
                             .count();
    if (witnessing &&
        (elapsed > 100000 ||
         (std::string_view(phase) != "receive" && std::string_view(phase) != "ingest")) &&
        observations++ < 24)
      std::cout << nlohmann::json{{"event", "test.usb_vram.overlap_phase"},
                                  {"phase", phase},
                                  {"host_ns", elapsed},
                                  {"counters", counters()}}
                       .dump()
                << '\n';
  };
  auto next = [&] {
    const auto end = std::chrono::steady_clock::now() + 10s;
    do {
      observed("receive", receive);
      bool ingested{};
      observed("ingest", [&] {
        observe_ingress_cuda = witnessing;
        const test::ScopedTestCleanup reset([] { observe_ingress_cuda = false; });
        ingested = ingress.ingest_camera(geometry);
      });
      if (!ingested)
        continue;
      observed("complete", [&] { ingress.complete_camera(true); });
      DeviceFrameLease image;
      observed("retain", [&] { image = LiveRawFrameCache::retain(ingress.take_latest()); });
      if (image)
        return image;
    } while (std::chrono::steady_clock::now() < end);
    throw std::runtime_error("Missing completed Live USB publication");
  };
  // Each retained output execution has its own timestamps. Preparing the
  // following output replays its graphs and must not overwrite this witness.
  std::atomic<std::shared_ptr<DetectionEvidence>> captured;
  test::ScopedTestStream timing(ordinal);
  LiveAnalyzerWorker worker(config, wake, physical_device);
  worker.configure_regions(std::span{&full, 1}, full);
  worker.replace(single_model(generated_detector(
                     {}, 384, [&](auto record) { captured.store(std::move(record)); })),
                 release);
  auto publish = [&](const DeviceFrameLease& image) {
    worker.arrived(image->arrival);
    worker.offer(image);
  };
  auto wait = [&](LiveFrameId frame) {
    REQUIRE(changed.Wait(
        [&] {
          const auto product = worker.latest_completed();
          return (product.source() && product.source()->frame == frame) ||
                 worker.state().phase == LiveModelPhase::Failed;
        },
        60s));
    const auto status = worker.state();
    INFO(status.error);
    REQUIRE(status.phase == LiveModelPhase::Ready);
    return status.dispatch;
  };
  auto warm = next();
  publish(warm);
  const auto dispatch = wait(warm->frame);
  if (!dispatch.device_eligible) {
    REQUIRE(dispatch.qualification == LiveQualification::Unsupported);
    REQUIRE_FALSE(dispatch.reason.empty());
    WARN("Generated USB overlap unavailable on this route. " << dispatch.reason);
    return;
  }
  warm.reset();
  DeviceFrameLease target;
  const auto deadline = std::chrono::steady_clock::now() + 60s;
  do {
    auto image = next();
    REQUIRE(image->publication);
    detail::DeviceFrameGeneration ready;
    MMLTK_REQUIRE_CUDA(
        cudaMemcpy(&ready, image->publication, sizeof(ready), cudaMemcpyDeviceToHost));
    if (ready.ticket)
      target = std::move(image);
  } while (!target && std::chrono::steady_clock::now() < deadline);
  REQUIRE(target);
  const auto device = captured.load();
  REQUIRE(device);
  const auto id = target->frame;
  const auto frame_ordinal = target->arrival.ordinal;
  witnessing = true;
  observed("offer", [&] { publish(target); });
  observed("drop_offer", [&] { target.reset(); });
  // Drain credits that could already have been ready before publication.
  const auto advance = [&](std::uint64_t initial) {
    const auto limit = std::chrono::steady_clock::now() + 10s;
    do {
      auto later = next();
      if (counters()[0] >= initial + 2)
        return later;
    } while (std::chrono::steady_clock::now() < limit);
    throw std::runtime_error("USB transport stopped advancing during generated detection");
  };
  auto later = advance(counters()[0]);
  observed("stamp_before", [&] {
    REQUIRE(detail::stamp_frame(&device->before, timing.get()) == cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(timing.get()));
  });
  const auto before = counters();
  later.reset();
  later = advance(before[0]);
  observed("stamp_after", [&] {
    REQUIRE(detail::stamp_frame(&device->after, timing.get()) == cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(timing.get()));
  });
  REQUIRE(later->valid());
  CHECK(later->arrival.ordinal > frame_ordinal);
  const auto after = counters();
  for (unsigned i = 0; i < before.size(); ++i)
    CHECK(after[i] > before[i]);
  REQUIRE(wait(id).device_launched);
  DetectionEvidence times;
  MMLTK_REQUIRE_CUDA(cudaMemcpy(&times, device.get(), sizeof(times), cudaMemcpyDeviceToHost));
  CAPTURE(times.begin, times.before, times.after, times.end);
  CHECK(times.begin < times.before);
  CHECK(times.before < times.after);
  CHECK(times.after < times.end);
  worker.stop();
  ingress.settle();
  CHECK(release->status() == cudaSuccess);
  CHECK(physical.load() == cudaSuccess);
}
}  // namespace test_support
}  // namespace mmltk::backend::media::live

namespace {
namespace camera = mmltk::backend::media::capture;

struct UsbPayloadFixture {
  using Pool = camera::capture_internal::CaptureSlotPool;
  Pool pool;
  std::mutex filled_mutex;
  std::atomic<bool> shutdown{};
  camera::ArrivalRateLimit rate_limit;
  std::vector<camera::SourceArrival> observations;
  camera::SourceArrivalListener arrival = [this](camera::SourceArrival value) {
    observations.push_back(value);
  };
  camera::UsbCaptureFrames<UsbPayloadFixture> pipeline{*this,    pool,       filled_mutex,
                                                       shutdown, rate_limit, arrival};
  std::array<std::array<std::uint8_t, 9>, 4> output{};
  std::vector<Pool::Publication> publications;
  camera::capture_internal::CaptureCounters counters;
  camera::capture_internal::CaptureCounters::UsbDrain drain{counters};
  unsigned notifications{};
  std::array<std::vector<std::uint8_t>, USB_CAPTURE_DEPTH> source;
  std::vector<std::pair<unsigned, std::size_t>> offsets;

  struct Lane {
    UsbPayloadFixture* owner;
    unsigned index{};
    bool ready{};
    usb_writer* queue{};
  };

  std::array<Lane, 3> lanes{};
  std::function<void(unsigned, unsigned, const usb_pixel_work&)> submit =
      [this](unsigned, unsigned, const usb_pixel_work& work) {
        usb_writer_stage(output[work.slot].data(), &work);
      };
  std::function<int(unsigned, unsigned)> query = [this](unsigned lane, unsigned) {
    return lanes[lane].ready ? 0 : EAGAIN;
  };
  std::function<const std::uint8_t*(unsigned)> frame_pixels = [this](unsigned slot) {
    return output[slot].data();
  };
  usb_frame_clock clock{};
  unsigned begins{}, ends{}, drops{}, writes{}, discarded{};
  bool sample = true;
  bool valid{}, channels{};
  usb_frame_decoder* decoder{};

  explicit UsbPayloadFixture(bool partition, std::size_t payload = 64, unsigned slots = 1)
      : channels(partition) {
    pipeline.configure(slots, 3, 3, partition);
    pool.configure(slots, {{1, 1},
                           {9, 3, V4L2_PIX_FMT_BGR24},
                           {.width = 1, .height = 3},
                           channels ? camera::CaptureTransport::UsbDmaChannels
                                    : camera::CaptureTransport::UsbDmaRows});
    for (unsigned i = 0; i < lanes.size(); ++i) {
      auto& lane = lanes[i];
      lane.owner = this;
      lane.index = i;
      lane.queue = usb_writer_create({&lane,
                                      [](void* ctx, unsigned entry, const usb_pixel_work* work) {
                                        auto& active_lane = *static_cast<Lane*>(ctx);
                                        active_lane.owner->submit(active_lane.index, entry, *work);
                                        ++active_lane.owner->writes;
                                        return 0;
                                      },
                                      [](void* ctx, unsigned entry) {
                                        auto& active_lane = *static_cast<Lane*>(ctx);
                                        return active_lane.owner->query(active_lane.index, entry);
                                      },
                                      [](void* ctx, const usb_pixel_work* work) {
                                        static_cast<Lane*>(ctx)->owner->pipeline.release(*work);
                                      }});
      REQUIRE(lane.queue);
      pipeline.writer(i, lane.queue);
    }
    decoder = usb_frame_decoder_create(9, payload, pipeline.sink());
    REQUIRE(decoder);
  }

  bool acquire(unsigned) {
    ++begins;
    return true;
  }

  bool sampled(unsigned) const { return sample; }

  void offered(unsigned, unsigned request, std::size_t offset, std::size_t) {
    offsets.emplace_back(request, offset);
  }

  std::uint64_t reaped(std::size_t, unsigned, bool, bool) { return 0; }

  void delivered(std::uint64_t) {}

  void frame_ended(std::optional<unsigned>, bool eligible, bool complete, bool admitted,
                   const usb_frame_clock& c) {
    clock = c;
    valid = complete;
    ++ends;
    if (!eligible || !admitted)
      ++drops;
  }

  void writers_settled(unsigned, bool complete) {
    if (!complete)
      ++discarded;
  }

  void published(Pool::Publication outcome) {
    drain.account(outcome, pool.layout().transport);
    publications.push_back(outcome);
  }

  camera::FilledCaptureSlotLease take() {
    camera::FilledCaptureSlotLease lease;
    pool.take(lease);
    return lease;
  }

  void give_back(camera::FilledCaptureSlotLease& lease) {
    pool.finish_read(pool[lease.slot()]);
    camera::FilledCaptureSlotLeaseAuthority::Consume(lease);
  }

  void step() {
    for (auto& lane : lanes)
      REQUIRE(usb_writer_step(lane.queue) == 0);
    pipeline.publish_ready();
    drain.finish([&] { ++notifications; });
  }

  void settle() {
    for (auto& lane : lanes)
      lane.ready = true;
    step();
    step();
  }

  ~UsbPayloadFixture() {
    usb_frame_decoder_destroy(decoder);
    for (auto& lane : lanes)
      usb_writer_destroy(lane.queue);
  }

  void receive(unsigned request, std::initializer_list<std::uint8_t> data, bool shortened = false) {
    REQUIRE_FALSE(pipeline.reading(request));
    source[request] = data;
    usb_frame_decoder_feed(decoder, request, source[request].data(), data.size(),
                           data.size() + shortened);
    step();
  }
};

TEST_CASE(
    "UVC completion dispatches fragments while later requests and physical writer reads remain "
    "outstanding",
    "[live][capture][usb]") {
  UsbPayloadFixture f(GENERATE(false, true));
  f.receive(0, {12, UVC_STREAM_PTS | UVC_STREAM_SCR | UVC_STREAM_EOF, 0xff});
  CHECK(f.begins == 0);
  f.receive(1, {0xff, 0xff, 0xff, 0xfe, 0xff, 0xff, 0xff, 0xff, 7, 11, 12, 13, 14});
  CHECK(f.offsets == (std::vector<std::pair<unsigned, std::size_t>>{{1, 0}}));
  CHECK(f.output[0][3] == 14);
  CHECK(f.ends == 0);
  CHECK_FALSE(f.take().valid());
  f.receive(2, {15, 16, 17, 18, 19}, true);
  REQUIRE(f.ends == 1);
  CHECK(f.valid);
  CHECK_FALSE(f.take().valid());
  CHECK(f.clock.has_pts);
  CHECK(f.clock.pts == 0xffffffffu);
  CHECK(f.clock.has_scr);
  CHECK(f.clock.source_clock == 0xfffffffeu);
  CHECK(f.clock.sof == 2047);
  CHECK(f.offsets.back() == std::pair<unsigned, std::size_t>{2, 4});
  f.receive(3, {2, UVC_STREAM_FID | UVC_STREAM_EOF, 1, 2, 3, 4, 5, 6, 7, 8, 9}, true);
  CHECK(f.drops == 1);
  CHECK(f.output[0].front() == 11);
  REQUIRE(f.observations.size() == 2);
  CHECK(f.observations.back().ordinal == 2);
  f.settle();
  auto lease = f.take();
  REQUIRE(lease.valid());
  CHECK(std::ranges::equal(std::span(lease.data(), lease.bytes()),
                           std::array{11, 12, 13, 14, 15, 16, 17, 18, 19}));
  f.give_back(lease);
}

TEST_CASE("USB publication follows usable source order across delayed writer settlement",
          "[live][capture][usb]") {
  UsbPayloadFixture f(false, 64, 2);
  f.sample = GENERATE(false, true);
  const bool listen = GENERATE(false, true);
  if (!listen)
    f.arrival = {};
  const auto receive = [&](unsigned request, std::uint8_t first, unsigned fid) {
    f.receive(request,
              {8, static_cast<std::uint8_t>(UVC_STREAM_EOF | UVC_STREAM_SCR | fid), 93, 0, 0, 0, 17,
               0, first, 2, 3, 4, 5, 6, 7, 8, 9},
              true);
  };
  receive(0, 11, 0);
  f.settle();
  auto held = f.take();
  REQUIRE(held.valid());
  CHECK(held.slot() == 0);
  for (auto& lane : f.lanes)
    lane.ready = false;
  receive(1, 21, UVC_STREAM_FID);  // Slot one is still being read by the writers.
  REQUIRE(f.pipeline.reading(1));
  receive(2, 25, 0);  // Usable EOF with neither slot available.
  REQUIRE(f.drops == 1);
  f.give_back(held);
  receive(3, 31, UVC_STREAM_FID);  // Slot zero settles in the same drain and is examined first.
  CHECK_FALSE(f.take().valid());
  const auto before = f.counters.SnapshotCounters();
  const auto notifications = f.notifications;
  REQUIRE(before.filled_frames_published == 1);
  REQUIRE(notifications == 1);
  for (auto& lane : f.lanes)
    lane.ready = true;
  f.step();
  const auto after = f.counters.SnapshotCounters();
  CHECK(after.filled_frames_published == before.filled_frames_published + 1);
  CHECK(after.replaced_filled_frames == before.replaced_filled_frames + 1);
  CHECK(after.frames_dropped == before.frames_dropped + 1);
  CHECK(after.active_occupancy_drops == before.active_occupancy_drops);
  CHECK(f.notifications == notifications + 1);
  f.step();  // An empty drain must not repeat the wake.
  CHECK(f.notifications == notifications + 1);
  auto newest = f.take();
  REQUIRE(newest.valid());
  CHECK(std::ranges::equal(std::span(newest.data(), newest.bytes()),
                           std::array{31, 2, 3, 4, 5, 6, 7, 8, 9}));
  CHECK(newest.slot() == 0);
  CHECK(newest.arrival().session == 1);
  CHECK(newest.arrival().ordinal == 4);
  CHECK(newest.arrival().monotonic_ns > 0);
  CHECK(f.clock.has_scr == f.sample);
  if (f.sample) {
    CHECK(f.clock.source_clock == 93);
    CHECK(f.clock.sof == 17);
  }
  CHECK(newest.sequence() == 2);
  using enum UsbPayloadFixture::Pool::Publication;
  CHECK(f.publications == std::vector{Accepted, Accepted, Stale});
  CHECK_FALSE(f.take().valid());
  if (listen) {
    REQUIRE(f.observations.size() == 4);
    for (std::size_t i = 0; i < f.observations.size(); ++i) {
      CHECK(f.observations[i].session == 1);
      CHECK(f.observations[i].ordinal == i + 1);
      CHECK(f.observations[i].monotonic_ns > 0);
    }
    CHECK(f.observations.back() == newest.arrival());
  } else
    CHECK(f.observations.empty());
  f.give_back(newest);
}

TEST_CASE("UVC rejects damaged payloads and retains unfinished range custody through retirement",
          "[live][capture][usb]") {
  UsbPayloadFixture f(false);
  f.sample = GENERATE(false, true);
  f.receive(0, {2, 0, 1, 2, 3, 4}, true);
  REQUIRE(f.writes > 0);
  SECTION("late payload error") {
    f.receive(1, {2, UVC_STREAM_ERR | UVC_STREAM_EOF, 5, 6, 7, 8, 9}, true);
  }
  SECTION("truncated image") {
    f.receive(1, {2, UVC_STREAM_EOF, 5, 6}, true);
  }
  SECTION("oversized image") {
    f.receive(1, {2, UVC_STREAM_EOF, 5, 6, 7, 8, 9, 10}, true);
  }
  SECTION("missing EOF at FID transition") {
    f.receive(1, {2, UVC_STREAM_FID, 50}, true);
  }
  SECTION("truncated PTS then boundary") {
    f.receive(1, {3, UVC_STREAM_PTS, 0}, true);
    f.receive(2, {2, UVC_STREAM_FID}, true);
  }
  SECTION("truncated header followed by ZLP") {
    f.receive(1, {12, UVC_STREAM_SCR});
    f.receive(2, {}, true);
    f.receive(3, {2, UVC_STREAM_FID}, true);
  }
  CHECK_FALSE(f.valid);
  CHECK(f.pipeline.reading(0));
  CHECK_FALSE(f.take().valid());
  f.settle();
  CHECK_FALSE(f.pipeline.reading(0));
  CHECK(f.discarded == 1);
  CHECK_FALSE(f.take().valid());
}

TEST_CASE("UVC bulk payload boundaries may fall inside a request or at a zero-length completion",
          "[live][capture][usb]") {
  UsbPayloadFixture f(false, 7);
  f.sample = GENERATE(false, true);
  const bool timestamps = GENERATE(false, true);
  if (timestamps) {
    f.receive(0, {6, UVC_STREAM_PTS, 1, 0, 0, 0, 1, 6, UVC_STREAM_PTS, 2, 0, 0, 0, 2});
    f.receive(1, {6, UVC_STREAM_PTS, 3, 0, 0, 0, 3, 6, UVC_STREAM_PTS, 4, 0, 0, 0, 4});
    f.receive(2, {6, UVC_STREAM_PTS, 5, 0, 0, 0, 5, 6, UVC_STREAM_PTS, 6, 0, 0, 0, 6});
    f.receive(3, {6, UVC_STREAM_PTS, 7, 0, 0, 0, 7, 6, UVC_STREAM_PTS, 8, 0, 0, 0, 8});
    f.receive(4, {6, UVC_STREAM_PTS | UVC_STREAM_EOF, 9, 0, 0, 0, 9});
  } else {
    f.receive(0, {2, 0, 1, 2, 3, 4, 5, 2, UVC_STREAM_EOF, 6});
    f.receive(1, {7, 8, 9});
  }
  if (!timestamps) {
    REQUIRE(f.ends == 0);
    f.receive(2, {}, true);
  }
  REQUIRE(f.valid);
  CHECK(f.clock.has_pts == (timestamps && f.sample));
  if (timestamps && f.sample)
    CHECK(f.clock.pts == 9);
  f.settle();
  auto prior = f.take();
  REQUIRE(prior.valid());
  f.give_back(prior);
  f.receive(3, {2, UVC_STREAM_FID, 9, 8, 7, 6, 5, 2, UVC_STREAM_FID | UVC_STREAM_EOF, 4, 3, 2, 1},
            true);
  REQUIRE(f.valid);
  f.settle();
  auto next = f.take();
  REQUIRE(next.valid());
  CHECK(std::ranges::equal(std::span(next.data(), next.bytes()),
                           std::array{9, 8, 7, 6, 5, 4, 3, 2, 1}));
  f.give_back(next);
}

TEST_CASE(
    "Bounded USB writers coalesce adjacent completed reads and release only after the physical "
    "event",
    "[live][capture][usb]") {
  struct Device {
    unsigned submissions{}, releases{};
    std::size_t bytes{};
    bool ready{};
  } device;

  std::unique_ptr<usb_writer, decltype(&usb_writer_destroy)> writer(
      usb_writer_create(
          {&device,
           [](void* p, unsigned, const usb_pixel_work* job) {
             auto& d = *static_cast<Device*>(p);
             ++d.submissions;
             d.bytes += job->count;
             return 0;
           },
           [](void* p, unsigned) { return static_cast<Device*>(p)->ready ? 0 : EAGAIN; },
           [](void* p, const usb_pixel_work*) { ++static_cast<Device*>(p)->releases; }}),
      usb_writer_destroy);
  REQUIRE(writer);
  std::array<std::uint8_t, USB_WRITER_CAPACITY> data{};
  for (unsigned i = 0; i < data.size(); ++i) {
    const usb_pixel_work work{data.data() + i, i, 1, 1, i, 0};
    REQUIRE(usb_writer_offer(writer.get(), &work));
  }
  const usb_pixel_work excess{data.data(), 0, 1, 1, 0, 0};
  CHECK_FALSE(usb_writer_offer(writer.get(), &excess));
  REQUIRE(usb_writer_step(writer.get()) == 0);
  REQUIRE(usb_writer_step(writer.get()) == 0);
  CHECK(device.submissions == 1);
  CHECK(device.bytes == data.size());
  CHECK(device.releases == 0);
  CHECK_FALSE(usb_writer_idle(writer.get()));
  device.ready = true;
  REQUIRE(usb_writer_step(writer.get()) == 0);
  CHECK(device.releases == data.size());
  CHECK(usb_writer_idle(writer.get()));
}
}  // namespace

namespace {
struct UsbKernelFixture {
  std::vector<usbdevfs_urb*> pending, done;
  std::array<std::uint8_t, 48> control{};
  unsigned reject_submit = std::numeric_limits<unsigned>::max(), control_calls{}, reject_control{},
           discards{}, halts{}, releases{};
  unsigned stopped_endpoint{};
  std::vector<unsigned> released_interfaces;
  int stream_release_error{};
  int error = EBUSY;
  bool unplugged{}, wrong_commit{}, streaming{};

  usb_file file() {
    return {-1, this, [](void* ctx, int, unsigned long op, void* arg) {
              return static_cast<UsbKernelFixture*>(ctx)->call(op, arg);
            }};
  }

  int fail(int code) {
    errno = code;
    return -1;
  }

  int call(unsigned long op, void* arg) {
    if (unplugged)
      return fail(ENODEV);
    if (op == USBDEVFS_CONTROL) {
      auto& ctrl = *static_cast<usbdevfs_ctrltransfer*>(arg);
      if (++control_calls == reject_control)
        return fail(error);
      auto* data = static_cast<std::uint8_t*>(ctrl.data);
      if (ctrl.bRequest == USB_REQ_GET_INTERFACE)
        data[0] = 0;
      else if (ctrl.bRequest == UVC_SET_CUR) {
        std::copy_n(data, ctrl.wLength, control.begin());
        if (ctrl.wValue == (UVC_VS_COMMIT_CONTROL << 8))
          streaming = true;
      } else {
        std::copy_n(control.begin(), ctrl.wLength, data);
        data[18] = 9;
        data[22] = 64;
        if (wrong_commit && ctrl.wValue == (UVC_VS_COMMIT_CONTROL << 8))
          ++data[3];
      }
      return ctrl.wLength;
    }
    if (op == USBDEVFS_SETINTERFACE) {
      streaming = false;
      return 0;
    }
    auto* urb = static_cast<usbdevfs_urb*>(arg);
    if (op == USBDEVFS_SUBMITURB) {
      if (pending.size() == reject_submit)
        return fail(error);
      pending.push_back(urb);
      return 0;
    }
    if (op == USBDEVFS_DISCARDURB) {
      auto i = std::ranges::find(pending, urb);
      if (i == pending.end())
        return fail(EINVAL);
      urb->actual_length = 0;
      urb->status = -ECONNRESET;
      done.push_back(urb);
      pending.erase(i);
      ++discards;
      return 0;
    }
    if (op == USBDEVFS_REAPURBNDELAY) {
      if (done.empty())
        return fail(EAGAIN);
      *static_cast<usbdevfs_urb**>(arg) = done.front();
      done.erase(done.begin());
      return 0;
    }
    if (op == USBDEVFS_CLEAR_HALT) {
      stopped_endpoint = *static_cast<unsigned*>(arg);
      ++halts;
      return 0;
    }
    if (op == USBDEVFS_RELEASEINTERFACE) {
      const auto number = *static_cast<unsigned*>(arg);
      released_interfaces.push_back(number);
      if (number == 7 && stream_release_error)
        return fail(stream_release_error);
      if (number == 7)
        pending.clear();
      ++releases;
      return 0;
    }
    return fail(ENOTTY);
  }

  void complete(unsigned index, int status, std::initializer_list<std::uint8_t> bytes) {
    auto i = pending.begin() + index;
    auto* urb = *i;
    pending.erase(i);
    urb->status = status;
    urb->actual_length = static_cast<int>(bytes.size());
    std::ranges::copy(bytes, static_cast<std::uint8_t*>(urb->buffer));
    done.push_back(urb);
  }
};

TEST_CASE(
    "Direct USB cadence combines link and enumerated limits before requesting a supported interval",
    "[live][capture][usb]") {
  using camera::SourceRate;
  const SourceRate broadcast{30000, 1001};
  CHECK(camera::usb_video_ticks(broadcast) == 333667);
  CHECK(camera::usb_video_ticks({120, 1}) == 83333);
  CHECK(camera::usb_video_ticks(camera::usb_video_rate(UINT32_MAX)) == UINT32_MAX);
  CHECK(camera::usb_video_rate(0) == SourceRate{});
  usb_video_mode mode{};
  mode.interval_count = 4;
  std::ranges::copy(std::array{500000U, 83333U, 333667U, 333333U}, mode.intervals);
  mode.minimum_interval = 230400;
  const auto request = [&](SourceRate maximum, SourceRate cap = {}) {
    auto selected = mode;
    return camera::usb_video_request(selected, maximum, cap);
  };
  CHECK(request({}) == SourceRate::from(10000000, 333333));
  CHECK(request({120, 1}, broadcast) == SourceRate::from(10000000, 333667));
  CHECK(request({120, 1}, {25, 1}) == request({}));
  CHECK(request({25, 1}, broadcast) == SourceRate::from(20, 1));
  CHECK(request({10, 1}) == SourceRate{});
  for (const SourceRate invalid :
       {SourceRate{0, 0}, SourceRate{1, 0}, SourceRate{1, UINT32_MAX}, SourceRate{UINT32_MAX, 1}}) {
    CHECK(camera::usb_video_ticks(invalid) == 0);
    CHECK(request(invalid) == SourceRate{});
    CHECK(request({}, invalid) == request({}));
  }
  mode.interval_count = 0;
  std::ranges::copy(std::array{100000U, 600000U, 100000U}, mode.intervals);
  CHECK(request({}) == SourceRate::from(100, 3));
  CHECK(request({30, 1}) == SourceRate::from(25, 1));
  CHECK(request({30, 1}, {20, 1}) == SourceRate::from(20, 1));
  CHECK(request({30, 1}, broadcast) == SourceRate::from(25, 1));
  CHECK(request({15, 1}) == SourceRate{});
  REQUIRE(camera::usb_video_request(mode, {30, 1}, {20, 1}) == SourceRate::from(20, 1));
  CHECK(mode.minimum_interval == 333333);
  CHECK(usb_video_interval(&mode, 0, 1) == 400000);
  CHECK(usb_video_interval(&mode, 100, 3) == 400000);
}

TEST_CASE(
    "Direct capture reuses exactly settled requests across live cadence changes and retained "
    "output leases",
    "[live][capture][usb]") {
  UsbPayloadFixture f(GENERATE(false, true), 64, 4);
  UsbKernelFixture kernel;
  usb_video_mode mode{.width = 1,
                      .height = 3,
                      .fourcc = V4L2_PIX_FMT_BGR24,
                      .interval = 1000000,
                      .frame_bytes = 9,
                      .payload_bytes = 64,
                      .version = 0x110,
                      .max_packet = 1024,
                      .control = 0,
                      .stream = 7,
                      .endpoint = 0x86,
                      .format_index = 3,
                      .frame_index = 1,
                      .input_status_unit = 0,
                      .interval_count = 3,
                      .intervals = {1000000, 500000, 250000},
                      .minimum_interval = 0};
  auto limited = mode;
  limited.minimum_interval = 500000;
  CHECK(usb_video_interval(&limited, 0, 1) == 500000);
  CHECK(usb_video_interval(&limited, 99, 1) == 500000);
  CHECK(usb_video_interval(&limited, 10, 1) == 1000000);
  CHECK(usb_video_interval(&limited, 7, 1) == 500000);
  REQUIRE(usb_video_commit(kernel.file(), &mode) == 0);
  usb_capture* ring = nullptr;
  REQUIRE(usb_capture_create(kernel.file(), &mode, f.pipeline.sink(), &ring) == 0);
  const test::ScopedTestCleanup cleanup{[&] {
    usb_capture_cancel(ring);
    usb_capture_destroy(ring);
  }};
  REQUIRE(usb_capture_start(ring, mode.payload_bytes) == 0);
  auto drain = [&] {
    REQUIRE(f.pipeline.drain(ring) == 0);
    f.step();
  };
  auto* first = kernel.pending.front();
  kernel.complete(0, 0, {2, 0, 1, 2, 3, 4});
  drain();
  CHECK(f.writes > 0);
  CHECK_FALSE(f.take().valid());
  CHECK_FALSE(std::ranges::contains(kernel.pending, first));
  f.lanes[2].ready = true;
  drain();
  CHECK_FALSE(std::ranges::contains(kernel.pending, first));
  kernel.complete(0, 0, {2, UVC_STREAM_EOF, 5, 6, 7, 8, 9});
  drain();
  CHECK_FALSE(f.take().valid());
  f.settle();
  drain();
  CHECK(std::ranges::contains(kernel.pending, first));
  auto held = f.take();
  REQUIRE(held.valid());
  CHECK(held.arrival().ordinal == 1);
  auto change = [&](unsigned n, unsigned d) {
    return f.pipeline.change_rate(ring, kernel.file(), mode, n, d, [&] {
      f.step();
      return true;
    });
  };
  kernel.complete(0, 0, {2, UVC_STREAM_FID, 80, 81});
  drain();
  REQUIRE(change(20, 1) == 0);
  CHECK(mode.interval == 500000);
  CHECK(f.discarded == 1);
  const auto controls = kernel.control_calls;
  REQUIRE(change(40, 2) == 0);
  CHECK(kernel.control_calls == controls);
  REQUIRE(change(7, 1) == 0);
  CHECK(mode.interval == 250000);
  REQUIRE(change(10, 1) == 0);
  CHECK(mode.interval == 1000000);
  REQUIRE(change(0, 1) == 0);
  CHECK(mode.interval == 250000);
  auto complete = [&](unsigned fid, std::uint8_t first_byte) {
    kernel.complete(
        0, 0,
        {2, static_cast<std::uint8_t>(fid | UVC_STREAM_EOF), first_byte, 2, 3, 4, 5, 6, 7, 8, 9});
    drain();
    f.settle();
    drain();
  };
  complete(0, 31);
  complete(UVC_STREAM_FID, 51);
  auto latest = f.take();
  REQUIRE(latest.valid());
  CHECK(latest.data()[0] == 51);
  CHECK(latest.slot() != held.slot());
  CHECK(std::ranges::equal(std::span(held.data(), held.bytes()),
                           std::array{1, 2, 3, 4, 5, 6, 7, 8, 9}));
  CHECK(latest.arrival().ordinal > held.arrival().ordinal);
  f.give_back(latest);
  f.give_back(held);
  kernel.wrong_commit = true;
  CHECK(change(10, 1) == EPROTO);
  CHECK(mode.interval == 250000);
  CHECK(kernel.pending.empty());
}

TEST_CASE("USB reception counts kernel reap copies only for anonymous request storage",
          "[live][capture][usb]") {
  UsbKernelFixture device;
  const bool mapped = GENERATE(false, true);
  mmltk::common::io::ScopedFd backing;
  if (mapped) {
    backing.reset(::memfd_create("usbfs-shared-requests", MFD_CLOEXEC));
    REQUIRE(backing.get() >= 0);
    REQUIRE(::ftruncate(backing.get(), USB_CAPTURE_DEPTH * USB_CAPTURE_REQUEST_BYTES) == 0);
  }
  auto file = device.file();
  file.fd = backing.get();

  struct Counts {
    std::size_t received{}, copied{};
  } counts;

  usb_frame_sink sink{
    &counts,
    [](void*) { return false; },
    [](void*, unsigned, std::size_t, const std::uint8_t*, std::size_t) {},
    [](void*, bool, const usb_frame_clock*) {},
    [](void* ctx, std::size_t n, unsigned, bool success, bool copied) -> std::uint64_t {
      auto& c = *static_cast<Counts*>(ctx);
      if (success)
        c.received += n;
      if (copied)
        c.copied += n;
      return 0;
    },
    nullptr};
  usb_capture* ring = nullptr;
  usb_video_mode mode{};
  mode.frame_bytes = 9;
  mode.payload_bytes = 64;
  mode.max_packet = 1024;
  mode.endpoint = 0x86;
  REQUIRE(usb_capture_create(file, &mode, sink, &ring) == 0);
  const test::ScopedTestCleanup cleanup{[&] {
    usb_capture_cancel(ring);
    usb_capture_destroy(ring);
  }};
  REQUIRE(usb_capture_start(ring, 64) == 0);
  device.complete(0, 0, {2, 0, 21, 22, 23});
  unsigned slot{};
  REQUIRE(usb_capture_reap(ring, &slot) == 0);
  CHECK(counts.received == 5);
  CHECK(counts.copied == (mapped ? 0 : 5));
  device.complete(0, -EPIPE, {31, 32});
  CHECK(usb_capture_reap(ring, &slot) == EPIPE);
  CHECK(counts.received == 5);
  CHECK(counts.copied == (mapped ? 0 : 7));
}

TEST_CASE(
    "USB evidence distinguishes measured overlap, no matched frame and physical admission outcomes",
    "[live][capture][usb]") {
  namespace perf = mmltk::backend::media::live::performance;
  auto usb = std::make_unique<perf::UsbCaptureMeasurement>();
  auto& w = usb->windows[0];
  using enum perf::UsbDuration;
  w.record({10, 20, 50, 70, 9, 30}, 5);
  w.record({75, 100, 90, 120, 9, 110}, 5);
  w.record({75, 0, 90, 120, 9, 0}, 5);
  CHECK(w.early_submissions.load() == 1);
  CHECK(w.early_completions.load() == 1);
  CHECK(w.timing[write_before_final_request].count.load() == 2);
  CHECK(w.timing[write_before_final_request].ns[1] == 0);
  CHECK(w.timing[physical_completion_before_final_request].count.load() == 2);
  using enum perf::UsbCaptureMeasurement::Failure;
  SECTION("permission refusal before admission") {
    usb->failed({camera::StatusCode::kPermissionDenied, "denied"}, false, true);
    CHECK(usb->failure.load() == Capture);
  }
  SECTION("unsupported mapped route") {
    usb->failed({camera::StatusCode::kUnsupported, "mapping unavailable"}, false, true);
    CHECK(usb->failure.load() == Capture);
  }
  SECTION("unknown device failure and unavailable capacity remain failures") {
    usb->failed({GENERATE(camera::StatusCode::kNoDevice, camera::StatusCode::kCapacityRefused),
                 "unsatisfied prerequisite"},
                false, true);
    CHECK(usb->failure.load() == Capture);
  }
  SECTION("positive pre-admission camera or signal absence") {
    usb->failed({camera::StatusCode::kNoDevice, "absent",
                 GENERATE(camera::PhysicalAbsence::Camera, camera::PhysicalAbsence::HdmiSignal)},
                false, true);
    CHECK(usb->failure.load() == Unavailable);
  }
  SECTION("unplug on an admitted stream") {
    usb->failed({camera::StatusCode::kNoDevice, "disconnected"}, true, true);
    CHECK(usb->failure.load() == Capture);
  }
  SECTION("restoration failure remains independent of the typed public terminal") {
    const bool admitted = GENERATE(false, true);
    const camera::Status first =
        admitted ? camera::Status{camera::StatusCode::kCudaError, "downstream read unconfirmed"}
                 : camera::Status{camera::StatusCode::kUnsupported, "mapping unavailable"};
    const camera::Status cleanup{camera::StatusCode::kInternalError, "binding unresolved"};
    camera::CaptureConfig config{};
    config.observe_failure = [&](const camera::Status& failure, bool active, bool restored) {
      CHECK(active == admitted);
      CHECK_FALSE(restored);
      usb->failed(failure, active, restored);
    };
    const auto terminal = camera::capture_internal::FinishCaptureFailure(
        first, cleanup, camera::CaptureTransport::UsbDmaRows, admitted, config);
    CHECK(terminal.code == first.code);
    CHECK(terminal.message.starts_with(first.message));
    CHECK(terminal.message.contains(cleanup.message));
    CHECK(usb->failure.load() == Restoration);
  }
  CHECK(usb->failure_reason[0] != '\0');
}

TEST_CASE(
    "UVC descriptor and streaming controls admit the selected function geometry layout and "
    "interval",
    "[live][capture][usb]") {
  std::vector<std::uint8_t> d{18,   USB_DT_DEVICE, 0, 3, 0, 0, 0, 9, 0xd9,
                              0x0f, 0x9b,          0, 0, 1, 0, 0, 0, 1};
  auto descriptor = [&](std::size_t length, std::initializer_list<std::uint8_t> bytes) {
    const auto start = d.size();
    d.resize(start + length);
    d[start] = static_cast<std::uint8_t>(length);
    std::ranges::copy(bytes, d.begin() + start + 1);
    return start;
  };
  descriptor(9, {USB_DT_CONFIG, 0, 0, 2, 1, 0, 128, 1});
  descriptor(9, {USB_DT_INTERFACE, 4, 0, 0, USB_CLASS_VIDEO, UVC_SC_VIDEOCONTROL, 0, 0});
  auto vc = descriptor(13, {USB_DT_CS_INTERFACE, UVC_VC_HEADER, 0x10, 1});
  d[vc + 11] = 1;
  d[vc + 12] = 7;
  auto xu = descriptor(28, {USB_DT_CS_INTERFACE,
                            UVC_VC_EXTENSION_UNIT,
                            9,
                            0xc7,
                            0x73,
                            0x10,
                            0x96,
                            0xf7,
                            0x49,
                            0xf2,
                            0x44,
                            0xab,
                            0x42,
                            0xe9,
                            0x40,
                            0x40,
                            0x59,
                            0x40,
                            0xc2,
                            17,
                            1,
                            3,
                            3,
                            0x0f,
                            0xfe,
                            1,
                            0});
  descriptor(9, {USB_DT_INTERFACE, 7, 0, 1, USB_CLASS_VIDEO, UVC_SC_VIDEOSTREAMING, 0, 0});
  descriptor(13, {USB_DT_CS_INTERFACE, UVC_VS_INPUT_HEADER, 1, 0, 0, 0x86});
  auto format = descriptor(27, {USB_DT_CS_INTERFACE,
                                UVC_VS_FORMAT_UNCOMPRESSED,
                                9,
                                1,
                                0x7d,
                                0xeb,
                                0x36,
                                0xe4,
                                0x4f,
                                0x52,
                                0xce,
                                0x11,
                                0x9f,
                                0x53,
                                0,
                                0x20,
                                0xaf,
                                0xb,
                                0xa7,
                                0x70,
                                24});
  auto frame = descriptor(30, {USB_DT_CS_INTERFACE, UVC_VS_FRAME_UNCOMPRESSED, 5, 0, 3, 0, 1, 0});
  d[frame + 17] = 9;
  d[frame + 25] = 1;
  d[frame + 26] = 100;
  auto endpoint = descriptor(7, {USB_DT_ENDPOINT, 0x86, USB_ENDPOINT_XFER_BULK, 0, 4, 0});
  d[20] = static_cast<std::uint8_t>(d.size() - 18);
  usb_video_mode mode{};
  mode.width = 3;
  mode.height = 1;
  mode.fourcc = V4L2_PIX_FMT_BGR24;
  mode.interval = 100;
  mode.frame_bytes = 9;
  REQUIRE(usb_video_describe(d.data(), d.size(), 1, &mode) == 0);
  REQUIRE(mode.control == 4);
  REQUIRE(mode.stream == 7);
  REQUIRE(mode.endpoint == 0x86);
  REQUIRE(mode.format_index == 9);
  REQUIRE(mode.frame_index == 5);
  REQUIRE(mode.max_packet == 1024);
  REQUIRE(mode.input_status_unit == 9);
  using camera::CaptureTransport;
  const auto put = [&](std::size_t offset, unsigned value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
      d[offset + i] = static_cast<std::uint8_t>(value >> (i * 8));
  };
  const auto add_frame = [&](std::uint8_t index, unsigned width, unsigned height, unsigned bytes,
                             std::initializer_list<unsigned> ticks) {
    const auto offset = descriptor(26 + 4 * ticks.size(),
                                   {USB_DT_CS_INTERFACE, UVC_VS_FRAME_UNCOMPRESSED, index, 0});
    put(offset + 5, width, 2);
    put(offset + 7, height, 2);
    put(offset + 17, bytes, 4);
    d[offset + 25] = static_cast<std::uint8_t>(ticks.size());
    auto at = offset + 26;
    for (auto interval : ticks) {
      put(at, interval, 4);
      at += 4;
    }
  };
  const auto finish = [&] {
    const auto bulk = descriptor(7, {USB_DT_ENDPOINT, 0x86, USB_ENDPOINT_XFER_BULK, 0, 4, 0});
    if (d[10] == 0x9d)
      d[bulk + 5] = 2;
    put(20, static_cast<unsigned>(d.size() - 18), 2);
  };
  SECTION("Only VRAM reception needs room for headers and aligned chunks within the source slot") {
    const bool smaller = GENERATE(false, true);
    d[10] = 0x9c;
    d.resize(frame);
    if (smaller) {
      d[format + 4] = 2;
      add_frame(1, 1920, 1080, 1920 * 1080 * 3, {166666});
    }
    // 677 chunks including headers and alignment, but the ledger holds 675.
    add_frame(2, 2560, 1420, 2560 * 1420 * 3, {333333});
    finish();
    usb_video_mode best{};
    REQUIRE(camera::select_usb_video_mode(d, 1, {2560, 1440, 5000, CaptureTransport::UsbVramDma},
                                          best) == (smaller ? 0 : ENOTSUP));
    if (smaller)
      CHECK(best.frame_index == 1);
    for (const auto route : {CaptureTransport::UsbDmaRows, CaptureTransport::UsbDmaChannels,
                             CaptureTransport::UsbGdrRows}) {
      REQUIRE(camera::select_usb_video_mode(d, 1, {2560, 1440, 5000, route}, best) == 0);
      CHECK(best.frame_index == 2);
      CHECK(best.fourcc == V4L2_PIX_FMT_BGR24);
      CHECK(best.interval == 333333);
    }
    CHECK_FALSE(camera::usb_vram_frame_fits(UINT32_MAX));
  }
  SECTION("Direct selection respects link bandwidth, frame capacity, geometry and raw format") {
    const auto product = GENERATE(0x9b, 0x9c, 0x9d);
    const unsigned speed = product == 0x9b ? 10000 : product == 0x9c ? 5000 : 480;
    d[10] = static_cast<std::uint8_t>(product);
    d.resize(frame);
    if (product == 0x9d)
      add_frame(3, 720, 576, 720 * 576 * 3, {333667});
    else
      add_frame(5, 1920, 1080, 1920 * 1080 * 3, {product == 0x9c ? 166666U : 83333U});
    if (product == 0x9c) {
      d[format + 4] = 2;
      add_frame(6, 2560, 1440, 2560 * 1440 * 3, {333333});
    }
    const auto nv12_format = descriptor(27, {USB_DT_CS_INTERFACE,
                                             UVC_VS_FORMAT_UNCOMPRESSED,
                                             3,
                                             2,
                                             'N',
                                             'V',
                                             '1',
                                             '2',
                                             0,
                                             0,
                                             0x10,
                                             0,
                                             0x80,
                                             0,
                                             0,
                                             0xaa,
                                             0,
                                             0x38,
                                             0x9b,
                                             0x71,
                                             12});
    if (product == 0x9c) {
      d[nv12_format + 4] = 3;
      add_frame(6, 3840, 2160, 3840 * 2160 * 3 / 2, {333333});
    }
    add_frame(4, 1280, 720, 1280 * 720 * 3 / 2, {83333, 333333});
    // Even an advertised raw 1080p120 cannot fit on a 480 Mbps link.
    add_frame(5, 1920, 1080, 1920 * 1080 * 3 / 2, {product == 0x9b ? 41667U : 83333U});
    descriptor(11, {USB_DT_CS_INTERFACE, UVC_VS_FORMAT_MJPEG, 2, 1});
    descriptor(30, {USB_DT_CS_INTERFACE, UVC_VS_FRAME_MJPEG, 5, 0, 0x80, 7, 0x38, 4});
    finish();
    usb_video_mode best{};
    REQUIRE(camera::select_usb_video_mode(d, 1, {1920, 1080, speed, CaptureTransport::UsbVramDma},
                                          best) == 0);
    CHECK(best.fourcc == (product == 0x9b ? V4L2_PIX_FMT_BGR24 : V4L2_PIX_FMT_NV12));
    CHECK(best.width == (product == 0x9d ? 1280 : 1920));
    CHECK(best.height == (product == 0x9d ? 720 : 1080));
    CHECK(best.max_packet == (product == 0x9d ? 512 : 1024));
    CHECK(best.interval == (product == 0x9d ? 333333 : 83333));
    if (product == 0x9d) {
      CHECK(best.minimum_interval == 230400);
      CHECK(camera::usb_video_request(best, {120, 1}, {}) ==
            camera::SourceRate::from(10000000, 333333));
      CHECK(best.interval == 333333);
      auto too_fast = best;
      too_fast.interval = 83333;
      CHECK(usb_video_describe(d.data(), d.size(), 1, &too_fast) == ENOTSUP);
    }
    REQUIRE(usb_video_describe(d.data(), d.size(), 1, &best) == 0);
    REQUIRE(camera::select_usb_video_mode(
                d, 1, {1920, 1080, speed, CaptureTransport::UsbDmaChannels}, best) == 0);
    CHECK(best.fourcc == V4L2_PIX_FMT_BGR24);
    CHECK(camera::select_usb_video_mode(d, 1, {640, 480, speed, CaptureTransport::UsbVramDma},
                                        best) == ENOTSUP);
    if (product == 0x9c) {
      REQUIRE(camera::select_usb_video_mode(d, 1, {3840, 2160, speed, CaptureTransport::UsbVramDma},
                                            best) == 0);
      CHECK(best.width == 1920);
      CHECK(best.height == 1080);
      CHECK(best.fourcc == V4L2_PIX_FMT_NV12);
      REQUIRE(camera::select_usb_video_mode(
                  d, 1, {3840, 2160, speed, CaptureTransport::UsbDmaChannels}, best) == 0);
      CHECK(best.width == 2560);
      CHECK(best.height == 1440);
      CHECK(best.fourcc == V4L2_PIX_FMT_BGR24);
      for (const auto route : {CaptureTransport::UsbDmaRows, CaptureTransport::UsbGdrRows}) {
        REQUIRE(camera::select_usb_video_mode(d, 1, {3840, 2160, speed, route}, best) == 0);
        CHECK(best.width == 3840);
        CHECK(best.height == 2160);
        CHECK(best.fourcc == V4L2_PIX_FMT_NV12);
      }
    }
    d[10] = 0x9a;
    CHECK(camera::select_usb_video_mode(d, 1, {1920, 1080, speed, CaptureTransport::UsbVramDma},
                                        best) == ENOTSUP);
  }
  SECTION("input status uses only the matched read-only getters on the owned interface") {
    const bool bound = GENERATE(false, true);

    struct InputDevice {
      bool bound{};
      unsigned calls{};
      int failure{};
      std::uint8_t command{};

      int call(unsigned long operation, void* argument) {
        if (failure == EACCES || failure == ENOENT) {
          ++calls;
          errno = failure;
          return -1;
        }
        if (bound) {
          REQUIRE(operation == UVCIOC_CTRL_QUERY);
          const auto& value = *static_cast<uvc_xu_control_query*>(argument);
          REQUIRE(value.unit == 9);
          usbdevfs_ctrltransfer transfer{
            .bRequestType = static_cast<std::uint8_t>(value.query == UVC_SET_CUR ? 0x21 : 0xa1),
            .bRequest = value.query,
            .wValue = static_cast<std::uint16_t>(value.selector << 8),
            .wIndex = 0x0904,
            .wLength = value.size,
            .timeout = 1500,
            .data = value.data};
          const int result = control(transfer);
          return result < 0 ? result : 0;
        }
        REQUIRE(operation == USBDEVFS_CONTROL);
        return control(*static_cast<usbdevfs_ctrltransfer*>(argument));
      }

      int control(usbdevfs_ctrltransfer& query) {
        REQUIRE(query.wIndex == 0x0904);
        auto* bytes = static_cast<std::uint8_t*>(query.data);
        const auto step = calls++ % 4;
        const auto result_bytes = command == 0x37 ? 40U : 4U;
        if (step < 2) {
          REQUIRE(query.bRequestType == 0x21);
          REQUIRE(query.bRequest == UVC_SET_CUR);
          if (step == 0) {
            REQUIRE(query.wValue == 0x0200);
            REQUIRE(query.wLength == 2);
            CHECK(bytes[0] == 9);
            CHECK(bytes[1] == 0);
          } else {
            REQUIRE(query.wValue == 0x0100);
            REQUIRE(query.wLength == 9);
            command = static_cast<std::uint8_t>(0x36 + (calls - 1) / 4);
            const std::array<std::uint8_t, 9> expected{
              0xa1, 6, 0, 0, command, 0, 0, 0, static_cast<std::uint8_t>(0x59 - command)};
            CHECK(std::equal(expected.begin(), expected.end(), bytes));
          }
        } else {
          REQUIRE(query.bRequestType == 0xa1);
          REQUIRE(query.bRequest == UVC_GET_CUR);
          if (step == 2) {
            REQUIRE(query.wValue == 0x0200);
            REQUIRE(query.wLength == 2);
            bytes[0] = failure == EAGAIN ? 0 : static_cast<std::uint8_t>(result_bytes + 5);
            bytes[1] = 0;
          } else {
            REQUIRE(query.wValue == 0x0100);
            REQUIRE(query.wLength == result_bytes + 5);
            std::fill_n(bytes, query.wLength, std::uint8_t{});
            bytes[0] = 0xa1;
            bytes[1] = static_cast<std::uint8_t>(result_bytes + 2);
            bytes[4] = failure == ENOLINK ? 0 : 1;
            bytes[result_bytes + 4] = static_cast<std::uint8_t>(0x5d - result_bytes - bytes[4]);
            if (failure == EBADMSG)
              ++bytes[result_bytes + 4];
            if (failure == EPROTO && bound)
              bytes[0] = 0;
            return failure == EPROTO ? 3 : static_cast<int>(result_bytes + 5);
          }
        }
        return query.wLength;
      }
    } device{.bound = bound};

    const usb_file file{-1, &device,
                        [](void* context, int, unsigned long operation, void* argument) {
                          return static_cast<InputDevice*>(context)->call(operation, argument);
                        }};
    const auto read_status =
        bound ? usb_video_read_bound_input_status : usb_video_read_input_status;
    usb_video_input_status input{};
    REQUIRE(read_status(file, &mode, &input) == 0);
    CHECK(device.calls == 12);
    CHECK(input.cable == 1);
    CHECK(input.stable == 1);
    CHECK(input.timing[0] == 1);
    device = {.bound = bound, .failure = ENOLINK};
    REQUIRE(read_status(file, &mode, &input) == 0);
    CHECK(device.calls == 4);
    usb_video_input_timing missing{};
    CHECK(usb_video_decode_input_timing(&input, &missing) == ENOLINK);
    device = {.bound = bound, .failure = ENOENT};
    CHECK(read_status(file, &mode, &input) == (bound ? ENOTSUP : ENOENT));
    CHECK(device.calls == 1);
    for (const auto failure : {EBADMSG, EPROTO, EAGAIN, EACCES}) {
      device = {.bound = bound};
      device.failure = failure;
      CHECK(read_status(file, &mode, &input) == failure);
      CHECK(device.calls <= 4);
    }
    d[xu + 4] ^= 1;
    REQUIRE(usb_video_describe(d.data(), d.size(), 1, &mode) == 0);
    REQUIRE(mode.input_status_unit == 0);
    const auto calls = device.calls;
    CHECK(read_status(file, &mode, &input) == ENOTSUP);
    CHECK(device.calls == calls);
  }
  SECTION("input timing retains the measured HDMI mode and canonical broadcast cadence") {
    usb_video_input_status input{
      .cable = 1,
      .stable = 1,
      .timing = {0x30, 0x00, 0x65, 0x04, 0x98, 0x08, 0x38, 0x04, 0x80, 0x07, 0x29, 0x00, 0xc0, 0x00,
                 0xd3, 0x2e, 0xad, 0x34, 0x00, 0x05, 0x00, 0x2c, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
                 0x00, 0x03, 0xfd, 0x0a, 0x6a, 0xf3, 0xae, 0x11, 0xbb, 0x14, 0x3f, 0x19}};
    usb_video_input_timing timing{};
    REQUIRE(usb_video_decode_input_timing(&input, &timing) == 0);
    CHECK(timing.width == 1920);
    CHECK(timing.height == 1080);
    CHECK(timing.rate_numerator == 120000);
    CHECK(timing.rate_denominator == 1001);
    CHECK(timing.mode_flags == 0x0300);
    const auto clock = [&](unsigned centihertz) {
      input.timing[14] = static_cast<std::uint8_t>(centihertz);
      input.timing[15] = static_cast<std::uint8_t>(centihertz >> 8);
      return usb_video_decode_input_timing(&input, &timing);
    };
    for (const auto measured : {11986U, 11987U, 11988U, 11989U, 11990U}) {
      REQUIRE(clock(measured) == 0);
      CHECK(timing.rate_numerator == 120000);
      CHECK(timing.rate_denominator == 1001);
    }
    REQUIRE(clock(12000) == 0);
    CHECK(timing.rate_numerator == 120);
    CHECK(timing.rate_denominator == 1);
    REQUIRE(clock(24000) == 0);
    CHECK(timing.rate_numerator == 240);
    CHECK(timing.rate_denominator == 1);
    input.cable = 0;
    CHECK(usb_video_decode_input_timing(&input, &timing) == ENOLINK);
    CHECK(timing.width == 0);
    input.cable = 1;
    input.stable = 0;
    CHECK(usb_video_decode_input_timing(&input, &timing) == ENOLCK);
    input.stable = 1;
    CHECK(clock(0) == ENODATA);
    REQUIRE(clock(12000) == 0);
    input.timing[6] = input.timing[7] = 0;
    CHECK(usb_video_decode_input_timing(&input, &timing) == ENODATA);
    CHECK(timing.height == 0);
  }
  SECTION("partial negotiation and committed values") {
    UsbKernelFixture device;
    REQUIRE(usb_video_commit(device.file(), &mode) == 0);
    CHECK(device.streaming);
    REQUIRE(mode.payload_bytes == 64);
    device.wrong_commit = true;
    CHECK(usb_video_commit(device.file(), &mode) == EPROTO);
    for (const auto error : {EPIPE, EACCES, ENODEV}) {
      device.control_calls = 0;
      device.reject_control = 2;
      device.error = error;
      CHECK(usb_video_commit(device.file(), &mode) == error);
    }
  }
  SECTION("different devices and unavailable settings") {
    auto check = [&] {
      return usb_video_describe(d.data(), d.size(), 1, &mode);
    };
    d[8] ^= 1;
    CHECK(check() == ENOTSUP);
    d[8] ^= 1;
    mode.interval = 101;
    CHECK(check() == ENOTSUP);
    mode.interval = 100;
    d[endpoint + 3] = USB_ENDPOINT_XFER_ISOC;
    CHECK(check() == ENOTSUP);
    d[endpoint + 3] = USB_ENDPOINT_XFER_BULK;
    d[format + 21] = 16;
    CHECK(check() == ENOTSUP);
    d[format + 21] = 24;
    d[frame] = 0;
    CHECK(check() == EPROTO);
  }
}

TEST_CASE(
    "USB request ring retains ordered completions and settles partial submissions on transport "
    "failure",
    "[live][capture][usb]") {
  UsbKernelFixture kernel;

  struct Sink {
    unsigned frames{}, renders{};
    std::size_t bytes{};
  } calls;

  usb_frame_sink sink{&calls,
                      [](void*) { return false; },
                      [](void* ctx, unsigned, std::size_t, const std::uint8_t*, std::size_t n) {
                        static_cast<Sink*>(ctx)->bytes += n;
                      },
                      [](void* ctx, bool valid, const usb_frame_clock*) {
                        auto& s = *static_cast<Sink*>(ctx);
                        ++s.frames;
                        s.renders += valid;
                      },
                      nullptr,
                      nullptr};
  usb_capture* raw = nullptr;
  usb_video_mode mode{};
  mode.frame_bytes = 3;
  mode.payload_bytes = 64;
  mode.max_packet = 1024;
  mode.endpoint = 0x86;
  REQUIRE(usb_capture_create(kernel.file(), &mode, sink, &raw) == 0);
  std::unique_ptr<usb_capture, decltype(&usb_capture_destroy)> ring(raw, usb_capture_destroy);
  bool persistent = true;
  void* memory = nullptr;
  CHECK(usb_capture_storage(raw, &memory, &persistent) ==
        USB_CAPTURE_DEPTH * USB_CAPTURE_REQUEST_BYTES);
  CHECK_FALSE(persistent);
  REQUIRE(memory);
  SECTION("permission and partial admission") {
    kernel.error = GENERATE(EACCES, EBUSY, EPIPE);
    kernel.reject_submit = 3;
    CHECK(usb_capture_start(raw, mode.payload_bytes) == kernel.error);
    REQUIRE(kernel.pending.size() == 3);
    CHECK(usb_capture_cancel(raw) == 0);
    CHECK(kernel.discards == 3);
    CHECK(kernel.stopped_endpoint == mode.endpoint);
  }
  SECTION("normal stream stop resets only the selected bulk endpoint once") {
    REQUIRE(usb_capture_start(raw, mode.payload_bytes) == 0);
    REQUIRE(usb_capture_cancel(raw) == 0);
    CHECK(kernel.discards == USB_CAPTURE_DEPTH);
    CHECK(kernel.stopped_endpoint == mode.endpoint);
    CHECK(usb_capture_cancel(raw) == 0);
    CHECK(kernel.halts == 1);
  }
  SECTION("ordered handoff and halt") {
    REQUIRE(usb_capture_start(raw, mode.payload_bytes) == 0);
    unsigned index{};
    CHECK(usb_capture_reap(raw, &index) == EAGAIN);
    kernel.complete(1, 0, {2, UVC_STREAM_FID | UVC_STREAM_EOF, 4, 5, 6});
    CHECK(usb_capture_reap(raw, &index) == EAGAIN);
    CHECK(calls.bytes == 0);
    kernel.complete(0, 0, {2, UVC_STREAM_EOF, 1, 2, 3});
    REQUIRE(usb_capture_reap(raw, &index) == 0);
    CHECK(index == 0);
    REQUIRE(usb_capture_reap(raw, &index) == 0);
    CHECK(index == 1);
    CHECK(calls.renders == 2);
    CHECK(calls.bytes == 6);
    kernel.complete(0, -EPIPE, {});
    CHECK(usb_capture_reap(raw, &index) == EPIPE);
    CHECK(usb_capture_cancel(raw) == 0);
    CHECK(kernel.halts == 1);
    CHECK(kernel.pending.empty());
    CHECK(usb_capture_resubmit(raw, index) == EINVAL);
  }
  SECTION("unplugged file") {
    REQUIRE(usb_capture_start(raw, mode.payload_bytes) == 0);
    kernel.unplugged = true;
    unsigned index{};
    CHECK(usb_capture_reap(raw, &index) == ENODEV);
    CHECK(usb_capture_cancel(raw) == ENODEV);
    // Removal notification alone did not return kernel custody. Supply each
    // terminal completion through usbfs's still-reapable disconnected queue.
    kernel.unplugged = false;
    while (!kernel.pending.empty())
      kernel.complete(0, -ENODEV, {});
    CHECK(usb_capture_cancel(raw) == 0);
  }
  SECTION("released interface prevents future submissions") {
    REQUIRE(usb_capture_start(raw, mode.payload_bytes) == 0);
    CHECK(usb_capture_release_stream(raw, 7) == 0);
    CHECK(kernel.releases == 1);
    CHECK(kernel.pending.empty());
    CHECK(usb_capture_resubmit(raw, 0) == EINVAL);
  }
}
}  // namespace

TEST_CASE(
    "Persistent USB DMA lanes preserve packed pixels and NV12 chroma across completed range "
    "boundaries",
    "[live][capture][usb][hardware]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA transfer unavailable");
  constexpr unsigned width = 6, height = 4;
  const auto layout = GENERATE(0u, 1u, 2u, 3u);
  const bool nv12 = layout == 2, channels = layout == 1 || layout == 3,
             stage = GENERATE(false, true);
  const unsigned rows = height + (nv12 ? height / 2 : 0),
                 stride = width * (nv12 ? 1 : 3) + (layout == 3), size = rows * stride;
  using namespace camera::capture_internal;
  const auto route =
      channels ? camera::CaptureTransport::UsbDmaChannels : camera::CaptureTransport::UsbDmaRows;
  CaptureFramePages pages;
  UsbFrameStorage frame;
  cudaError_t release_error = cudaSuccess;
  std::uint8_t* source = nullptr;
  std::uint8_t* readback = nullptr;
  std::array<cudaStream_t, USB_WRITER_COUNT> streams{};
  test::ScopedTestStream downstream(0);
  test::CudaTestGate reader;
  const test::ScopedTestCleanup cleanup{[&] {
    reader.release();
    for (auto stream : streams)
      if (stream)
        cudaStreamSynchronize(stream);
    cudaStreamSynchronize(downstream.get());
    static_cast<void>(frame.release(release_error));
    static_cast<void>(pages.release({}));
    for (auto stream : streams)
      if (stream)
        cudaStreamDestroy(stream);
    if (readback)
      cudaFreeHost(readback);
    if (source)
      cudaFreeHost(source);
  }};
  MMLTK_REQUIRE_CUDA(cudaMallocHost(reinterpret_cast<void**>(&source), size));
  MMLTK_REQUIRE_CUDA(cudaMallocHost(reinterpret_cast<void**>(&readback), size));
  CUcontext context{};
  REQUIRE(cuCtxGetCurrent(&context) == CUDA_SUCCESS);
  REQUIRE(context);
  frame.allocate(context, 0, size, false);
  auto* target = reinterpret_cast<std::uint8_t*>(frame.allocation.data());
  pages.allocate(route, !stage, 3, size);
  if (stage)
    CHECK(pages.registered_bytes_per_slot() >= size);
  else
    CHECK(pages.registered_bytes_per_slot() == 0);
  auto* staging = stage ? pages.data(1) : nullptr;
  for (unsigned i = 0; i < size; ++i)
    source[i] = static_cast<std::uint8_t>(i * 23 + 9);
  if (stage)
    std::memset(staging, 0, size);
  for (auto& stream : streams)
    MMLTK_REQUIRE_CUDA(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking));
  // The first two completions split a BGR triplet, later boundaries cross a row and NV12 plane.
  for (unsigned offset = 0; offset < size;) {
    auto bytes = std::min(size - offset, offset ? 7u : 2u);
    if (channels && stride % 3)
      bytes = std::min(bytes, stride - offset % stride);
    for (unsigned lane = 0; lane < streams.size(); ++lane) {
      usb_pixel_work work{};
      if (!usb_writer_range(&work, lane, channels, rows, stride, offset, source + offset, bytes))
        continue;
      if (stage) {
        usb_writer_stage(staging, &work);
        work.source = staging + work.offset;
      }
      REQUIRE(camera::capture_internal::upload_usb_pixels(streams[lane], target, work) ==
              cudaSuccess);
      MMLTK_REQUIRE_CUDA(cudaEventRecord(frame.finished[lane], streams[lane]));
    }
    offset += bytes;
  }
  CameraSubmission trace;
  REQUIRE(frame.wait_for_pixels(downstream.get()) == cudaSuccess);
  CHECK(trace.waits == frame.finished.size());
  CHECK(trace.waited_events == frame.finished);
  CHECK(trace.conversion == downstream.get());
  reader.hold(downstream.get());
  MMLTK_REQUIRE_CUDA(
      cudaMemcpyAsync(readback, target, size, cudaMemcpyDeviceToHost, downstream.get()));
  CHECK(cudaStreamQuery(downstream.get()) == cudaErrorNotReady);
  CHECK(frame.allocation.data() == reinterpret_cast<CUdeviceptr>(target));
  reader.release();
  MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(downstream.get()));
  CHECK(std::ranges::equal(std::span(readback, size), std::span(source, size)));
  REQUIRE(frame.release(release_error).ok());
  unsigned released_pages = 0;
  camera::CaptureDeviceApi released{
    .context = &released_pages, .host_storage_released = [](void* state, std::uint32_t) noexcept {
      ++*static_cast<unsigned*>(state);
    }};
  REQUIRE(pages.release(released).ok());
  CHECK(released_pages == (stage ? 3 : 0));
  // Mapped GDR writes require no full-frame registered host storage.
  pages.allocate(camera::CaptureTransport::UsbGdrRows, false, 3, size);
  CHECK(pages.registered_bytes_per_slot() == 0);
  CHECK(pages.lock_resident() == 0);
}

TEST_CASE("USB physical retirement follows the actual kernel, upload and downstream readers",
          "[live][capture][usb][hardware]") {
  MMLTK_SKIP_IF_NO_CUDA("CUDA transfer unavailable");
  using namespace camera::capture_internal;
  enum class Failure {
    StagedWriter,
    RegisteredWriter,
    DownstreamRead,
    FrameEvent,
    Kernel
  };
  const auto failure = GENERATE(Failure::StagedWriter, Failure::RegisteredWriter,
                                Failure::DownstreamRead, Failure::FrameEvent, Failure::Kernel);
  const bool writer_failed =
      failure == Failure::StagedWriter || failure == Failure::RegisteredWriter;
  const bool registered = failure == Failure::RegisteredWriter;
  test::ScopedTestStream downstream(0);
  CUcontext context{};
  REQUIRE(cuCtxGetCurrent(&context) == CUDA_SUCCESS);
  UsbKernelFixture kernel;
  mmltk::common::io::ScopedFd usb(::open("/dev/null", O_RDWR | O_CLOEXEC));
  REQUIRE(usb.get() >= 0);
  auto file = kernel.file();
  file.fd = usb.get();
  const unsigned slots = failure == Failure::DownstreamRead ? 1 : 2;
  UsbPayloadFixture producer(false, 64, slots);
  auto storage = std::make_shared<UsbCaptureStorage>();
  const auto physical = storage;
  usb_video_mode mode{};
  mode.frame_bytes = 9;
  mode.payload_bytes = 64;
  mode.max_packet = 1024;
  mode.stream = 7;
  mode.endpoint = 0x86;
  REQUIRE(usb_capture_create(file, &mode, producer.pipeline.sink(), &storage->ring) == 0);
  bool persistent{};
  const auto bytes = usb_capture_storage(storage->ring, &storage->transfer_base, &persistent);
  REQUIRE_FALSE(persistent);
  if (registered) {
    MMLTK_REQUIRE_CUDA(cudaHostRegister(storage->transfer_base, bytes, cudaHostRegisterPortable));
    storage->registered = true;
  }
  CaptureFramePages pages;
  pages.allocate(camera::CaptureTransport::UsbDmaRows, registered, slots, 9);
  storage->frames = std::make_unique<UsbFrameStorage[]>(slots);
  for (unsigned i = 0; i < slots; ++i)
    storage->frames[i].allocate(context, 0, 9, false);
  const auto address = storage->frames[0].allocation.data();
  for (auto& lane : storage->lanes) {
    MMLTK_REQUIRE_CUDA(cudaStreamCreateWithFlags(&lane.stream, cudaStreamNonBlocking));
    MMLTK_REQUIRE_CUDA(
        cudaEventCreateWithFlags(&lane.groups[0].completion, cudaEventDisableTiming));
  }
  producer.frame_pixels = [&](unsigned slot) {
    return reinterpret_cast<const std::uint8_t*>(storage->frames[slot].allocation.data());
  };
  producer.submit = [&](unsigned i, unsigned entry, const usb_pixel_work& work) {
    storage->upload(i, entry, work, pages, [](camera::UsbWork) {});
  };
  producer.query = [&](unsigned i, unsigned entry) {
    const auto status = storage->lanes[i].groups[entry].query();
    if (status == cudaErrorNotReady)
      return EAGAIN;
    REQUIRE(status == cudaSuccess);
    return 0;
  };
  // The parser dispatches real ring bytes. All other URBs retain kernel
  // custody until explicit streaming-interface release.
  REQUIRE(usb_capture_start(storage->ring, mode.payload_bytes) == 0);
  kernel.complete(0, 0, {2, UVC_STREAM_EOF, 53, 2, 3, 4, 5, 6, 7, 8, 9});
  REQUIRE(producer.pipeline.drain(storage->ring) == 0);
  REQUIRE(producer.pipeline.reading(0));
  producer.step();
  if (failure == Failure::Kernel)
    kernel.stream_release_error = EBUSY;
  CameraSubmission trace;
  trace.upload = storage->lanes[0].stream;
  trace.refuse_settlement = writer_failed;
  const auto settled = storage->settle_writers(pages);
  CHECK(settled.code == (writer_failed ? camera::StatusCode::kCudaError : camera::StatusCode::kOk));
  trace.refuse_settlement = false;
  auto& pool = producer.pool;
  std::uint8_t* readback{};
  test::CudaTestGate gate;
  const test::ScopedTestCleanup finish_read([&] {
    gate.release();
    cudaStreamSynchronize(downstream.get());
    if (readback)
      cudaFreeHost(readback);
  });
  if (failure == Failure::DownstreamRead) {
    producer.step();
    auto lease = producer.take();
    REQUIRE(lease.valid());
    REQUIRE(lease.data() == reinterpret_cast<const std::uint8_t*>(address));
    REQUIRE(storage->frames[lease.slot()].wait_for_pixels(downstream.get()) == cudaSuccess);
    MMLTK_REQUIRE_CUDA(cudaMallocHost(reinterpret_cast<void**>(&readback), 1));
    gate.hold(downstream.get());
    MMLTK_REQUIRE_CUDA(
        cudaMemcpyAsync(readback, lease.data(), 1, cudaMemcpyDeviceToHost, downstream.get()));
    CHECK(cudaStreamQuery(downstream.get()) == cudaErrorNotReady);
    storage->remember_cuda_failure(cudaErrorLaunchFailure);
    pool.finish_read(pool[lease.slot()], CaptureSlotPhase::kQuarantined);
    camera::FilledCaptureSlotLeaseAuthority::Consume(lease);
  }
  std::optional<LiveReleaseFault> event_failure;
  if (failure == Failure::FrameEvent)
    event_failure.emplace(LiveReleaseFault::Operation::Event, physical->frames[0].finished[0]);
  const auto result =
      UsbCaptureStorage::retire(storage, file, {.control = 4, .stream = 7}, false, pool);
  CHECK_FALSE(storage);
  REQUIRE_FALSE(result.ok());
  CHECK(kernel.released_interfaces == std::vector<unsigned>{7, 4});
  if (event_failure)
    CHECK(event_failure->attempts() == 1);
  CHECK((physical->ring != nullptr) == (registered || failure == Failure::Kernel));
  CHECK((physical->transfer_base != nullptr) == (physical->ring != nullptr));
  CHECK(physical->registered == registered);
  CHECK((physical->frames[0].allocation.data() == address) ==
        (writer_failed || failure == Failure::DownstreamRead));
  if (slots > 1)
    CHECK(physical->frames[1].allocation.data() == 0);
  if (failure == Failure::DownstreamRead) {
    gate.release();
    MMLTK_REQUIRE_CUDA(cudaStreamSynchronize(downstream.get()));
    CHECK(*readback == 53);
  }
  std::array<bool, 2> released{};
  REQUIRE(pages
              .release({.context = &released,
                        .host_storage_released =
                            [](void* p, std::uint32_t index) noexcept {
                              (*static_cast<std::array<bool, 2>*>(p))[index] = true;
                            }})
              .ok());
  CHECK(released[0] == (!registered && !writer_failed));
  CHECK(released[1] == (!registered && slots > 1));
  CHECK(physical->retirement().terminal);
  CHECK(physical->retirement().occupancy == 1);
  const auto expected = failure == Failure::FrameEvent ? LiveReleaseFault::failure
                        : failure == Failure::Kernel   ? cudaErrorUnknown
                                                       : cudaErrorLaunchFailure;
  CHECK(physical->retirement().first_failure == expected);
  CHECK(result.code == (failure == Failure::Kernel ? camera::StatusCode::kInternalError
                                                   : camera::StatusCode::kCudaError));
}
