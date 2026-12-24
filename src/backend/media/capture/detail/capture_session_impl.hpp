#pragma once
#include "src/backend/media/capture/video_device_link.h"
#include "arrival_rate_limit.h"
#include "src/common/io/scoped_fd.h"
#include <stop_token>
#include "capture_slot_pool.h"
#include "capture_frame_pages.h"
#include "usb_capture.h"
#include "src/backend/data/image_decoder.h"
#include "src/common/system/capture_worker_role.h"
#include "src/backend/media/capture/capture_session.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include <cuda_runtime_api.h>
#include <linux/videodev2.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
namespace mmltk::backend::media::capture {
namespace capture_internal {
using Clock = std::chrono::steady_clock;
inline constexpr std::uint32_t kPackedRegionFieldLimit = 0xFFFFU;
Status MakeStatus(StatusCode code, std::string message);
void RetainFirstError(Status& target, Status candidate);
Status FinishCaptureFailure(Status first, const Status& retirement, CaptureTransport route, bool admitted, const CaptureConfig& config);
Status MakeErrnoStatus(StatusCode code, const char* label);
Status MakeErrnoStatus(StatusCode code, const char* label, int error_number);
Status MakeCudaStatus(cudaError_t code, const char* label);
int Xioctl(int fd, unsigned long request, void* arg) noexcept;
std::uint64_t PackRegion(const CaptureRegion& region);
CaptureRegion UnpackRegion(std::uint64_t packed);
}  // namespace capture_internal
struct CaptureSession::Impl {
 using SlotPool = capture_internal::CaptureSlotPool;
 enum class CaptureReadyResult : std::uint8_t {
  kFrameReady = 0,
  kIdle,
  kCompletionReady,
  kStopRequested,
  kCameraError,
  kCameraHangup,
 };
 enum class DequeueResult : std::uint8_t {
  kDequeued = 0,
  kNotReady,
  kCameraError,
 };
 enum class CaptureTeardownDisposition : std::uint8_t {
  kRequeueThenStreamOff,
  kOwnerRetainThenStreamOff,
  kNoStreamOrDeviceLost,
 };
 struct CaptureLoopResult {
  CaptureStopKind kind = CaptureStopKind::kRequested;
  Status status{};
  CaptureTeardownDisposition teardown = CaptureTeardownDisposition::kNoStreamOrDeviceLost;
 };
 explicit Impl(CaptureConfig config_in);
 ~Impl();
 CaptureSessionStartResult prepare_start();
 void cancel_prepared_start() noexcept;
 void capture_owner_main();
 Status request_stop(CaptureSessionIdentity identity);
 CaptureSessionIdentity active_identity() const noexcept;
 int stop_terminal_event_fd() const noexcept;
 std::shared_ptr<const CaptureStopTerminal> try_take_stop_terminal() noexcept;
 Status validate_finalize(const std::shared_ptr<const CaptureStopTerminal>& terminal) const;
 void mark_finalized() noexcept;
 bool owner_release_permitted() const noexcept;
 Status set_capture_region(CaptureRegion region);
 CaptureRegion snapshot_capture_region() const;
 CaptureFormatInfo snapshot_format() const;
 SourceCadence cadence() const noexcept { return {source_rate_.load(), negotiated_rate_.load()}; }
 bool running() const noexcept { return running_.load(std::memory_order_acquire); }
 std::uint64_t consumer_drops() const noexcept { return replaced_filled_frames_.load(std::memory_order_relaxed) + active_occupancy_drops_.load(std::memory_order_relaxed); }
 void set_rate_cap(SourceRate);
 Status try_take_filled(FilledCaptureSlotLease* out_lease);
 cudaError_t wait_for_pixels(const FilledCaptureSlotLease&, cudaStream_t) const noexcept;
 Status mark_h2d_completion_pending(const FilledCaptureSlotLease& lease);
 Status return_after_h2d(FilledCaptureSlotLease&& lease) noexcept;
 [[nodiscard]] Status retire_unconfirmed_h2d(FilledCaptureSlotLease&&, cudaError_t) noexcept;
 Status report_failure(CaptureSessionIdentity identity, Status failure) noexcept;
 CaptureStats snapshot_stats() const;
 std::string last_error() const;
 void set_state_listener(std::function<void()> listener);
 void set_filled_frame_listener(std::function<void()> listener);

private:
 Status ValidateConfig() const;
 void ResetRuntimeState();
 CaptureRegion NormalizeRegion(CaptureRegion region) const;
 Status EnsureEventFds();
 Status TeardownSession(CaptureTeardownDisposition teardown, bool last_close_owned);
 void PublishStopTerminal(CaptureLoopResult result);
 void CloseFilledAdmission() noexcept;
 void ReportCameraFault(const std::string& message);
 Status InitializeCuda();
 int DeviceIoctl(unsigned long request, void* argument) noexcept;
 Status OpenDevice();
 Status CloseDevice();
 struct Usb;
 std::shared_ptr<Usb> usb_;
 usb_video_mode usb_mode_{};
 std::optional<data::ImageDecoder> jpeg_;
 common::io::ScopedFd producer_session_;
 std::stop_source producer_stop_;
 CaptureTransport transport_{};
 std::atomic<CaptureTransport> admitted_transport_{};
 std::atomic<unsigned> usb_request_bytes_{};
 std::size_t usb_locked_bytes_{};
 std::atomic<bool> usb_persistent_{}, usb_registered_{};
 Status PrepareUsb(const frameworks::gpu::DeviceExecution&);
 common::system::CaptureUsbFunction UsbFunction() const;
 int UsbFd() const;
 Status StartUsb();
 CaptureLoopResult UsbLoop();
 Status StopUsb();
 Status ReleaseUsb(bool last_close_owned);
 void RetainUsbCudaFailure(cudaError_t cause, std::string message);
 void QuarantinePixels(std::uint32_t slot, cudaError_t failure) noexcept;
 Status ConfigureDevice();
 Status ConfigureCaptureFormat();
 Status ReadMaximumRate(const v4l2_format&, SourceRate*);
 Status ConfigureFrameRateAndBuffers();
 Status ApplyRateCap(SourceRate);
 Status StartStreaming();
 Status StopStreaming();
 Status PrepareSlots();
 Status ReleaseSlots();
 Status QueueAllV4l2Buffers();
 [[nodiscard]] int TryQueueV4l2Buffer(std::uint32_t slot_index) noexcept;
 Status QueueV4l2Buffer(std::uint32_t slot_index, bool record_requeue_failure);
 CaptureReadyResult WaitForCaptureReady();
 DequeueResult TryDequeueBuffer(v4l2_buffer* out, Status* error, std::uint64_t& received_ns);
 void UpdateSequenceStats(std::uint32_t sequence);
 std::optional<std::uint32_t> ResolveHostSlotIndex(const v4l2_buffer& buf) const;
 CaptureLoopResult CaptureLoop();
 CaptureLoopResult StopRequestedResult() const;
 void RetainFirstFailure(CaptureSessionIdentity identity, Status failure) noexcept;
 [[nodiscard]] Status FirstFailure() const;
 Status RequeueCompletedSlots(CaptureTeardownDisposition* teardown);
 Status SettleSlotsBeforeTeardown(CaptureTeardownDisposition* teardown);
 std::optional<CaptureLoopResult> DrainV4l2(std::uint64_t poll_return_ns, bool& published);
 Status HandleDequeuedBuffer(const v4l2_buffer& buf, std::uint64_t received_ns, std::uint64_t poll_return_ns, bool& published);
 [[nodiscard]] SlotPool::Slot* FindLeaseSlot(const FilledCaptureSlotLease&) const noexcept;  // Requires filled_mutex_.
 void NotifyFilledFramePublished();
 void ResetStats();
 void ClearLastError();
 void SetLastError(const std::string& message);
 void NotifyState() const noexcept;
 CaptureConfig config;
 std::atomic<SourceRate> requested_rate_{}, negotiated_rate_{}, source_rate_{};
 SourceRate applied_rate_{};
 bool source_rate_enumerated_{};
 VideoDeviceLink link_;  // Protected by filled_mutex_; sampled at device admission.
 bool bottom_up_{};      // Card BGR row order, protected by filled_mutex_.
 ArrivalRateLimit rate_limit_;
 const std::uint64_t session_id_;
 bool active_readiness_ = false;
 bool userptr_submitted_ = false;
 int fd_ = -1;
 int stop_event_fd_ = -1;
 int terminal_event_fd_ = -1;
 std::atomic<bool> streaming_{false};
 std::uint32_t actual_v4l2_buffer_count_ = 0;
 std::size_t bytes_per_line_ = 0;
 std::size_t size_image_ = 0;
 std::atomic<std::uint32_t> published_host_slots_{};
 std::atomic<std::size_t> published_size_image_{}, published_registered_bytes_{};
 std::atomic<bool> returns_pending_{};
 std::atomic<std::uint32_t> published_width_{0};
 std::atomic<std::uint32_t> published_height_{0};
 std::atomic<std::uint32_t> published_bytes_per_line_{0};
 std::atomic<std::uint32_t> published_pixel_format_{0};
 std::atomic<std::uint32_t> published_colorspace_{0}, published_ycbcr_encoding_{0}, published_quantization_{0}, published_transfer_function_{};
 mutable std::mutex error_mutex_;
 std::string last_error_;
 std::atomic<std::shared_ptr<const std::function<void()>>> state_listener_{};
 std::atomic<std::shared_ptr<const std::function<void()>>> filled_frame_listener_{};
 std::atomic<bool> running_{false};
 std::atomic<bool> shutdown_{false};
 std::atomic<bool> stop_requested_{false};
 std::atomic<bool> camera_fault_{false};
 std::atomic<bool> terminal_published_{false};
 std::atomic<bool> terminal_delivered_{false};
 std::atomic<bool> finalized_{true};
 std::atomic<std::uint64_t> active_generation_{0};
 std::atomic<std::shared_ptr<const CaptureStopTerminal>> terminal_{};
 struct PhysicalFailure final {
  CaptureSessionIdentity identity{};
  Status status{};
 };
 mutable std::mutex failure_mutex_;
 std::optional<PhysicalFailure> first_failure_;
 std::shared_ptr<CaptureStopTerminal> terminal_storage_;
 std::atomic<std::uint64_t> packed_region_{0};
 mutable std::mutex filled_mutex_;
 std::condition_variable settlement_changed_;
 SlotPool slots_;
 capture_internal::CaptureFramePages frame_pages_;
 // Checked-out reads remain valid through shutdown settlement.
 bool lease_slots_available_ = false;
 // CLEANUP-IGNORE: The capture completion descriptor and atomic telemetry are unrelated to Explore render-work vectors.
 int completion_event_fd_ = -1;
 // CLEANUP-IGNORE: Capture I/O telemetry is unrelated to Explore's typed render-work storage.
 std::atomic<std::uint64_t> queued_v4l2_buffers_{0};
 std::atomic<std::uint64_t> dequeued_v4l2_buffers_{0};
 std::atomic<std::uint64_t> bytes_captured_{0};
 std::atomic<std::uint64_t> filled_frames_published_{0};
 std::atomic<std::uint64_t> h2d_frames_admitted_{0};
 std::atomic<std::uint64_t> h2d_frames_completed_{0};
 std::atomic<std::uint64_t> frames_dropped_{0};
 // CLEANUP-IGNORE: Capture drop counters remain independent physical acquisition diagnostics.
 std::atomic<std::uint64_t> usb_corrupt_frames_{};
 std::atomic<std::uint64_t> empty_frames_dropped_{0};
 std::atomic<std::uint64_t> replaced_filled_frames_{0};
 std::atomic<std::uint64_t> active_occupancy_drops_{0};
 std::atomic<std::uint64_t> short_frames_{0};
 std::atomic<std::uint64_t> sequence_gaps_{0};
 std::atomic<std::uint64_t> requeue_failures_{0};
 std::optional<std::uint32_t> last_sequence_;
};
}  // namespace mmltk::backend::media::capture
