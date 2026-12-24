#pragma once
#include "src/frameworks/gpu/memory/dma_capability.h"
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/backend/media/live/live_capture.h"
#include "src/backend/media/capture/capture_session.h"
#include "src/backend/media/capture/screen_capture_session.h"
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/status.h"
#include "live_slot_state.h"
#include "live_performance.h"
#include "screen_frame_transfer.h"
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include "live_device_types.h"
#include "live_gpu_publication.h"
#include "live_state_signal.h"
#include "src/backend/media/video/video_frame_convert.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
namespace mmltk::backend::media::live::performance {
struct CaptureNotificationMeasurement;
}
namespace mmltk::backend::media::live {
namespace capture = mmltk::backend::media::capture;
class LiveVideoIngress final {
 struct DeviceSlot;

public:
 // One fixed set per negotiated camera run, shared by its mutually exclusive
 // processing graphs. Only the ingress worker assigns and retires credits.
 class CameraTransfers final {
 public:
  CameraTransfers(
   capture::CaptureSession&, LivePhysicalCudaContext, std::uint32_t ingress_depth, VisualExtent receiver, std::function<void()> wake, gpu::SourceChannels order = gpu::SourceChannels::Bgr);
  ~CameraTransfers();
  CameraTransfers(const CameraTransfers&) = delete;
  CameraTransfers& operator=(const CameraTransfers&) = delete;
  const capture::CaptureFormatInfo format;

 private:
  struct Credit {
   std::shared_ptr<LiveRetainedCudaStorage> upload;
   std::size_t pitch{};
   std::shared_ptr<LiveStateSignal> wake;
   std::atomic<bool> check_upload{};
   // Null for a direct BGR copy whose output stream owns the final host read.
   cudaStream_t staged_upload{};
   cudaEvent_t host_ready{};  // Set only after this use recorded its last staged H2D.
   capture::FilledCaptureSlotLease host;
   LiveVideoIngress* graph{};
   DeviceSlot* output{};
  };
  capture::CaptureSession& camera;
  LivePhysicalCudaContext cuda;
  video::VideoColorConversion color{};
  const std::uint32_t depth, staging_depth;
  gpu::TerminalCudaRetirementOwner retirement{1};
  gpu::TerminalCudaRetirementLease custody = gpu::ReserveTerminalCudaLease(retirement);
  std::shared_ptr<Credit[]> credits;
  std::shared_ptr<LiveStateSignal> signal = std::make_shared<LiveStateSignal>();
  cudaError_t unconfirmed = cudaSuccess;
  friend class LiveVideoIngress;
 };
 using FailureListener = std::function<void(capture::Status)>;
 LiveVideoIngress(
  CameraTransfers* camera, VisualExtent capacity, std::uint32_t slot_count, LivePhysicalCudaContext cuda, ScreenFrameTransfer* screen_transfer, LivePerformanceTracker* performance = nullptr);
 ~LiveVideoIngress();
 LiveVideoIngress(const LiveVideoIngress&) = delete;
 LiveVideoIngress& operator=(const LiveVideoIngress&) = delete;
 void start() noexcept { running_.store(true); }
 void settle() noexcept;
 [[nodiscard]] bool ingest_camera(LiveOutputGeometry, std::uint64_t ingress_wake_ns = 0, std::stop_token stop = {});
 [[nodiscard]] bool ingest_screen(capture::ScreenFrameLease, ScreenFrameTransfer&, LiveOutputGeometry, LiveFrameId, std::stop_token stop = {}, gpu::SourceChannels order = gpu::SourceChannels::Bgr);
 void complete_screen(ScreenFrameTransfer&);
 void settle_camera_hosts() noexcept;
 void complete_camera(bool finish_outputs = false);
 [[nodiscard]] DeviceFrameLease take_latest();
 void set_ready_listener(std::function<void()> listener);
 void set_failure_listener(FailureListener listener);
 [[nodiscard]] bool running() const noexcept;
 [[nodiscard]] inline std::uint32_t slot_count() const noexcept { return slot_count_; }

private:
 struct PublishedFrame {
  DeviceFrameView view;
  gpu::DmaImageRead source;
  std::shared_ptr<const void> allocation;
  std::shared_ptr<LiveRetainedCudaStorage> publication;
 };
 struct DeviceSlot final {
  std::shared_ptr<PublishedFrame> published;
  gpu::DeviceDmaPool::Lease writing;
  [[nodiscard]] capture::Status reserve_conversion(gpu::DeviceDmaPool*, VisualExtent, gpu::DmaSourceKey, std::uint64_t, std::stop_token, gpu::SourceChannels order = gpu::SourceChannels::Bgr);
  std::shared_ptr<const ScreenCopyTarget::Allocation> target;
  std::atomic<std::uint32_t> state{slot_state_value(SlotState::Free)};
  CUdeviceptr pixels = 0U;
  std::size_t pitch_bytes = 0U;
  cudaStream_t stream = nullptr;
  cudaEvent_t ready = nullptr;
  DeviceFrameMetadata metadata{};
  detail::DeviceFrameGeneration* generation{};
  detail::DeviceFrameAdmission* admission{};
  [[nodiscard]] cudaError_t record_ready() noexcept;
  std::shared_ptr<LiveStateSignal> completed;
  std::stop_token screen_epoch, screen_stop, screen_route;
  std::optional<gpu::CaptureDmaProof> screen_proof;
  std::uint64_t screen_accepted_ns{}, gpu_ready_ns{};
  std::uint32_t index = 0U;
 };
 static void CUDART_CB CompleteUpload(void* context) noexcept;
 static void CUDART_CB CompleteSlot(void* context) noexcept;
 static void ScrubProduct(DeviceSlot& slot) noexcept;
 void publish_slot(DeviceSlot& slot, SlotState published) noexcept;
 [[nodiscard]] DeviceSlot* reserve() noexcept;
 void publish_ready(DeviceSlot&, const ScreenTransferTiming* = nullptr) noexcept;
 void retire_output(CameraTransfers::Credit&) noexcept;
 [[nodiscard]] bool return_host(CameraTransfers::Credit&, cudaError_t status) noexcept;
 void publish_failure(capture::Status failure) const noexcept;
 void observe_drop(capture::SourceArrival, const char* reason) const noexcept;
 void release_resources() noexcept;
 VisualExtent capacity_;
 LivePhysicalCudaContext cuda_{};
 CameraTransfers* camera_;
 performance::CaptureNotificationMeasurement* notification_measurement_{};
 LivePerformanceTracker* performance_;
 gpu::TerminalCudaRetirementOwner retirement_{1};
 gpu::TerminalCudaRetirementLease custody_ = gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<DeviceSlot[]> slots_;
 // One screen transfer owns one issuing event. Keep its slot from submission
 // through fanout acquisition so a newer frame cannot replace a just-confirmed
 // publication. Only the worker changes this pointer.
 DeviceSlot* screen_slot_{};
 std::uint32_t slot_count_ = 0U;
 std::atomic<int> latest_{-1};
 std::atomic<bool> running_{false};
 std::uint64_t newest_sequence_{};
 std::shared_ptr<LiveStateSignal> ready_signal_ = std::make_shared<LiveStateSignal>();
 std::atomic<std::shared_ptr<const FailureListener>> failure_listener_{};
};
}  // namespace mmltk::backend::media::live
