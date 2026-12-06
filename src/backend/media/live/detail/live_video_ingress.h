#pragma once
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
#include <mutex>
#include <string>
#include "live_device_types.h"
#include "live_state_signal.h"
#include "src/backend/media/video/video_frame_convert.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
namespace mmltk::backend::media::live {
namespace capture = mmltk::backend::media::capture;
class LiveVideoIngress final {
public:
 using FailureListener = std::function<void(capture::Status)>;
 LiveVideoIngress(
  capture::CaptureSession* camera, VisualExtent capacity, std::uint32_t slot_count, LivePhysicalCudaContext cuda, ScreenFrameTransfer* screen_transfer, LivePerformanceTracker* performance = nullptr);
 ~LiveVideoIngress();
 LiveVideoIngress(const LiveVideoIngress&) = delete;
 LiveVideoIngress& operator=(const LiveVideoIngress&) = delete;
 void start() noexcept { running_.store(true); }
 void settle() noexcept;
 [[nodiscard]] bool ingest_camera(LiveOutputGeometry);
 [[nodiscard]] bool ingest_screen(capture::ScreenFrameLease, ScreenFrameTransfer&, LiveOutputGeometry, LiveFrameId);
 void complete_screen(ScreenFrameTransfer&);
 void complete_camera();
 [[nodiscard]] DeviceFrameLease take_latest();
 void set_ready_listener(std::function<void()> listener);
 void set_failure_listener(FailureListener listener);
 [[nodiscard]] bool running() const noexcept;
 [[nodiscard]] inline std::uint32_t slot_count() const noexcept { return slot_count_; }

private:
 struct PublishedFrame {
  DeviceFrameView view;
  std::shared_ptr<const void> allocation;
 };
 struct DeviceSlot final {
  std::shared_ptr<PublishedFrame> published;
  std::shared_ptr<LiveRetainedCudaStorage> storage;
  std::shared_ptr<LiveRetainedCudaStorage> staging;
  std::size_t staging_pitch = 0U;
  std::shared_ptr<const ScreenCopyTarget::Allocation> target;
  std::atomic<std::uint32_t> state{slot_state_value(SlotState::Free)};
  capture::FilledCaptureSlotLease lease{};
  CUdeviceptr pixels = 0U;
  std::size_t pitch_bytes = 0U;
  cudaStream_t stream = nullptr;
  cudaEvent_t ready = nullptr;
  DeviceFrameMetadata metadata{};
  std::shared_ptr<LiveStateSignal> completed;
  std::uint64_t screen_accepted_ns{}, gpu_ready_ns{};
  std::uint32_t index = 0U;
 };
 static void CUDART_CB CompleteSlot(void* context) noexcept;
 static void ScrubProduct(DeviceSlot& slot) noexcept;
 void publish_slot(DeviceSlot& slot, SlotState published) noexcept;
 [[nodiscard]] DeviceSlot* reserve() noexcept;
 void publish_ready(DeviceSlot&, const ScreenTransferTiming* = nullptr) noexcept;
 void fail_upload(DeviceSlot& slot, cudaError_t failure, capture::Status capture_failure = capture::Status::Ok()) noexcept;
 void publish_failure(capture::Status failure) const noexcept;
 void release_resources() noexcept;
 VisualExtent capacity_;
 LivePhysicalCudaContext cuda_{};
 capture::CaptureSession* camera_;
 LivePerformanceTracker* performance_;
 video::VideoColorConversion camera_color_{};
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
 std::mutex publication_mutex_;
 std::uint64_t newest_sequence_{};
 std::shared_ptr<LiveStateSignal> ready_signal_ = std::make_shared<LiveStateSignal>();
 std::atomic<std::shared_ptr<const FailureListener>> failure_listener_{};
};
}  // namespace mmltk::backend::media::live
