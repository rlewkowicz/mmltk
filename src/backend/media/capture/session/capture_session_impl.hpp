#pragma once
#include "backend/media/capture/video_device_link.h"
#include "backend/media/capture/detail/arrival_rate_limit.h"
#include "common/io/scoped_fd.h"
#include <stop_token>
#include "capture_slot_pool.h"
#include "capture_frame_pages.h"
#include "backend/media/capture/detail/usb_capture.h"
#include "backend/data/image_decoder.h"
#include "common/system/capture_worker_role.h"
#include "backend/media/capture/capture_session.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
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
#include <type_traits>
#include <utility>
#include "backend/media/capture/capture_types.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::media::capture {
namespace capture_internal {
/// Steady clock used for monotonic capture and delivery observations.
using Clock = std::chrono::steady_clock;
/// Largest value encodable in one sixteen-bit capture region field.
inline constexpr std::uint32_t kPackedRegionFieldLimit = 0xFFFFU;
/// Construct a capture status from its category and owned explanation.
Status MakeStatus(StatusCode code, std::string message);
/// Keep the earliest error while allowing later retirement steps to run.
void RetainFirstError(Status& target, Status candidate);
/// Preserves the initial cause, appends distinct direct-route retirement errors and reports
/// admission and restoration to the failure observer.
Status FinishCaptureFailure(Status first, const Status& retirement, CaptureTransport route,
                            bool admitted, const CaptureConfig& config);
/// Describe the current errno using the supplied operation label and status category.
Status MakeErrnoStatus(StatusCode code, const char* label);
/// Format a saved error number even if intervening calls changed errno.
Status MakeErrnoStatus(StatusCode code, const char* label, int error_number);
/// Attach the CUDA runtime’s explanation to a capture operation failure.
Status MakeCudaStatus(cudaError_t code, const char* label);
/// Retry an interrupted ioctl and return the underlying result.
int Xioctl(int fd, unsigned long request, void* arg) noexcept;
/// Pack four normalized sixteen-bit pixel fields into one atomic region value.
std::uint64_t PackRegion(const CaptureRegion& region);
/// Decode a packed region into origin and extent in source pixels.
CaptureRegion UnpackRegion(std::uint64_t packed);

/// Maintains lock-free numeric capture statistics and accounts for publication outcomes.
class CaptureCounters {
  /// Provides the slot outcomes used to classify delivered and displaced frames.
  using SlotPool = CaptureSlotPool;

public:
  /// Read all numeric counters individually, leaving run state to the session.
  [[nodiscard]] CaptureStats SnapshotCounters() const {
    CaptureStats stats{};
    VisitCounters([&](auto member, AtomicCounter counter) {
      stats.*member = counter.load(std::memory_order_acquire);
    });
    return stats;
  }

  /// Coalesces successful USB publications into one notification per drain. Wake the consumer after
  /// releasing all publication locks.
  class UsbDrain final {
  public:
    /// Borrow the session’s counters for the lifetime of the drain accumulator.
    explicit UsbDrain(CaptureCounters& counters) : counters_(counters) {}

    /// Classify one publication and remember whether a wakeup is needed.
    void account(SlotPool::Publication outcome, CaptureTransport transport) {
      pending_ |= counters_.AccountPublication(outcome, transport, [] {});
    }

    /// Check whether this drain produced any consumable image.
    [[nodiscard]] bool pending() const noexcept { return pending_; }

    /// After releasing publication locks, clears the pending flag and issues one wakeup if any
    /// frame was published.
    void finish(auto notify) {
      if (std::exchange(pending_, false))
        notify();
    }

  private:
    /// Session counters updated for every publication attempt.
    CaptureCounters& counters_;
    /// Latches successful delivery until the consumer has been notified.
    bool pending_{};
  };

protected:
  /// Atomic reference to an aligned numeric field of the statistics record.
  using AtomicCounter = std::atomic_ref<std::uint64_t>;
  static_assert(AtomicCounter::is_always_lock_free &&
                AtomicCounter::required_alignment <= alignof(std::uint64_t));

  /// Borrow the selected numeric counter for concurrent operations.
  [[nodiscard]] AtomicCounter Counter(std::uint64_t CaptureStats::* member) const noexcept {
    return AtomicCounter{counters_.*member};
  }

  /// Visit each reflected numeric statistic with its member pointer and atomic reference.
  void VisitCounters(auto visit) const {
    frameworks::reflection::visit_materialized_members<CaptureStats>([&]<class Field>(const auto&) {
      if constexpr (std::is_same_v<typename Field::member_type, bool>) {
        static_assert(Field::pointer == &CaptureStats::running);
      } else {
        static_assert(std::is_same_v<typename Field::member_type, std::uint64_t>);
        visit(Field::pointer, Counter(Field::pointer));
      }
    });
  }

  /// Recognize outcomes that make a fresh image available to consumers.
  static constexpr bool Publishes(SlotPool::Publication outcome) noexcept {
    return outcome == SlotPool::Publication::Accepted || outcome == SlotPool::Publication::Replaced;
  }

  /// Update drop and delivery counters, tracing only published images and returning whether to
  /// notify.
  [[nodiscard]] bool AccountPublication(SlotPool::Publication outcome, CaptureTransport transport,
                                        auto trace) {
    /// Provides the disposition names used to distinguish replacement, occupancy and failed
    /// handoffs.
    using enum SlotPool::Publication;
    if (outcome == Failed)
      return false;
    const bool v4l2 = transport == CaptureTransport::V4l2;
    if (outcome != Accepted) {
      // USB counts the loss first. V4L2 makes the specific cause visible first.
      if (!v4l2)
        ++Counter(&CaptureStats::frames_dropped);
      ++Counter(outcome == Occupied ? &CaptureStats::active_occupancy_drops
                                    : &CaptureStats::replaced_filled_frames);
      if (v4l2)
        ++Counter(&CaptureStats::frames_dropped);
    }
    if (!Publishes(outcome))
      return false;
    trace();
    Counter(&CaptureStats::filled_frames_published)
        .fetch_add(1, v4l2 ? std::memory_order_relaxed : std::memory_order_seq_cst);
    return true;
  }

private:
  /// Underlying statistic values accessed through atomic references.
  mutable CaptureStats counters_{};
};
}  // namespace capture_internal

/// Shared camera run state coordinating one producer thread with asynchronous consumers.
struct CaptureSession::Impl : private capture_internal::CaptureCounters {
  /// Per-run slot manager responsible for publication and exclusive read custody.
  using SlotPool = capture_internal::CaptureSlotPool;
  /// Readiness outcome directing the next owner loop operation.
  enum class CaptureReadyResult : std::uint8_t {
    /// The camera descriptor offers frame data or priority input.
    kFrameReady = 0,
    /// Supervised nonblocking polling found no pending work.
    kIdle,
    /// A completed read or changed rate request requires owner service.
    kCompletionReady,
    /// A wakeup confirmed that shutdown was requested.
    kStopRequested,
    /// A camera or descriptor operation prevented further acquisition.
    kCameraError,
    /// The camera descriptor hung up or became invalid.
    kCameraHangup,
  };
  /// Result of a single nonblocking driver dequeue.
  enum class DequeueResult : std::uint8_t {
    /// A completed user buffer and its receipt time are available.
    kDequeued = 0,
    /// The driver has no additional buffers to return on this drain.
    kNotReady,
    /// A dequeue error requires acquisition to stop.
    kCameraError,
  };
  /// Specifies the safe driver operations remaining after capture exits.
  enum class CaptureTeardownDisposition : std::uint8_t {
    /// Return settled slots to the driver before ending the stream.
    kRequeueThenStreamOff,
    /// Keep returned slots under owner control until stream-off.
    kOwnerRetainThenStreamOff,
    /// Skip stream-off when streaming never began or the device disappeared.
    kNoStreamOrDeviceLost,
  };

  /// Combines the capture exit cause with its required teardown path.
  struct CaptureLoopResult {
    /// Classification reported to the terminal consumer.
    CaptureStopKind kind = CaptureStopKind::kRequested;
    /// Error that caused acquisition to end, if any.
    Status status{};
    /// Policy determining whether buffer requeue and stream-off remain safe.
    CaptureTeardownDisposition teardown = CaptureTeardownDisposition::kNoStreamOrDeviceLost;
  };

  /// Store configuration and allocate a session identity shared across restarts.
  explicit Impl(CaptureConfig config_in);
  /// Release state after the owning thread has completed its retirement responsibilities.
  ~Impl();
  /// Validate run parameters, prepare wakeups and reserve a fresh generation before thread
  /// creation.
  CaptureSessionStartResult prepare_start();
  /// Close admission and mark the prepared generation finalized if thread creation fails.
  void cancel_prepared_start() noexcept;
  /// Initialize the selected route, run capture and publish the terminal after ordered cleanup.
  void capture_owner_main();
  /// Validate the current generation and signal producer shutdown, retaining any wakeup failure.
  Status request_stop(CaptureSessionIdentity identity);
  /// Pair the stable session ID with the current atomic generation.
  CaptureSessionIdentity active_identity() const noexcept;
  /// Borrow the descriptor signaled once the owner has published its terminal.
  int stop_terminal_event_fd() const noexcept;
  /// Claim the published result exactly once and drain its readiness signal.
  std::shared_ptr<const CaptureStopTerminal> try_take_stop_terminal() noexcept;
  /// Require the authoritative terminal of the current unfinalized run before joining.
  Status validate_finalize(const std::shared_ptr<const CaptureStopTerminal>& terminal) const;
  /// Release mutable terminal storage and permit another start after a successful join.
  void mark_finalized() noexcept;
  /// Permit detachment of a joinable owner only after terminal publication.
  bool owner_release_permitted() const noexcept;
  /// Normalize the requested rectangle and replace all four fields atomically.
  Status set_capture_region(CaptureRegion region);
  /// Read the last packed region without taking the publication lock.
  CaptureRegion snapshot_capture_region() const;
  /// Assemble a synchronized format snapshot including resolved route and slot capacity.
  CaptureFormatInfo snapshot_format() const;

  /// Sample the source and negotiated frequencies from their atomic records.
  SourceCadence cadence() const noexcept { return {source_rate_.load(), negotiated_rate_.load()}; }

  /// Read whether device acquisition has entered its running state.
  bool running() const noexcept { return running_.load(std::memory_order_acquire); }

  /// Sum displacement and active occupancy losses observed by the consumer path.
  std::uint64_t consumer_drops() const noexcept {
    return Counter(&CaptureStats::replaced_filled_frames).load(std::memory_order_relaxed) +
           Counter(&CaptureStats::active_occupancy_drops).load(std::memory_order_relaxed);
  }

  /// Normalize and exchange the requested ceiling, signaling the owner on change.
  void set_rate_cap(SourceRate);
  /// Check out the pending publication into an empty lease while admission remains open.
  Status try_take_filled(FilledCaptureSlotLease* out_lease);
  /// Validate the publication and apply any outstanding USB writer dependency to the supplied
  /// stream.
  cudaError_t wait_for_pixels(const FilledCaptureSlotLease&, cudaStream_t) const noexcept;
  /// Change the exact active slot to pending completion once, rejecting a stale publication.
  Status mark_h2d_completion_pending(const FilledCaptureSlotLease& lease);
  /// Settle an active or pending read and signal the owner to recycle the consumed slot.
  Status return_after_h2d(FilledCaptureSlotLease&& lease) noexcept;
  /// Mark unsafe storage for quarantine before surrendering the lease and waking shutdown.
  [[nodiscard]] Status retire_unconfirmed_h2d(FilledCaptureSlotLease&&, cudaError_t) noexcept;
  /// Retain the first active-run failure, close admission and wake the owner through both event
  /// paths.
  Status report_failure(CaptureSessionIdentity identity, Status failure) noexcept;
  /// Combine the numeric counter sample with the current running indication.
  CaptureStats snapshot_stats() const;
  /// Copy the last recorded error while holding its synchronization lock.
  std::string last_error() const;
  /// Installs or clears a shared state callback without invalidating an invocation already in
  /// progress.
  void set_state_listener(std::function<void()> listener);
  /// Replace the publication observer without invalidating outstanding callback references.
  void set_filled_frame_listener(std::function<void()> listener);

private:
  /// Reject empty or oversized dimensions, a zero rate denominator or a zero buffer request.
  Status ValidateConfig() const;
  /// Reset device and publication state before handing a fresh run to the owner.
  void ResetRuntimeState();
  /// Clamp the selection to the admitted image or return an empty rectangle before negotiation.
  CaptureRegion NormalizeRegion(CaptureRegion region) const;
  /// Create missing nonblocking stop, terminal and completion descriptors, preserving existing
  /// ones.
  Status EnsureEventFds();
  /// Retire transport, device and slots while quarantining any unproved user-pointer queue release.
  Status TeardownSession(CaptureTeardownDisposition teardown, bool last_close_owned);
  /// Freeze the run outcome and final counters once, then signal waiting owners and listeners.
  void PublishStopTerminal(CaptureLoopResult result);
  /// Stop producer work and close the gate to new consumer leases.
  void RequestProducerStop() noexcept;
  /// Latch a camera fault, publish its diagnostic and wake the acquisition loop.
  void ReportCameraFault(const std::string& message);
  /// Select the configured CUDA ordinal and initialize the runtime on the owner thread.
  Status InitializeCuda();
  /// Dispatch camera controls through the configured device provider or the system ioctl.
  int DeviceIoctl(unsigned long request, void* argument) noexcept;
  /// Open the video node for nonblocking capture and distinguish denied access from an unavailable
  /// camera.
  Status OpenDevice();
  /// Invalidate the stored descriptor before closing it and propagate any close failure.
  Status CloseDevice();
  struct Usb;
  /// Keeps prepared USB workers and storage alive until transport retirement.
  std::shared_ptr<Usb> usb_;
  /// Selected descriptor mode and interval constraints for direct USB input.
  usb_video_mode usb_mode_{};
  /// Per-session decoder for expanding MJPEG into the slot’s BGR tail.
  std::optional<data::ImageDecoder> jpeg_;
  /// Owned producer descriptor transferred to direct VRAM capture on activation.
  common::io::ScopedFd producer_session_;
  /// Cancellation source for interrupting the active acquisition path.
  std::stop_source producer_stop_;
  /// Camera route under negotiation on the owner thread.
  CaptureTransport transport_{};
  /// Resolved transport published to concurrent format readers.
  std::atomic<CaptureTransport> admitted_transport_{};
  /// Byte capacity of one admitted USB transfer request.
  std::atomic<unsigned> usb_request_bytes_{};
  /// Counts locked USB request storage or the resident VRAM control ledger in bytes for worker
  /// placement.
  std::size_t usb_locked_bytes_{};
  /// Reports use of persistent USB transfer storage.
  std::atomic<bool> usb_persistent_{};
  /// Records whether the transfer ring is available for direct CUDA reads.
  std::atomic<bool> usb_registered_{};
  /// Create and prepare a USB acquisition owner with the selected GPU execution placement.
  Status PrepareUsb(const frameworks::gpu::DeviceExecution&);
  /// Return the control and streaming function identity for worker placement.
  common::system::CaptureUsbFunction UsbFunction() const;
  /// Borrow the opened USB descriptor while the direct owner is installed.
  int UsbFd() const;
  /// Commit and activate the prepared direct capture route.
  Status StartUsb();
  /// Service direct requests, worker failures, rate changes and returned reads until shutdown.
  CaptureLoopResult UsbLoop();
  /// Stop USB submissions and settle the transport’s writer work.
  Status StopUsb();
  /// Retire USB storage using the available close authority and release the owner reference.
  Status ReleaseUsb(bool last_close_owned);
  /// Record CUDA failure for storage retirement and preserve the first run diagnostic.
  void RetainUsbCudaFailure(cudaError_t cause, std::string message);
  /// Quarantine the affected host page or direct USB storage according to the active route.
  void QuarantinePixels(std::uint32_t slot, cudaError_t failure) noexcept;
  /// Inspect the requested camera and negotiate the usable transport, input timing and output
  /// format.
  Status ConfigureDevice();
  /// Select and validate a supported image layout against driver and USB descriptor limits.
  Status ConfigureCaptureFormat();
  /// Enumerate supported frame periods and return the highest usable rate when available.
  Status ReadMaximumRate(const v4l2_format&, SourceRate*);
  /// Negotiate cadence and establish the actual buffer count for slot allocation.
  Status ConfigureFrameRateAndBuffers();
  /// Request a feasible driver interval and configure ingress filtering for residual rate limits.
  Status ApplyRateCap(SourceRate);
  /// Begin driver streaming, marking the stream active only after success.
  Status StartStreaming();
  /// End active driver streaming and return any stream-off failure.
  Status StopStreaming();
  /// Create the run’s slot layout and allocate host pages and an optional decoder for V4L2.
  Status PrepareSlots();
  /// Retire decoder and pinned pages before clearing the slot table under lock.
  Status ReleaseSlots();
  /// Submit every configured user buffer, stopping at the first failed submission.
  Status QueueAllV4l2Buffers();
  /// Queue the wire prefix for one slot and return an errno value without throwing.
  [[nodiscard]] int TryQueueV4l2Buffer(std::uint32_t slot_index) noexcept;
  /// Submit a slot or retain it on failure, optionally accounting and reporting a failed requeue.
  Status QueueV4l2Buffer(std::uint32_t slot_index, bool record_requeue_failure);
  /// Poll camera and wakeup descriptors, blocking only outside supervised placement.
  CaptureReadyResult WaitForCaptureReady();
  /// Dequeue one USERPTR buffer and timestamp successful receipt in steady-clock nanoseconds.
  DequeueResult TryDequeueBuffer(v4l2_buffer* out, Status* error, std::uint64_t& received_ns);
  /// Count skipped driver sequence values and remember the latest observation.
  void UpdateSequenceStats(std::uint32_t sequence);
  /// Matches the returned USERPTR address and exact wire length, scanning the pool if the driver
  /// index disagrees.
  std::optional<std::uint32_t> ResolveHostSlotIndex(const v4l2_buffer& buf) const;
  /// Run the V4L2 readiness loop until cancellation, device loss or an owner error.
  CaptureLoopResult CaptureLoop();
  /// Classify a stop as an owner failure when a physical fault preceded the request.
  CaptureLoopResult StopRequestedResult() const;
  /// Latch one physical failure for the specified active generation under the failure lock.
  void RetainFirstFailure(CaptureSessionIdentity identity, Status failure) noexcept;
  /// Copy the earliest physical failure, returning success if none was observed.
  [[nodiscard]] Status FirstFailure() const;
  /// Return completed buffers when allowed and downgrade teardown to owner retention on requeue
  /// failure.
  Status RequeueCompletedSlots(CaptureTeardownDisposition* teardown);
  /// Withdraw pending delivery and wait for all active or quarantining reads to settle before
  /// release.
  Status SettleSlotsBeforeTeardown(CaptureTeardownDisposition* teardown);
  /// Drain ready driver buffers, reporting publication and optionally a terminal loop outcome.
  std::optional<CaptureLoopResult> DrainV4l2(std::uint64_t poll_return_ns, bool& published);
  /// Validate and decode or pad the returned image, then publish or recycle its slot.
  Status HandleDequeuedBuffer(const v4l2_buffer& buf, std::uint64_t received_ns,
                              std::uint64_t poll_return_ns, bool& published);
  /// Find the matching active slot under the publication lock, leaving sequence validation to the
  /// caller.
  [[nodiscard]] SlotPool::Slot* FindLeaseSlot(
      const FilledCaptureSlotLease&) const noexcept;  // Requires filled_mutex_.
  /// Invoke the current publication callback without allowing its exceptions to escape.
  void NotifyFilledFramePublished();
  /// Clear the reflected numeric counters for a newly admitted run.
  void ResetStats();
  /// Remove the retained error and notify listeners only if it changed.
  void ClearLastError();
  /// Replace the diagnostic under lock and publish a state wakeup on change.
  void SetLastError(const std::string& message);
  /// Invoke the retained state callback while isolating the owner from callback exceptions.
  void NotifyState() const noexcept;
  /// Run configuration including device access, route evidence and observer callbacks.
  CaptureConfig config;
  /// Latest normalized rate ceiling requested by the consumer.
  std::atomic<SourceRate> requested_rate_{};
  /// Producer frequency obtained from the latest successful negotiation.
  std::atomic<SourceRate> negotiated_rate_{};
  /// Source frequency observed before limiting delivery.
  std::atomic<SourceRate> source_rate_{};
  /// Last rate request applied by the acquisition owner.
  SourceRate applied_rate_{};
  /// Indicates whether enumeration supplied a source limit for USB negotiation.
  bool source_rate_enumerated_{};
  /// Holds the negotiated image and color layout fixed through teardown with admission and
  /// snapshots under the publication lock.
  CaptureFormatInfo format_{};
  /// Bus identity and speed observed for the selected camera.
  VideoDeviceLink link_;  // Protected by filled_mutex_; sampled at device admission.
  /// Indicates that the acquired image is stored bottom row first.
  bool bottom_up_{};  // Card BGR row order, protected by filled_mutex_.
  /// Owner-side schedule for sources unable to provide the desired cadence.
  ArrivalRateLimit rate_limit_;
  /// Process-unique session token, zero if the identity space was exhausted.
  const std::uint64_t session_id_;
  /// Selects supervised readiness polling and direct acquisition support.
  bool active_readiness_ = false;
  /// Tracks whether a USERPTR queue release must be established before freeing pages.
  bool userptr_submitted_ = false;
  /// Owned camera descriptor, negative while the device is closed.
  int fd_ = -1;
  /// Event descriptor waking acquisition on stop or device fault.
  common::io::ScopedFd stop_event_fd_;
  /// Stable event descriptor notifying the consumer of terminal publication.
  common::io::ScopedFd terminal_event_fd_;
  /// Event descriptor waking the owner for returned slots and rate updates.
  common::io::ScopedFd completion_event_fd_;
  /// Tracks whether transport streaming has been activated.
  std::atomic<bool> streaming_{false};
  /// Granted slot count used to size the capture pool.
  std::uint32_t actual_v4l2_buffer_count_ = 0;
  /// Published lease capacity used in format snapshots.
  std::atomic<std::uint32_t> published_host_slots_{};
  /// Registered bytes per slot exposed to format observers.
  std::atomic<std::size_t> published_registered_bytes_{};
  /// Coalesces completed consumer read notifications for the owner.
  std::atomic<bool> returns_pending_{};
  /// Protects the externally visible capture diagnostic.
  mutable std::mutex error_mutex_;
  /// Most recently retained error text for this session.
  std::string last_error_;
  /// Atomically replaceable callback for capture state changes.
  std::atomic<std::shared_ptr<const std::function<void()>>> state_listener_{};
  /// Shared callback for publication and terminal wakeups.
  std::atomic<std::shared_ptr<const std::function<void()>>> filled_frame_listener_{};
  /// Whether producer startup has reached the running state.
  std::atomic<bool> running_{false};
  /// Closes acquisition of additional consumer reads during retirement.
  std::atomic<bool> shutdown_{false};
  /// Indicates an owner shutdown request for the current generation.
  std::atomic<bool> stop_requested_{false};
  /// Distinguishes a camera fault wakeup from ordinary cancellation.
  std::atomic<bool> camera_fault_{false};
  /// Indicates that the complete immutable stop result is available.
  std::atomic<bool> terminal_published_{false};
  /// Ensures a published terminal can be claimed only once.
  std::atomic<bool> terminal_delivered_{false};
  /// Records completion of owner finalization before reuse.
  std::atomic<bool> finalized_{true};
  /// Monotonic run token distinguishing stale leases and stop requests.
  std::atomic<std::uint64_t> active_generation_{0};
  /// Shared immutable outcome used to authenticate the final join.
  std::atomic<std::shared_ptr<const CaptureStopTerminal>> terminal_{};

  /// Binds a physical error to the run that observed it.
  struct PhysicalFailure final {
    /// Run identity guarding against cross-generation fault attribution.
    CaptureSessionIdentity identity{};
    /// Complete error detail preserved for terminal selection.
    Status status{};
  };

  /// Serializes reports competing to record the first physical failure.
  mutable std::mutex failure_mutex_;
  /// Optional earliest retained cause of a physical stop.
  std::optional<PhysicalFailure> first_failure_;
  /// Preallocated outcome filled by the owner before immutable publication.
  std::shared_ptr<CaptureStopTerminal> terminal_storage_;
  /// Atomic representation of the normalized pixel rectangle.
  std::atomic<std::uint64_t> packed_region_{0};
  /// Serializes slot transitions, consumer checkout and shared format snapshots.
  mutable std::mutex filled_mutex_;
  /// Wakes retirement when the outstanding read count changes.
  std::condition_variable settlement_changed_;
  /// Slot table mapping physical buffers to their current read obligations.
  SlotPool slots_;
  /// Owns local pinned pages for capture, staging and optional decoded tails.
  capture_internal::CaptureFramePages frame_pages_;
  /// Keeps checked-out reads valid during shutdown until all outstanding leases settle.
  bool lease_slots_available_ = false;
  /// Previous driver sequence number used to identify missing frames.
  std::optional<std::uint32_t> last_sequence_;
};
}  // namespace mmltk::backend::media::capture
