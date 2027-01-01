#pragma once
#include "ingress/live_capture.h"
#include "live_session_controller.h"
#include "overlay/manual_overlay_document.h"
#include "live_types.h"
#include "backend/media/capture/capture_session.h"
#include "backend/media/capture/status.h"
#include "frameworks/gpu/cuda/resource_owner_command_authority.h"
#include "analysis/live_analyzer_worker.h"
#include "timing/live_performance.h"
#include "live_region.h"
#include "ingress/phone_capture.h"
#include "ingress/screen_frame_transfer.h"
#include "backend/media/capture/screen_capture_session.h"
#include <functional>
#include "gpu/live_device_types.h"
#include "ingress/live_raw_frame_cache.h"
#include "overlay/live_manual_overlay_worker.h"
#include "ingress/live_video_ingress.h"
#include "workspace_frame_signal.h"
#include <stop_token>
#include <cuda_runtime_api.h>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>
#include "drawing/detail/live_compositor_owner.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "live_output_callback_lifetime.h"
#include "gpu/live_physical_retirement.h"

namespace mmltk::backend::media::live {
/// Owns the Live data plane from capture admission through output lease retirement.
class LiveMediaDataPlane::Impl final {
public:
  /// Validate placement and storage limits and connect analyzer notifications to session
  /// publication.
  explicit Impl(LiveDataPlaneConfig config);
  /// Stop accepting new samples when a collector is configured.
  void close_sample_admission() noexcept;
  /// Stop the run and unregister the external cancellation callback.
  ~Impl();
  // CLEANUP-IGNORE: The private implementation repeats the sealed module facade exactly at its single pimpl boundary.
  /// Start ingestion and wait for its custody decision, declining an overlapping run.
  [[nodiscard]] mmltk::backend::media::capture::CaptureSessionStartResult start(
      LiveAnalysisProviders providers, std::stop_token);
  /// Copy the latest source and crop facts under the lifecycle lock.
  [[nodiscard]] LiveCaptureFacts capture_facts() const;
  /// Submit one cancellable crop edit and wait for its outcome, refusing a stopped run or competing
  /// edit.
  [[nodiscard]] capture::Status edit(LiveCropCommand, std::stop_token);
  // CLEANUP-IGNORE: The private implementation mirrors the public stop-through-observer facade at this pimpl
  // boundary.
  /// Request closure and join ingestion unless called on the owner thread, returning the available
  /// terminal or failure status.
  [[nodiscard]] mmltk::backend::media::capture::Status stop() noexcept;
  // CLEANUP-IGNORE: Remaining declarations mirror the one sealed public facade at its private pimpl boundary.
  /// Copy the admitted run's terminal or return null before publication or on allocation failure.
  [[nodiscard]] std::shared_ptr<const LivePhysicalTerminal> admitted_run_terminal() const noexcept;
  /// Return the admitted terminal status when available or the first recorded run failure.
  [[nodiscard]] mmltk::backend::media::capture::Status first_failure() const;
  /// Check joined startup without custody for outstanding resources and report any transfer or CUDA
  /// cleanup failure.
  [[nodiscard]] mmltk::backend::media::capture::Status no_custody_start_settlement() const;
  /// Return the latest valid completed revision only while the run is active.
  [[nodiscard]] std::optional<PhysicalFrameRevision> newest_revision() const noexcept;
  /// Reserve a callback and acquire the exact compositor revision, returning false when either is
  /// unavailable.
  [[nodiscard]] bool try_acquire_output(PhysicalFrameRevision revision,
                                        LiveCompositeOutputLease* output);
  /// Queue one valid raw read outside edit mode, borrowing destination storage until completion.
  [[nodiscard]] bool request_raw_readback(LiveRawFrameReadback request);
  /// Coalesce a requested capture rate change for the ingestion worker.
  void set_rate_cap(capture::SourceRate);
  /// Request resubmission of the current image if a running processing graph is installed.
  void refresh_output();

  /// Apply a nonnull immutable decision policy and optional view to the analyzer.
  void configure_policy(std::shared_ptr<const LivePolicyRead> policy, LiveViewRequest view) {
    analyzer_.configure_policy(std::move(policy), std::move(view));
  }

  /// Set model eligibility, presentation settings and whether the display follows incoming frames.
  void configure_model(bool enabled, LiveDisplaySettings display, bool following) {
    analyzer_.configure(enabled, display, following);
  }

  /// Withdraw only the specified ready model generation and report whether it matched.
  bool reject_model(std::uint64_t generation, std::string error) {
    return analyzer_.reject(generation, std::move(error));
  }

  /// Replace providers for a running session and request refresh even for a stationary source.
  void replace_provider(LiveAnalysisProviders providers);

  /// Return model status together with a snapshot of session performance.
  [[nodiscard]] LiveModelState model_state() const {
    auto state = analyzer_.state();
    state.performance = performance_.snapshot();
    return state;
  }

  /// Install a revision observer while idle or throw once startup has begun.
  void set_revision_listener(LiveRevisionListener listener);
  /// Register the admitted-run terminal observer before startup, rejecting later changes.
  void set_admitted_run_terminal_listener(LiveAdmittedRunTerminalListener listener);
  /// Publish a new manual document snapshot and wake composition.
  void publish_manual_overlay(ManualOverlayDocumentSnapshot snapshot);
  /// Clear manual content for the supplied pixel dimensions and notify the compositor.
  void clear_manual_overlay(std::uint32_t width, std::uint32_t height);

private:
  /// Gates operations against the physical capture lifecycle.
  enum class PhysicalPhase : std::uint8_t {
    /// Allows listener installation before the first startup.
    Idle,
    /// Waits for the source's startup and custody decision.
    Starting,
    /// Admits output leases, edits and source work.
    Running,
    /// Withdraws admission while source operations and downstream readers settle.
    Closing,
    /// Marks completed teardown or a startup that acquired no source custody.
    Terminal
  };
  /// Serializes raw frame requests through completion callback return.
  enum class RawReadbackPhase : std::uint8_t {
    /// Allows one new raw readback request.
    Idle,
    /// Holds a request until the resource worker starts or cancels it.
    Pending,
    /// Tracks a checked-out read awaiting completion or failure.
    Active,
    /// Keeps the request slot occupied until callback delivery finishes.
    Delivered
  };

  /// Pairs a checked-out request with the result delivered outside the lifecycle lock.
  struct RawReadbackDelivery final {
    /// Carries the expected frame, borrowed destination and completion target.
    LiveRawFrameReadback request{};
    /// Describes completed bytes or a failed read for the requested identity.
    LiveRawFrameReadbackResult result{};

    /// Require valid endpoints naming exactly the same frame.
    [[nodiscard]] inline bool valid() const noexcept {
      return request.valid() && result.valid() && request.frame == result.frame;
    }
  };

  /// Retains one raw read transaction under lifecycle synchronization.
  struct RawReadbackState final {
    /// Controls whether admission, submission or delivery may proceed.
    RawReadbackPhase phase = RawReadbackPhase::Idle;
    /// Holds callback state until delivery takes ownership.
    std::optional<LiveRawFrameReadback> request;
    /// Optionally retains source pixels already associated with an acquired composite.
    DeviceFrameLease input;
    /// Under lock consume only the expected phase, producing failure for cancelled, invalid or
    /// mismatched results.
    [[nodiscard]] std::optional<RawReadbackDelivery> settle_locked(
        RawReadbackPhase expected, std::optional<LiveRawFrameReadbackResult> result = {}) noexcept;
  };

  /// Owns the ingestion, history and drawing resources for one output extent.
  struct Processing final {
    /// Prepare ingress and composition with history and manual drawing enabled only outside edit
    /// previews.
    Processing(Impl&, LivePhysicalCudaContext, LiveVideoIngress::CameraTransfers*,
               ScreenFrameTransfer*, VisualExtent, bool preview);
    /// Start ingress, optional manual drawing, the compositor and its dedicated worker.
    void start();
    /// Join composition, retire ingress and deliver a pending failure or settled active read before
    /// reuse.
    void settle() noexcept;
    /// Advance readbacks and offer the latest ingress frame, reporting whether work progressed.
    bool drain();
    /// Share the history read while waiting, offering non-preview input to analysis and notifying
    /// composition.
    void offer(DeviceFrameLease);
    /// Wait for work, settle outputs and prefer eligible analyzed frames before trying an allowed
    /// raw presentation.
    void compose(std::stop_token);

    /// Coalesces input, completion, manual layer and redraw notifications.
    struct CompositionWake {
      /// Protects wake flags and the latest frame shared with composition.
      std::mutex mutex;
      /// Suspends composition until work arrives or cancellation is requested.
      std::condition_variable_any work;
      /// Marks any pending change requiring a composition pass.
      bool dirty{};
      /// Requests invalidation of duplicate submission tracking on the next pass.
      bool refresh{};

      /// Wake one composition waiter while preserving any earlier forced redraw.
      void notify(bool redraw = false) {
        {
          std::lock_guard lock(mutex);
          dirty = true;
          refresh |= redraw;
        }
        work.notify_one();
      }
    };

    /// Shares the notification target with asynchronous layer and completion producers.
    std::shared_ptr<CompositionWake> signal = std::make_shared<CompositionWake>();
    /// Owns the cancellable composition loop for this processing graph.
    std::jthread thread;
    /// Shares the most recent waiting raw frame until independent selection.
    DeviceFrameLease latest;
    /// Disables analysis, raw history and manual overlays for crop editing.
    const bool preview;
    /// Release the acquired source, complete or abandon its output and return callback capacity
    /// under lifecycle protection.
    void finish_output(PhysicalFrameRevision, bool completed) noexcept;
    /// Pins the clean source of each leased compositor slot for exact readback.
    std::vector<DeviceFrameLease> acquired;
    /// Counts outstanding output readers under the run lifecycle mutex.
    std::size_t readers{};
    /// Borrows the session responsible for failure handling and publication.
    Impl& owner;
    /// Bounds pixel dimensions that can reuse this graph.
    const VisualExtent capacity;
    /// Provides scoped device access and resource retirement for processing.
    LivePhysicalCudaContext cuda;
    /// Converts the selected capture transport into clean device frames.
    LiveVideoIngress ingress;
    /// Retains bounded clean history and performs requested host readbacks.
    LiveRawFrameCache raw_cache;
    /// Produces manual layers for processing graphs outside crop editing.
    std::unique_ptr<LiveManualOverlayWorker> manual_overlay;
    /// Combines clean frames and overlays into leasable GPU outputs.
    LiveCompositor compositor;
  };

  /// Owns a run's capture transport, device authority and active or retiring processing graphs.
  struct PhysicalResources final {
    /// Bind the resource worker and device, initialize crop limits and reserve space for
    /// reader-retained graphs.
    PhysicalResources(Impl&, const LiveDataPlaneConfig&);
    /// Close admission, stop analysis and release dependent graphs before detaching device failure
    /// reporting.
    ~PhysicalResources();
    /// Start the selected capture source with its initial providers and report whether any custody
    /// was acquired.
    capture::CaptureSessionStartResult start(LiveAnalysisProviders);
    /// Stop new source, sample and model work before waiting for output callbacks and closing
    /// screen transfers.
    void close_admission() noexcept;
    /// Withdraw the current processing graph, settle it and invalidate analyzer input.
    void deactivate() noexcept;
    /// Destroy retired graphs on the issuing worker only after their output readers finish.
    void collect_retired();
    /// Close screen transfer resources under device authority or report loss of custody and cleanup
    /// failure.
    void close_transfer() noexcept;
    /// Prepare ordinary desktop transfer after checking cancellation, retirement health and
    /// available backing.
    [[nodiscard]] capture::Status start_ordinary_desktop();
    /// Keep the monitor open while settling the direct route and replacing incompatible processing
    /// graphs with ordinary desktop transfer.
    bool fallback_desktop(std::string reason);
    /// Prepare or reuse a graph for the requested extent, preserving the installed graph on an
    /// allowed allocation refusal.
    capture::Status activate(LiveOutputGeometry, const LiveCaptureFacts&,
                             const capture::ScreenFrame* = nullptr,
                             bool permit_capacity_refusal = false, std::stop_token withdrawn = {});
    /// Process pending edits, source geometry and eligible input while keeping admitted facts
    /// coherent.
    void capture_step();
    /// Apply rate updates, finish transfers and service ingress within bounded camera lease work.
    void drain(std::uint64_t ingress_wake_ns);
    /// Borrows the run that publishes source state and owns shared processing services.
    Impl& owner;
    /// Establishes command authority on the physical resource worker.
    gpu::ResourceOwnerCommandAuthority commands;
    /// Carries the selected device, release status and delegation into capture operations.
    LivePhysicalCudaContext cuda;
    /// Owns the phone connection when the run selects phone input.
    std::unique_ptr<PhoneCapture> phone;
    /// Owns the video device session until capture finalization.
    std::unique_ptr<capture::CaptureSession> camera;
    /// Keeps negotiated camera format and transfer resources available to ingress graphs.
    std::unique_ptr<LiveVideoIngress::CameraTransfers> camera_transfers;
    /// Holds the desktop transfer retirement owner for the run.
    gpu::InlineCudaRetirement retirement;
    /// Retains the selected screen transport and outstanding peer acknowledgements.
    std::unique_ptr<ScreenFrameTransfer> transfer;
    /// Keeps the selected display session open across desktop transport changes.
    std::unique_ptr<capture::ScreenCaptureSession> screen;
    /// Marks explicit desktop qualification and disables automatic route selection.
    bool desktop_qualification{};
    /// Signals revocation of the admitted desktop route.
    std::stop_token desktop_revoked;
    /// Wakes resource processing when desktop admission is revoked.
    std::optional<std::stop_callback<std::function<void()>>> desktop_observer;
    /// Caches the latest completed screen storage and pixel format for published facts.
    ScreenTransferFormat desktop_format{};
    /// Records the reason direct desktop capture gave way to ordinary transfer.
    std::string desktop_refusal;
    /// Resolves source-space crop changes independently of transport buffer generations.
    LiveRegion region;
    /// Caches the graph drawing the full source during crop editing.
    std::unique_ptr<Processing> preview;
    /// Caches the graph for the committed sampling extent.
    std::unique_ptr<Processing> cropped;
    /// Retains replaced graphs while issued output readers still depend on them.
    std::vector<std::unique_ptr<Processing>> retired;
    /// Borrows the installed preview or processing graph until deactivation.
    Processing* current{};
    /// Skips screen sequences already accepted by the active graph.
    std::uint64_t last_input{};
    /// Supplies the next monotonic output frame identity on successful screen ingestion.
    std::uint64_t next_frame{};
    /// Remembers the latest sampled screen sequence across graph switches.
    std::uint64_t last_sampled_screen{};
    /// Accumulates skipped screen sequences for capture performance reporting.
    std::uint64_t screen_dropped{};
    /// Identifies the admitted session for stop requests and terminal reporting.
    capture::CaptureSessionIdentity identity{};
  };

  /// Validate source and storage constraints, resolve device placement and reserve execution CPUs
  /// or throw before startup.
  static LiveDataPlaneConfig Validate(LiveDataPlaneConfig config);
  /// Route a device-owner failure callback to the session when its context exists.
  static void RecordCudaFailure(void* context, cudaError_t failure) noexcept;
  /// Wake lifecycle waiters under the existing lock when output capacity returns.
  static void WakeOutputCallback(void* context) noexcept;
  /// Remember the first CUDA cleanup error and report it as a run failure.
  void record_cuda_failure(cudaError_t failure) noexcept;
  /// Record a non-success status under lock and wake the ingestion owner.
  void record_failure(mmltk::backend::media::capture::Status failure) noexcept;
  /// Preserve the earliest failure and transition starting or running work toward closure while
  /// locked.
  void record_failure_locked(mmltk::backend::media::capture::Status failure) noexcept;
  /// Signal the currently published composition graph if one is available.
  void notify_compositor() noexcept;
  /// Mark resource work pending and notify lifecycle waiters.
  void wake() noexcept;
  /// Copy valid matching bytes within destination capacity and invoke the raw callback once,
  /// reporting zero bytes on failure.
  void deliver(std::optional<RawReadbackDelivery> raw) noexcept;
  /// Own source admission and retirement on the ingestion thread, reporting construction exceptions
  /// through startup status.
  void run(std::stop_token stop) noexcept;
  /// Drain admitted work on notifications, close the source once and wait for its physical
  /// terminal.
  void finish_admitted_run(std::stop_token stop, bool admission_closing) noexcept;
  /// Publish the custody result and corresponding lifecycle phase before releasing startup waiters.
  void publish_start(mmltk::backend::media::capture::CaptureSessionStartResult result) noexcept;
  /// Notify observers outside the lifecycle lock and optionally request resource processing.
  void publish_revision(bool resource_work = true) noexcept;
  /// Release physical resources, combine source and cleanup outcomes and notify the admitted-run
  /// listener.
  void publish_terminal(std::shared_ptr<const mmltk::backend::media::capture::CaptureStopTerminal>
                            capture_terminal) noexcept;
  /// Retains validated limits, source selection, placement and borrowed session services.
  const LiveDataPlaneConfig config_;
  /// Collects capture, inference and presentation observations for the active run.
  LivePerformanceTracker performance_;
  /// Owns provider installation, analysis and frame decision processing.
  LiveAnalyzerWorker analyzer_;
  /// Limits callback reservations to compositor capacity and gates shutdown on their return.
  LiveOutputCallbackLifetime output_callbacks_;
  /// Serializes public session state, processing publication and reader accounting.
  mutable std::mutex lifecycle_;
  /// Coordinates startup delivery, resource work, crop edits and shutdown waits.
  std::condition_variable_any wake_condition_;
  /// Publishes the most recent coherent frame identity without transferring slot ownership.
  LiveCompletedFramePublication completed_frames_;
  /// Retains manual region content independently of processing graph replacement.
  ManualOverlayDocument manual_document_;
  /// Exists while the ingestion worker owns the physical capture resources.
  std::optional<PhysicalResources> resources_;
  /// Owns the worker responsible for source commands and physical teardown.
  std::jthread ingestion_thread_;
  /// Cancels capture operations independently of ingestion thread destruction.
  std::stop_source source_stop_;
  /// Connects the external stop token to admission withdrawal.
  std::optional<std::stop_callback<std::function<void()>>> cancellation_;
  /// Transfers the initial requested providers to the ingestion worker.
  LiveAnalysisProviders pending_providers_{};
  /// Serializes provider replacement with withdrawal of the model release tracker.
  std::mutex model_changes_;
  /// Shares the active run's CUDA release status with model installations.
  std::shared_ptr<LiveCudaReleaseStatus> model_release_;
  /// Preserves the source admission decision returned to the starting caller.
  mmltk::backend::media::capture::CaptureSessionStartResult start_result_{};
  /// Retains the combined terminal for an admitted run after physical resource release.
  std::optional<LivePhysicalTerminal> terminal_;
  /// Receives publication changes and timing-window expiry notifications.
  LiveRevisionListener revision_listener_{};
  /// Receives the finalized run result after source and processing settlement.
  LiveAdmittedRunTerminalListener admitted_run_terminal_listener_{};
  /// Preserves the first reported run failure until terminal construction.
  mmltk::backend::media::capture::Status first_failure_{};
  /// Keeps the earliest CUDA cleanup failure separately from the primary error.
  cudaError_t cleanup_cuda_failure_ = cudaSuccess;
  /// Records completion of the external join required to verify startup without custody.
  bool worker_joined_ = false;
  /// Gates operations by the current lifecycle stage.
  PhysicalPhase phase_ = PhysicalPhase::Idle;
  /// Releases startup waiters only after an admission result is available.
  bool startup_ready_ = false;
  /// Coalesces requests for another resource drain.
  bool wake_pending_ = false;
  /// Withdraws work when the caller or cancellation callback requests closure.
  bool stop_requested_ = false;
  /// Prevents repeated issuance of source shutdown commands.
  bool close_issued_ = false;
  /// Tracks whether the first failure has been taken for source reporting.
  bool failure_reported_ = false;
  /// Serializes pending, active and delivered raw readbacks across graph changes.
  RawReadbackState raw_readback_{};
  /// Borrows the active graph for output acquisition under the lifecycle lock.
  Processing* published_processing_{};
  /// Caches source geometry, transport and cadence for synchronized observation.
  LiveCaptureFacts facts_{};
  /// Holds the newest rate request until the ingestion worker consumes it.
  std::optional<capture::SourceRate> pending_rate_;

  /// Carries one synchronous crop edit across the caller and ingestion threads.
  struct PendingEdit {
    /// Supplies the crop operation and any requested layout.
    LiveCropCommand command;
    /// Signals cancellation while an edit waits or prepares replacement storage.
    std::stop_token withdrawn;
    /// Returns the status written by the ingestion owner.
    capture::Status result;
  };

  /// Borrows the waiting caller's edit under the lifecycle lock until completion or withdrawal.
  PendingEdit* pending_edit_{};

  /// Under lock write the outcome and release the pointer to the pending caller.
  void finish_edit_locked(capture::Status result) noexcept {
    if (pending_edit_)
      std::exchange(pending_edit_, nullptr)->result = std::move(result);
  }

  /// Retains screen transfer retirement errors for final cleanup reporting.
  capture::Status transfer_cleanup_{};
  /// Request source cancellation outside the lifecycle lock and wake pending operations.
  void stop_admission() noexcept;
};
}  // namespace mmltk::backend::media::live
