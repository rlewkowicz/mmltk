#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
#include <vector>
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/runtime/product_revision_sequence.h"
#include "frameworks/gpu/runtime/system_image_worker.h"
#include "common/system/execution_policy.h"
#include "visual_runtime.h"
#include "controller/presentation/visual/visual_system_types.h"

namespace mmltk::controller::detail {
/// Serializes a producer’s GPU work, publication, device replacement and resource retirement on one
/// worker.
class VisualRuntimeOwner final {
public:
  /// Observable worker boundaries for diagnosing ordering and shutdown.
  enum class ActivityStage : std::uint8_t {
    /// A worker wake began a service cycle.
    CycleEntered = 1U,
    /// The worker chose the operation for this cycle.
    WorkSelected,
    /// The selected operation returned to the dispatcher.
    WorkCompleted,
    /// The worker reconciled active state before notification.
    CycleFinalized,
    /// Delivery of an operation’s returned callback began.
    NotificationStarted,
    /// The returned callback finished running.
    NotificationCompleted,
    /// Remaining demand requires another worker wake.
    RewakeStarted,
    /// The follow-up wake request returned.
    RewakeCompleted,
    /// The observed service cycle is leaving the worker.
    CycleExited,
    /// A read attempt entered the owner’s critical section.
    BorrowLocked,
    /// Cancellation reached the worker shutdown boundary.
    StopRequested,
    /// The caller began waiting for worker exit.
    JoinStarted,
    /// The caller finished waiting for worker exit.
    JoinCompleted,
    /// The owner began relinquishing GPU runtime resources.
    RetirementStarted,
    /// The observed retirement attempt returned.
    RetirementCompleted,
    /// Staged work claimed completion before final promotion.
    StagedCompletionLatched,
  };
  /// Owns image execution and storage on a selected GPU.
  using Runtime = mmltk::frameworks::gpu::SystemImageRuntime;
  /// Constructs a runtime with revision identities shared across reconstructions.
  using RuntimeFactory = VisualRuntimeFactory;
  /// Constructs for a requested device while preserving the owner’s revision sequence.
  using DeviceRuntimeFactory = std::move_only_function<std::unique_ptr<Runtime>(
      int, std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>)>;
  /// Move-only callback returned for delivery after worker processing.
  using Notification = std::move_only_function<void()>;
  /// Nonthrowing hook reporting dispatch of continuation work.
  using DispatchObservation = std::move_only_function<void() noexcept>;
  /// Runs against a borrowed runtime and cancellation token and may return a notification.
  using Work = std::move_only_function<Notification(Runtime&, std::stop_token)>;

  /// Permit outstanding reads across promotion and preserve incumbent workspace demand on refusal.
  struct RetainedReceiver final {
    /// Bound independently retired receivers retained by the owner.
    std::size_t maximum_retired;
    /// Explanation supplied when retirement capacity prevents replacement.
    std::string busy_message;
  };

  /// Return a notification for a safely retired preparation refusal or leave it empty for ordinary
  /// failure handling.
  using StagedRefusal = std::move_only_function<Notification(std::exception_ptr)>;
  /// Receives execution and retirement exceptions from the owner.
  using FailureSink = std::function<void(std::exception_ptr)>;
  /// Nonthrowing observer of worker boundaries and associated numeric evidence.
  using ActivityObservation =
      std::move_only_function<void(ActivityStage, std::uint64_t) const noexcept>;
  /// Claim completion before committing state, rejecting a prior stop and excluding later
  /// cancellation once claimed, including on return from reconstruction.
  [[nodiscard]] bool TryCompleteActiveWork() noexcept;
  /// Use a fixed-device factory with optional activity observations.
  VisualRuntimeOwner(RuntimeFactory, FailureSink, ActivityObservation = {});
  /// Start a device-aware worker and reject a missing runtime factory.
  VisualRuntimeOwner(int initial_device, DeviceRuntimeFactory, FailureSink,
                     ActivityObservation = {});
  /// Detach asynchronous wakes before stopping and joining the worker.
  ~VisualRuntimeOwner();
  /// Keep worker ownership unique across producer lifetimes.
  VisualRuntimeOwner(const VisualRuntimeOwner&) = delete;
  /// Prohibit replacing live worker state by assignment.
  VisualRuntimeOwner& operator=(const VisualRuntimeOwner&) = delete;
  /// Admit one unfinished operation until completion is claimed, requiring an explicit claim on GPU
  /// changes even before the first frame. A successor may queue while the owner finishes the
  /// claimed operation.
  [[nodiscard]] bool SubmitDiscrete(Work, Notification cancellation = {}, bool reconstruct = false,
                                    std::optional<int> requested_device = {},
                                    std::optional<RetainedReceiver> retained_receiver = {},
                                    StagedRefusal = {});
  /// Queue work in arrival order, throwing on an empty callback and returning false on closed
  /// admission or insufficient capacity.
  [[nodiscard]] bool SubmitOrdered(Work);
  /// Register one ordered input handler, throwing on an empty callback, repeated registration or
  /// shutdown.
  void RegisterOrderedDrain(Work);
  /// Queue the registered drain once, returning false while unavailable or barred.
  [[nodiscard]] bool NotifyOrderedDrain();
  /// Append a terminal operation after discarding pending latest work and disabling continuations,
  /// returning false during a barrier or closed admission.
  [[nodiscard]] bool SubmitTerminalBarrier(Work);
  /// Replace coalescible work, throwing on an empty callback and returning false when admission is
  /// closed.
  bool SubmitLatest(Work);
  /// Select which competing demand may interrupt the continuation.
  enum class ContinuationCancellation : std::uint8_t {
    /// Allow ordinary active-stop requests to interrupt the callback.
    Cancel,
    /// Protect ordered input processing from ordinary active cancellation.
    PreserveOrderedInput,
    /// Allow an incoming display request to interrupt background work.
    YieldToWorkspace
  };
  /// Register a single continuation and optional dispatch observer, requesting any output wakes
  /// before runtime creation.
  void RegisterContinuation(Work, DispatchObservation = {}, bool wake_on_output_available = false,
                            ContinuationCancellation = ContinuationCancellation::Cancel);
  /// Wake once per pending continuation request and return false if scheduling is disabled.
  [[nodiscard]] bool NotifyContinuation() noexcept;
  /// Arm before checking output availability and disarm to cancel only availability retries.
  void SetOutputRetry(bool armed) noexcept;
  /// Try reserving an output with the requested plane preservation and keep retries armed on
  /// contention.
  [[nodiscard]] Runtime::OutputCandidate TryAcquireOutput(
      Runtime&, Runtime::CompletedOutput&,
      mmltk::frameworks::gpu::ImagePlanePreservation =
          mmltk::frameworks::gpu::ImagePlanePreservation::All);
  /// Keep input admission open but delay further GPU work until the worker handles completion or
  /// failure of the retained operation. Keep the candidate until GPU settlement on its owner
  /// thread.
  void DeferCompletion(Runtime&, Notification);
  /// Resume with the retained output candidate and return any post-publication callback.
  using Publication = std::move_only_function<Notification(Runtime::OutputCandidate&)>;
  /// Hold a valid candidate for resumed publication on the installed runtime, throwing on
  /// conflicting deferrals, missing callbacks or mismatched ownership.
  void DeferPublication(Runtime&, Runtime::OutputCandidate, Publication);
  /// Request eligible cancellation and report whether a queued cancellation callback ran.
  bool RequestActiveStop() noexcept;
  /// Cancel pending work, release producer products on the reusable worker and notify after
  /// retirement while external reads retain custody.
  void Unload(std::move_only_function<Notification()> release);
  /// Close admission and request cancellation without waiting for worker exit.
  void RequestStop() noexcept;
  /// Request shutdown and wait until worker processing stops.
  void StopAndWait() noexcept;
  /// After joining and dropping domain products, finish retirement without waiting on external
  /// readers, terminating if the worker is still running.
  void FinishStoppedRetirement() noexcept;
  /// Finish notified retirement on the worker or after stop, returning failures for caller
  /// publication and optionally flagging failed device retirement.
  [[nodiscard]] std::exception_ptr FinishDeferredRetirement(
      bool* device_failure = nullptr) noexcept;
  /// Check whether the image worker has exited.
  [[nodiscard]] bool stopped() const noexcept;
  /// Check for an unfinished discrete operation unless shutdown has begun.
  [[nodiscard]] bool busy() const noexcept;
  /// Check for an installed runtime independently of pending replacement.
  [[nodiscard]] bool HasRuntime() const noexcept;
  /// Borrow the completed product or wait for active output, returning empty on cancellation or
  /// when no producer can supply it.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView Borrow() const;
  /// Select a retained product for reads and workspace preparation without altering pixels or the
  /// active candidate.
  void SelectOutput(const Runtime::CompletedOutput&);
  /// Try to borrow the workspace and return empty on lock contention or absent runtime.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const;
  /// Snapshot current workspace ownership under the worker lock.
  [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const;
  /// Replace workspace demand, notifying displaced or unavailable requests and rejecting invalid
  /// layouts, missing callbacks or incomplete product identities for attached reads.
  void RequestWorkspace(VisualWorkspaceRequest);

private:
  /// Determines how an ordered queue entry participates in dispatch and cancellation.
  enum class WorkKind : std::uint8_t {
    /// Execute a conventional queued callback.
    Ordered,
    /// Reserve the owner’s single unfinished operation slot.
    Discrete,
    /// Invoke the registered handler for coalesced ordered input.
    OrderedDrain,
    /// Dispatch a final operation with continuation scheduling disabled.
    TerminalBarrier
  };

  /// Owns queued work, stop state and optional runtime replacement policy.
  struct ScheduledWork final {
    /// Selects dispatch behavior when the queue entry reaches the worker.
    WorkKind kind = WorkKind::Ordered;
    /// Operation to invoke unless the registered drain supplies it.
    Work run{};
    /// Notification for work cancelled before execution.
    Notification cancellation{};
    /// Cancellation source shared with the active operation.
    std::stop_source stop{std::nostopstate};
    /// Optional capacity policy for borrowed predecessor products.
    std::optional<RetainedReceiver> retained_receiver{};
    /// Optional classification of safely rejected staging attempts.
    StagedRefusal refused{};
    /// Build a candidate runtime before committing this operation.
    bool reconstruct = false;
    /// GPU ordinal to switch to when different from the incumbent.
    std::optional<int> requested_device{};
  };

  /// Optional custody of runtime resources that cannot yet be released.
  using RetainedRuntime = std::variant<std::monostate, Runtime::UnsafeCustody>;

  /// Ensures a prepared runtime is promoted or rolled back exactly once.
  class StagedReplacement final {
  public:
    /// Begin exclusive replacement and disarm output retries, throwing on nested staging.
    StagedReplacement(VisualRuntimeOwner&, bool device_switch, bool retained_receiver);
    /// Roll back unfinished staging and report any cleanup error.
    ~StagedReplacement();
    /// Prevent duplicate ownership of the staging decision.
    StagedReplacement(const StagedReplacement&) = delete;
    /// Disallow overwriting an unresolved replacement.
    StagedReplacement& operator=(const StagedReplacement&) = delete;
    /// Resolve promotion once and return any failure retiring the discarded runtime.
    [[nodiscard]] std::exception_ptr Finish(bool promote) noexcept;

  private:
    /// Borrowed runtime owner cleared when staging resolves.
    VisualRuntimeOwner* owner_;
    /// Retire storage independently across GPU changes.
    const bool device_switch_;
    /// Preserve incumbent demand on refusal and allow borrowed products across promotion.
    const bool retained_receiver_;
  };

  /// Advance one worker cycle including pending completion and workspace service.
  void Run(std::stop_token);
  /// Retain unsafe construction state and combine execution and retirement errors.
  void Failed(std::exception_ptr) noexcept;
  /// Clear active demand and notify readers before reporting the failure to the domain.
  void ReportFailure(std::exception_ptr) noexcept;
  /// Install the selected runtime and retire the other under the requested custody policy.
  [[nodiscard]] std::exception_ptr FinishRuntimeReplacement(bool, bool, bool) noexcept;
  /// Take runtime ownership and return settlement errors while retaining outstanding reads.
  [[nodiscard]] std::exception_ptr RetireOwned(std::unique_ptr<Runtime>,
                                               bool independent_retirement = false,
                                               bool preserve_workspace = false) noexcept;
  /// Service the latest requested product against a live display destination.
  void ServiceWorkspace();
  /// Restore the worker execution settings after runtime use.
  void RestorePolicy();
  /// Check for shutdown, retained custody or execution state preventing new work.
  [[nodiscard]] bool RetirementBlocksAdmission() const noexcept;
  /// Notify interested readers when runtime state changes.
  void NotifyReaders() const;
  /// Detach and retire both current and staged runtimes during worker teardown.
  void RetireRuntime();
  /// Require neither shutdown, unload nor blocked retirement under the owner lock.
  [[nodiscard]] bool AdmissionOpenLocked() const noexcept;
  /// Check queued and unfinished active discrete demand under the lock.
  [[nodiscard]] bool DiscreteBusyLocked() const noexcept;
  /// Respect discrete exclusivity and a 32-entry regular queue budget including any pending latest
  /// work.
  [[nodiscard]] bool SubmitRegular(ScheduledWork);
  /// Move coalesced work into arrival order before the next queued operation.
  void FlushLatestLocked();
  /// Forget the current operation and its cancellation policy under the owner lock.
  void ClearActiveLocked() noexcept;
  /// Retain unresolved resources and distinguish independent healthy reads from admission blockers.
  void PlaceCustodyLocked(Runtime::UnsafeCustody, bool independent, bool failed) noexcept;
  /// Reevaluate admission and enable registered continuations after cleanup.
  void ReopenAfterRetirementLocked() noexcept;
  /// Discard queued demand and pending scheduling flags during shutdown or failure.
  void ClearQueuedWorkLocked() noexcept;
  /// Mark eligible work cancelled and return its stop source for use outside the lock.
  [[nodiscard]] std::stop_source CancelActiveLocked() noexcept;
  /// Deliver a worker stage and associated value to the optional observer.
  void Observe(ActivityStage, std::uint64_t value = 0U) const noexcept;
  /// Resolve or create the requested execution runtime subject to both stop tokens.
  [[nodiscard]] Runtime* RuntimeForWork(std::stop_token worker_stop, std::stop_token operation_stop,
                                        std::optional<int> requested_device = {});
  struct OutputWake;
  /// Shared callback gate preventing wakes from dereferencing a destroyed owner.
  std::shared_ptr<OutputWake> output_wake_;
  /// Retained callback notifying the worker when retirement can progress.
  std::shared_ptr<const std::function<void()>> retirement_sink_;
  /// Asynchronous release has signaled another cleanup attempt.
  std::atomic_bool retirement_ready_{false};
  /// The continuation requested notification when output becomes writable.
  std::atomic_bool output_notifications_{false};
  /// Deferred notification retained through GPU settlement.
  Notification completion_;
  /// Callback resuming publication with the held candidate.
  Publication publication_;
  /// Output candidate kept alive while publication is deferred.
  Runtime::OutputCandidate publishing_;
  /// Worker-side product release returning a post-retirement notification.
  std::move_only_function<Notification()> unload_;
  /// Runtime unload temporarily blocks further admission.
  bool unloading_ = false;
  /// Borrowed runtime associated with deferred GPU work.
  Runtime* completion_runtime_ = nullptr;
  /// Completion callback has signaled the owning worker.
  std::atomic_bool completion_ready_{false};
  /// Default GPU ordinal for initial device-aware construction.
  const int initial_device_;
  /// Creates execution runtimes using the shared revision sequence.
  DeviceRuntimeFactory factory_;
  /// Domain error receiver disabled if delivery throws.
  FailureSink failures_;
  /// Optional nonthrowing observer of worker lifecycle boundaries.
  ActivityObservation activity_;
  /// Protects scheduling state and access to installed runtime ownership.
  mutable std::mutex mutex_;
  /// FIFO of accepted operations and drain markers.
  std::deque<ScheduledWork> ordered_;
  /// Newest coalescible operation outside the ordered queue.
  std::optional<Work> latest_;
  /// Registered callback consuming queued domain input.
  Work ordered_drain_;
  /// Stop state shared by drain dispatches.
  std::stop_source drain_stop_{std::nostopstate};
  /// A drain marker is already waiting for dispatch.
  bool drain_queued_ = false;
  /// Reusable background operation activated by coalesced demand.
  Work continuation_;
  /// Optional hook invoked on continuation dispatch.
  DispatchObservation continuation_dispatched_;
  /// Determines which events may preempt background processing.
  ContinuationCancellation continuation_cancellation_ = ContinuationCancellation::Cancel;
  /// State bit allowing further continuation notifications.
  static constexpr std::uint8_t kContinuationEnabled = 1U;
  /// State bit recording an explicit continuation request.
  static constexpr std::uint8_t kContinuationPending = 2U;
  /// State bit recording an output-availability retry independently of explicit requests.
  static constexpr std::uint8_t kOutputRetryPending = 4U;
  /// Atomic enablement and pending reasons shared with asynchronous callbacks.
  std::atomic<std::uint8_t> continuation_state_{0U};
  /// Most recent request targeting a weakly held display allocation.
  std::optional<VisualWorkspaceRequest> workspace_request_;
  /// Workspace demand is ready for worker service.
  std::atomic_bool workspace_pending_{false};
  /// Another workspace attempt is needed after relevant progress.
  std::atomic_bool workspace_retry_{false};
  /// Installed runtime serving producer work and readers.
  std::unique_ptr<Runtime> runtime_;
  /// Uncommitted runtime kept separate from incumbent products.
  std::unique_ptr<Runtime> replacement_;
  /// An exclusive staging decision remains outstanding.
  bool replacement_active_ = false;
  /// Product numbering shared across device changes and reconstruction.
  const std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>
      product_revision_sequence_{
        std::make_shared<mmltk::frameworks::gpu::ImageProductRevisionSequence>()};
  /// Worker execution placement retained until policy restoration.
  std::optional<mmltk::common::system::ScopedExecutionPolicy> execution_policy_;
  /// Admission-blocking runtime custody awaiting safe disposal.
  RetainedRuntime retained_;

  /// Keeps old-device reads alive independently of newly running capture.
  struct RetiredDevice final {
    /// Resources retained until all outstanding readers settle.
    Runtime::UnsafeCustody custody;
    /// Tracks whether this device already contributes a reported failure.
    bool failure_reported{};
  };

  /// Independent retirement records including healthy borrowed predecessor products.
  std::vector<RetiredDevice> retired_devices_;
  /// Number of device retirements currently preventing admission.
  std::size_t blocked_devices_{};
  /// Stop source for the operation executing on the worker.
  std::stop_source active_stop_{std::nostopstate};
  /// Arbitrates the terminal decision between cancellation and producer commit.
  enum class ActiveOutcome : std::uint8_t {
    /// Neither cancellation nor completion has won.
    Running,
    /// A stop prevented subsequent commit.
    Cancelled,
    /// The operation claimed its result before cancellation.
    Completed
  };
  /// Current operation’s completion decision protected by the owner lock.
  ActiveOutcome active_outcome_ = ActiveOutcome::Running;
  /// The queue contains a discrete operation awaiting dispatch.
  bool discrete_queued_ = false;
  /// The running callback occupies the discrete execution slot.
  bool active_discrete_ = false;
  /// Ordinary stop requests must preserve the current input operation.
  bool active_preserves_input_ = false;
  /// A workspace request may cancel the running background operation.
  bool active_yields_to_workspace_ = false;
  /// A terminal operation blocks further drain scheduling and continuation registration.
  bool terminal_barrier_active_ = false;
  /// Unsafe or incomplete runtime cleanup blocks new work.
  bool runtime_retirement_blocked_ = false;
  /// Shutdown has permanently closed admission.
  bool stopping_ = false;
  /// Owns the execution thread and dispatches work on explicit wakes.
  mmltk::frameworks::gpu::SystemImageWorker worker_;
};
}  // namespace mmltk::controller::detail

namespace mmltk::controller {
template <class Producer>
frameworks::gpu::BorrowedImageWorkspace VisualWorkspaceProducer<Producer>::BorrowWorkspace() const {
  return static_cast<const Producer&>(*this).WorkspaceOwner().BorrowWorkspace();
}

template <class Producer>
frameworks::gpu::ImageWorkspaceObservation VisualWorkspaceProducer<Producer>::ObserveWorkspace()
    const {
  return static_cast<const Producer&>(*this).WorkspaceOwner().ObserveWorkspace();
}

template <class Producer>
bool VisualWorkspaceProducer<Producer>::stopped() const noexcept {
  return static_cast<const Producer&>(*this).WorkspaceOwner().stopped();
}

template <class Producer>
void VisualWorkspaceProducer<Producer>::RequestWorkspace(VisualWorkspaceRequest request) {
  static_cast<Producer&>(*this).WorkspaceOwner().RequestWorkspace(std::move(request));
}

/// Borrow the runtime product only if it matches the supplied frame.
[[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView borrow_matching_visual_product(
    const VisualFrame&, const detail::VisualRuntimeOwner&);
/// Snapshot a valid frame under the supplied mutex before borrowing outside it.
[[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView borrow_matching_visual_product(
    std::mutex&, const VisualFrame&, const detail::VisualRuntimeOwner&);
}  // namespace mmltk::controller
