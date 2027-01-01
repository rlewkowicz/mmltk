#pragma once
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "live_capture.h"
#include "backend/media/capture/capture_session.h"
#include "backend/media/capture/screen_capture_session.h"
#include "backend/media/capture/capture_types.h"
#include "backend/media/capture/status.h"
#include "backend/media/live/gpu/live_slot_state.h"
#include "backend/media/live/timing/live_performance.h"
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
#include <string>
#include "backend/media/live/gpu/live_device_types.h"
#include "backend/media/live/gpu/live_gpu_publication.h"
#include "backend/media/live/detail/live_state_signal.h"
#include "backend/media/video/video_frame_convert.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::backend::media::live::performance {
struct CaptureNotificationMeasurement;
}

namespace mmltk::backend::media::live {
/// Supplies negotiated formats, source sessions and frame leases for Live ingress.
namespace capture = mmltk::backend::media::capture;
struct PhonePicture;

/// Converts admitted camera, desktop or phone input into a latest-frame stream of clean device
/// pixels.
class LiveVideoIngress final {
  struct DeviceSlot;

public:
  /// Shares one fixed camera transfer pool across mutually exclusive graphs, with only the ingress
  /// worker assigning or retiring credits.
  class CameraTransfers final {
  public:
    /// Borrow a negotiated camera session and size reusable transfers from its format, ingress
    /// depth and receiver dimensions.
    CameraTransfers(capture::CaptureSession&, LivePhysicalCudaContext, std::uint32_t ingress_depth,
                    VisualExtent receiver, std::function<void()> wake,
                    gpu::SourceChannels order = gpu::SourceChannels::Bgr);
    /// Detach the wake listener and settle outstanding upload callbacks, retaining the pool on
    /// unconfirmed retirement.
    ~CameraTransfers();
    /// Keep outstanding camera leases under a single transfer pool.
    CameraTransfers(const CameraTransfers&) = delete;
    /// Forbid assignment over credits referenced by conversion work.
    CameraTransfers& operator=(const CameraTransfers&) = delete;
    /// Preserves the negotiated capture layout and transport for this run.
    const capture::CaptureFormatInfo format;

  private:
    /// Tracks one source lease through its last device read and dependent conversion.
    struct Credit {
      /// Retains optional intermediate device storage and upload synchronization.
      std::shared_ptr<LiveRetainedCudaStorage> upload;
      /// Measures the staged camera row stride in bytes.
      std::size_t pitch{};
      /// Keeps the detached notification route available to late upload callbacks.
      std::shared_ptr<LiveStateSignal> wake;
      /// Requests an event check without proving completion of the current upload.
      std::atomic<bool> check_upload{};
      /// Borrows the intermediate upload stream or stays null when the output stream owns the final
      /// source read.
      cudaStream_t staged_upload{};
      /// Names the event recorded after the last staged host-to-device copy for this use.
      cudaEvent_t host_ready{};
      /// Holds the filled capture lease until its final device read is confirmed or retired as
      /// uncertain.
      capture::FilledCaptureSlotLease host;
      /// Identifies the processing graph currently responsible for this transfer.
      LiveVideoIngress* graph{};
      /// Borrows the destination slot until publication or retirement.
      DeviceSlot* output{};

      /// Clear graph and destination references after resolving output ownership.
      void release_output() noexcept {
        output = nullptr;
        graph = nullptr;
      }
    };

    /// Borrows the session accepting completed and unconfirmed source returns.
    capture::CaptureSession& camera;
    /// Supplies transfer command access and shared physical failure reporting.
    LivePhysicalCudaContext cuda;
    /// Preserves camera color conversion and the requested output channel order.
    video::VideoColorConversion color{};
    /// Limits concurrent camera transfers by negotiated read capacity.
    const std::uint32_t depth;
    /// Counts credits with staging buffers, zero for direct USB VRAM capture.
    const std::uint32_t staging_depth;
    /// Reserves terminal custody for an unsettled transfer pool.
    gpu::ReservedCudaRetirement retirement;
    /// Retains stable per-transfer callback targets across processing graph changes.
    std::shared_ptr<Credit[]> credits;
    /// Shares the ingestion wake route across staged uploads.
    std::shared_ptr<LiveStateSignal> signal = std::make_shared<LiveStateSignal>();
    /// Preserves the first failed synchronization and blocks further camera admission.
    cudaError_t unconfirmed = cudaSuccess;
    friend class LiveVideoIngress;
  };

  /// Receives capture failures without controlling slot ownership.
  using FailureListener = std::function<void(capture::Status)>;
  /// Require positive slot count, valid CUDA access and mutually exclusive camera and screen paths,
  /// allowing ordinary events if optional publication storage is refused.
  LiveVideoIngress(CameraTransfers* camera, VisualExtent capacity, std::uint32_t slot_count,
                   LivePhysicalCudaContext cuda, ScreenFrameTransfer* screen_transfer,
                   LivePerformanceTracker* performance = nullptr);
  /// Settle ingress and detach notifications before releasing or quarantining slot storage.
  ~LiveVideoIngress();
  /// Prevent duplicate owners of reusable ingress slots.
  LiveVideoIngress(const LiveVideoIngress&) = delete;
  /// Disallow assignment while external callbacks may reference slot addresses.
  LiveVideoIngress& operator=(const LiveVideoIngress&) = delete;

  /// Open admission for the prepared processing graph.
  void start() noexcept { running_.store(true); }

  /// Close admission, synchronize producers and retire outputs without revoking independent
  /// readers.
  void settle() noexcept;
  /// Process one available camera lease, returning true for a consumed frame even if capacity
  /// pressure dropped it.
  [[nodiscard]] bool ingest_camera(LiveOutputGeometry, std::uint64_t ingress_wake_ns = 0,
                                   std::stop_token stop = {});
  /// Decline inactive, empty, initially cancelled or busy input, returning true once a slot is
  /// reserved even on later refusal.
  [[nodiscard]] bool ingest_screen(capture::ScreenFrameLease, ScreenFrameTransfer&,
                                   LiveOutputGeometry, LiveFrameId, std::stop_token stop = {},
                                   gpu::SourceChannels order = gpu::SourceChannels::Bgr);
  /// Settle a completed desktop transfer and recheck its format, route and admission before
  /// publication.
  void complete_screen(ScreenFrameTransfer&);

  /// Borrow the refusal reason used to switch automatic desktop capture to ordinary transfer.
  [[nodiscard]] const std::string& screen_refusal() const noexcept { return screen_refusal_; }

  /// Retain matching phone surfaces through conversion, dropping mismatched crops or busy input and
  /// throwing on invalid geometry or GPU failure.
  void ingest_phone(const PhonePicture&, LiveOutputGeometry, gpu::SourceChannels);
  /// Release completed phone surfaces and publish their ready device images.
  void complete_phone();
  /// Wait for each assigned camera lease's last host read and return uncertain reads through the
  /// capture retirement path.
  void settle_camera_hosts() noexcept;
  /// Return verified camera reads and publish completed conversions, optionally synchronizing
  /// outstanding outputs.
  void complete_camera(bool finish_outputs = false);
  /// Acquire the newest valid device frame once, returning empty when unavailable or invalid.
  [[nodiscard]] DeviceFrameLease take_latest();
  /// Replace the wake listener signaled by asynchronous transfer completion.
  void set_ready_listener(std::function<void()> listener);
  /// Install or clear the failure callback without invalidating one already in use.
  void set_failure_listener(FailureListener listener);
  /// Check whether this graph is accepting source frames.
  [[nodiscard]] bool running() const noexcept;

  /// Read the fixed number of ingress destinations.
  [[nodiscard]] inline std::uint32_t slot_count() const noexcept { return slot_count_; }

private:
  /// Keeps immutable frame metadata, allocation and publication controls alive for downstream
  /// readers.
  struct PublishedFrame {
    /// Describes clean pixels and their synchronization for a checked-out frame.
    DeviceFrameView view;
    /// Temporarily owns any direct pool read until it moves to the last-reader lease.
    gpu::DmaImageRead source;
    /// Keeps ordinary ingress pixels and synchronization resources alive during reads.
    std::shared_ptr<const void> allocation;
    /// Retains optional device admission words and per-slot producer generations.
    std::shared_ptr<LiveRetainedCudaStorage> publication;
  };

  /// Tracks one conversion destination across source ownership, GPU issue and publication.
  struct DeviceSlot final {
    /// Shares the view and storage whose remaining references determine when reuse is safe.
    std::shared_ptr<PublishedFrame> published;
    /// Holds the decoder surface until asynchronous phone conversion settles.
    std::shared_ptr<const void> phone_surface;
    /// Owns a direct destination grant until publication, cancellation or quarantine.
    gpu::DeviceDmaPool::Lease writing;
    /// Bind a bounded packed destination separate from the original source and decline pressure
    /// without waiting on a logical reader.
    [[nodiscard]] capture::Status reserve_conversion(
        gpu::DeviceDmaPool*, VisualExtent, gpu::DmaSourceKey, std::uint64_t, std::stop_token,
        gpu::SourceChannels order = gpu::SourceChannels::Bgr);
    /// Retains the desktop transfer allocation associated with this destination.
    std::shared_ptr<const ScreenCopyTarget::Allocation> target;
    /// Serializes producer, completion and reader claims on the slot.
    std::atomic<std::uint32_t> state{slot_state_value(SlotState::Free)};
    /// Locates the first output device pixel for this use.
    CUdeviceptr pixels = 0U;
    /// Specifies the clean destination row stride in bytes.
    std::size_t pitch_bytes = 0U;
    /// Orders device conversion, readiness and callback delivery.
    cudaStream_t stream = nullptr;
    /// Signals when all clean pixels are available to dependent streams.
    cudaEvent_t ready = nullptr;
    /// Carries the source and crop facts used to construct the next published view.
    DeviceFrameMetadata metadata{};
    /// Points to the optional per-slot publication written before readiness.
    detail::DeviceFrameGeneration* generation{};
    /// Shares the armed consumer ticket and newest ordinal across producer slots.
    detail::DeviceFrameAdmission* admission{};
    /// Publish the optional generation with short inputs excluded from issue and record the slot
    /// event.
    [[nodiscard]] cudaError_t record_ready() noexcept;
    /// Queue the host completion callback after prior work on this stream.
    [[nodiscard]] cudaError_t enqueue_completion() noexcept;
    /// Record readiness and enqueue completion only if that record succeeds.
    [[nodiscard]] cudaError_t record_and_enqueue() noexcept;
    /// Retains the worker wake route through delayed callback return.
    std::shared_ptr<LiveStateSignal> completed;
    /// Signals expiry of the desktop format generation.
    std::stop_token screen_epoch;
    /// Reflects cancellation of the active desktop operation.
    std::stop_token screen_stop;
    /// Signals withdrawal of the direct desktop route.
    std::stop_token screen_route;

    /// Reject a screen output if any format, route or capture token has stopped.
    [[nodiscard]] bool screen_withdrawn() const noexcept {
      return screen_epoch.stop_requested() || screen_route.stop_requested() ||
             screen_stop.stop_requested();
    }

    /// Retains the direct capture grant for a final currency check before publication.
    std::optional<gpu::CaptureDmaProof> screen_proof;
    /// Records source acceptance in steady-clock nanoseconds for desktop tracing.
    std::uint64_t screen_accepted_ns{};
    /// Records when the stream callback observed completed output in nanoseconds.
    std::uint64_t gpu_ready_ns{};
    /// Identifies the destination within the fixed slot array.
    std::uint32_t index = 0U;
  };

  /// Wake the worker to verify this credit's current upload event before returning host memory.
  static void CUDART_CB CompleteUpload(void* context) noexcept;
  /// Timestamp readiness and notify the owner after claiming completion of a device upload.
  static void CUDART_CB CompleteSlot(void* context) noexcept;
  /// Clear old metadata and phone references and drop a direct source only when exclusively owned.
  static void ScrubProduct(DeviceSlot& slot) noexcept;
  /// Resolve outstanding write grants and publish the slot disposition, quarantining unconfirmed
  /// pool access.
  void publish_slot(DeviceSlot& slot, SlotState published) noexcept;
  /// Reuse returned readers first, then reserve free or replaceable slots and account for displaced
  /// frames.
  [[nodiscard]] DeviceSlot* reserve() noexcept;
  /// Publish only newer, eligible completed frames and withdraw the prior unclaimed offer.
  void publish_ready(DeviceSlot&, const ScreenTransferTiming* = nullptr) noexcept;
  /// Synchronize a camera output, preserving unconfirmed access before releasing its transfer
  /// association.
  void retire_output(CameraTransfers::Credit&) noexcept;
  /// Settle source reads before retiring a failed camera destination.
  void settle_failed_submission(CameraTransfers::Credit&) noexcept;
  /// Return a confirmed capture lease or report uncertain physical retirement, forwarding any
  /// source error.
  [[nodiscard]] bool return_host(CameraTransfers::Credit&, cudaError_t status) noexcept;
  /// Deliver a non-success status to the current listener while containing listener exceptions.
  void publish_failure(capture::Status failure) const noexcept;
  /// Record a settled automatic desktop refusal for fallback or propagate an error for a mandatory
  /// route.
  void refuse_direct(DeviceSlot&, capture::Status) noexcept;
  /// Trace source identity, slot occupancy and credit pressure for an ingress drop.
  void observe_drop(capture::SourceArrival, const char* reason) const noexcept;
  /// Settle remaining work, detach wakeups and preserve terminal slot storage on cleanup failure.
  void release_resources() noexcept;
  /// Bounds clean output allocations in pixels across the processing graph.
  VisualExtent capacity_;
  /// Carries the run's device selection and retirement authority.
  LivePhysicalCudaContext cuda_{};
  /// Optionally borrows the negotiated transfer pool shared with other camera graphs.
  CameraTransfers* camera_;
  /// Borrows optional camera notification timing instrumentation.
  performance::CaptureNotificationMeasurement* notification_measurement_{};
  /// Collects capture latency and ingress drop observations when configured.
  LivePerformanceTracker* performance_;
  /// Reserves custody for unresolved slot allocations and callbacks.
  gpu::ReservedCudaRetirement retirement_;
  /// Keeps device slots at stable addresses through producer completion.
  std::shared_ptr<DeviceSlot[]> slots_;
  /// Pins the single issuing desktop slot through fanout acquisition so a newer frame cannot
  /// replace a confirmed result.
  DeviceSlot* screen_slot_{};
  /// Allows ordinary desktop fallback after a recoverable direct-route refusal.
  bool automatic_direct_{};
  /// Preserves the desktop refusal explanation for the physical owner.
  std::string screen_refusal_;
  /// Counts decoder surfaces currently borrowed by phone conversions.
  unsigned phone_conversions_{};
  /// Limits simultaneous destination reservations and indexes the slot array.
  std::uint32_t slot_count_ = 0U;
  /// Identifies the latest published position or minus one after withdrawal.
  std::atomic<int> latest_{-1};
  /// Gates ingestion and publication across processing graph changes.
  std::atomic<bool> running_{false};
  /// Rejects out-of-order completions at or below the last published sequence.
  std::uint64_t newest_sequence_{};
  /// Shares completion notifications with all destination callbacks.
  std::shared_ptr<LiveStateSignal> ready_signal_ = std::make_shared<LiveStateSignal>();
  /// Publishes a replaceable shared failure handler for concurrent notifications.
  std::atomic<std::shared_ptr<const FailureListener>> failure_listener_{};
};
}  // namespace mmltk::backend::media::live
