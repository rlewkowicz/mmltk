#pragma once
#include "src/backend/media/live/live_capture.h"
#include "src/backend/media/capture/capture_session.h"
#include "src/backend/media/capture/screen_capture_session.h"
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/status.h"
#include "live_slot_state.h"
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
namespace mmltk::backend::media::live {
namespace capture = mmltk::backend::media::capture;
class LiveVideoIngress final {
public:
 using FailureListener = std::function<void(capture::Status)>;
 LiveVideoIngress(capture::CaptureSession* camera, VisualExtent capacity, std::uint32_t slot_count, LivePhysicalCudaContext cuda);
 ~LiveVideoIngress();
 LiveVideoIngress(const LiveVideoIngress&) = delete;
 LiveVideoIngress& operator=(const LiveVideoIngress&) = delete;
 void start() noexcept { running_.store(true); }
 void settle() noexcept;
 [[nodiscard]] bool ingest_camera();
 [[nodiscard]] bool ingest_screen(capture::ScreenFrameLease, ScreenFrameTransfer&, LiveOutputGeometry, LiveFrameId);
 void complete_screen(ScreenFrameTransfer&);
 [[nodiscard]] bool try_acquire_latest(DeviceFrameView* output);
 void release(std::uint32_t slot) noexcept;
 void terminalize(std::uint32_t slot) noexcept;
 void set_ready_listener(std::function<void()> listener);
 void set_failure_listener(FailureListener listener);
 [[nodiscard]] bool running() const noexcept;
 [[nodiscard]] inline std::uint32_t slot_count() const noexcept { return slot_count_; }

private:
 struct AllocationOwner;
 struct DeviceSlot final {
  std::shared_ptr<AllocationOwner> storage;
  std::shared_ptr<const ScreenCopyTarget::Allocation> target;
  std::atomic<std::uint32_t> state{slot_state_value(SlotState::Free)};
  capture::FilledCaptureSlotLease lease{};
  CUdeviceptr pixels = 0U;
  std::size_t pitch_bytes = 0U;
  cudaStream_t stream = nullptr;
  cudaEvent_t ready = nullptr;
  DeviceFrameMetadata metadata{};
  LiveVideoIngress* owner = nullptr;
  std::uint32_t index = 0U;
 };
 static void CUDART_CB CompleteSlot(void* context) noexcept;
 static void ScrubProduct(DeviceSlot& slot) noexcept;
 void publish_slot(DeviceSlot& slot, SlotState published) noexcept;
 [[nodiscard]] DeviceSlot* reserve() noexcept;
 void complete(DeviceSlot& slot) noexcept;
 void publish_ready(DeviceSlot&) noexcept;
 void fail_upload(DeviceSlot& slot, cudaError_t failure, capture::Status capture_failure = capture::Status::Ok()) noexcept;
 void publish_failure(capture::Status failure) const noexcept;
 void release_resources() noexcept;
 VisualExtent capacity_;
 LivePhysicalCudaContext cuda_{};
 capture::CaptureSession* camera_;
 std::unique_ptr<DeviceSlot[]> slots_;
 // One screen transfer owns one issuing event. Keep its slot from submission
 // through fanout acquisition so a newer frame cannot replace a just-confirmed
 // publication. Only the worker changes this pointer.
 DeviceSlot* screen_slot_{};
 std::uint32_t slot_count_ = 0U;
 std::atomic<int> latest_{-1};
 std::atomic<bool> running_{false};
 LiveStateSignal ready_signal_;
 std::atomic<std::shared_ptr<const FailureListener>> failure_listener_{};
};
}  // namespace mmltk::backend::media::live
