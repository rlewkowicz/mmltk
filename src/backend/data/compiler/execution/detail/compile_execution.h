#pragma once
#include "compile_resources.h"
#include "compile_execution_observer.h"
#include "compile_arena_observation.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "common/types/cancellation_observation.h"
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <utility>
#include <vector>

namespace mmltk::backend::data::detail {
/// Identify the physical compiler operation for scheduling and per-kind measurements.
enum class CompileTaskKind : std::uint8_t {
  /// Obtain source artifacts through the acquisition path.
  Acquisition,
  /// Read or prepare non-pixel data needed to plan work.
  Metadata,
  /// Inspect encoded dimensions and source record extents.
  Header,
  /// Map source annotations or other records into the target representation.
  Projection,
  /// Process artifact container contents.
  Archive,
  /// Convert source-specific records into the shared dataset form.
  Normalize,
  /// Restore or repair input contributions before continuing compilation.
  Recovery,
  /// Decode and project image annotations.
  Labels,
  /// Decode and transform image samples.
  Pixels,
  /// Collect selected input ranges for subsequent processing.
  Gather,
  /// Write reusable intermediate data to the cache.
  CacheWrite,
  /// Prepare or write the compiled artifact.
  Output,
  /// Bound task-kind arrays and represent the absence of a successor.
  Count
};
/// Explain why admitted work is currently ineligible to run.
enum class CompileParkReason : std::uint8_t {
  /// Indicate that no wait predicate is blocking dispatch.
  None,
  /// Wait for the observed dependency generation to advance.
  Dependency,
  /// Wait for workspace or byte capacity.
  Bytes,
  /// Wait for descriptor or continuation headroom.
  Descriptors,
  /// Wait for an eligible processor grant.
  Cpu,
  /// Wait for borrowers to return an offered workspace.
  Withdrawal,
  /// Hold a task record for its physical owner's successor.
  Continuation,
  /// Yield the next eligible reservation to an older request.
  Fairness,
  /// Size the park counters without representing an actual wait.
  Count
};

/// Map a concrete task kind to its CPU scheduling class.
[[nodiscard]] constexpr CompileWorkClass work_class(CompileTaskKind kind) {
  switch (kind) {
    case CompileTaskKind::Acquisition:
      return CompileWorkClass::Acquisition;
    case CompileTaskKind::Header:
    case CompileTaskKind::Projection:
    case CompileTaskKind::Archive:
      return CompileWorkClass::Extraction;
    case CompileTaskKind::Metadata:
    case CompileTaskKind::Normalize:
    case CompileTaskKind::Recovery:
    case CompileTaskKind::Labels:
      return CompileWorkClass::Annotations;
    case CompileTaskKind::Pixels:
      return CompileWorkClass::Pixels;
    case CompileTaskKind::Gather:
      return CompileWorkClass::Gather;
    case CompileTaskKind::CacheWrite:
    case CompileTaskKind::Output:
      return CompileWorkClass::Output;
    case CompileTaskKind::Count:
      break;
  }
  throw std::invalid_argument("invalid compile task kind");
}

/// Describe a live resource grant for diagnostics without influencing admission or lifetime.
struct CompileCreditObservation {
  /// Correlate observations of this grant within the process.
  std::uintptr_t id = 0;
  /// Identify the producing grant when one exists.
  std::uintptr_t parent = 0;
  /// Locate the call site that requested these resources.
  std::source_location location;
  /// Capture the quantities still owned by the grant.
  CompileResources resources;
  /// Count descriptor promises still available to children.
  std::size_t available = 0;
  /// Report how much descriptor capacity came from the parent.
  std::size_t borrowed = 0;
  /// Indicate that direct descriptor use has ended.
  bool descriptors_retired = false;
  /// Indicate that dependent descriptor promises have been relinquished.
  bool continuations_released = false;
};

/// Explain a reservation decision and the active owners involved in it.
struct CompileReservationObservation {
  /// Locate the source of this reservation attempt.
  std::source_location location;
  /// Capture the complete resource request before admission.
  CompileResources requested;
  /// Report why the request could not proceed.
  CompileResourceDenial denial = CompileResourceDenial::None;
  /// Identify which version of resource availability was observed.
  std::uint64_t resource_epoch = 0;
  /// Report the largest fitting-class free range in bytes.
  std::uint64_t largest_eligible_extent = 0;
  /// Describe the request's existing chain of producer credits.
  std::vector<CompileCreditObservation> parents;
  /// List observed grants that still hold capacity in the execution.
  std::vector<CompileCreditObservation> owners;
};

/// Capture one scheduling demand and the conditions at its last evaluation.
struct CompileAdmissionObservation {
  /// Identify the task kind whose demand was evaluated.
  CompileTaskKind kind = CompileTaskKind::Count;
  /// Distinguish the limiting resource or admission policy.
  CompileResourceDenial denial = CompileResourceDenial::None;
  /// Record the requested quantities and workspace constraints.
  CompileResources requested{};
  /// Correlate the decision with the resource state in effect.
  std::uint64_t resource_epoch = 0;
  /// Measure the largest then-eligible workspace block in bytes.
  std::uint64_t largest_eligible_extent = 0;
};
MMLTK_REFLECT_FIELDS(CompileAdmissionObservation)

/// Collect optional counters for admission, notification and worker overhead.
struct CompileExecutionCosts {
  /// Count resource fit evaluations including unsuccessful probes.
  std::uint64_t eligibility_probes = 0;
  /// Count readiness deliveries made by the notifier.
  std::uint64_t notifier_deliveries = 0;
  /// Sample the version of physical resource availability.
  std::uint64_t resource_epoch = 0;
  /// Measure elapsed nanoseconds through admission lock acquisition at instrumented call sites.
  std::uint64_t admission_lock_ns = 0;
  /// Measure notification callback time in nanoseconds.
  std::uint64_t callback_ns = 0;
  /// Measure time spent delivering terminal task callbacks in nanoseconds.
  std::uint64_t completion_callback_ns = 0;
  /// Count physical execution workers started.
  std::uint64_t workers_created = 0;
  /// Count physical execution workers that have finished.
  std::uint64_t workers_retired = 0;
  /// Count attempts to acquire scheduler records.
  std::uint64_t submission_attempts = 0;
  /// Count submissions rejected for lack of eligible records.
  std::uint64_t record_denials = 0;
  /// Count external candidates examined when choosing exceptional drainage.
  std::uint64_t external_drain_candidates = 0;
  /// Count materialized diagnostic snapshots.
  std::uint64_t snapshots_built = 0;
  /// Count signals issued to the readiness event descriptor.
  std::uint64_t eventfd_writes = 0;
  /// Count groups of notices processed together.
  std::uint64_t notifier_batches = 0;
  /// Count wake notifications directed at compute workers.
  std::uint64_t worker_notifications = 0;
  /// Count attempts to select work for a processor.
  std::uint64_t selection_attempts = 0;
  /// Count selection attempts that found no work to dispatch.
  std::uint64_t empty_selections = 0;
  /// Indicate that some requested measurements could not be collected.
  bool incomplete = false;
};
MMLTK_REFLECT_FIELDS(CompileExecutionCosts)

/// Summarize execution capacity, class activity, pressure and optional timing observations.
struct CompileExecutionSnapshot {
  /// Size the class-indexed observation fields.
  static constexpr std::size_t classes = static_cast<std::size_t>(CompileWorkClass::Count);
  /// Flag classes with producers, outstanding records or running work.
  std::array<bool, classes> live{};
  /// Count protected physical lanes assigned to each class.
  std::array<std::size_t, classes> baseline{};
  /// Count nonrunning records eligible for dispatch by class.
  std::array<std::size_t, classes> ready{};
  /// Count running tasks and service grants assigned to each class.
  std::array<std::size_t, classes> running{};
  /// Count blocked work by the condition delaying it.
  std::array<std::size_t, static_cast<std::size_t>(CompileParkReason::Count)> parked{};
  /// Count physical lanes without a protected class assignment.
  std::size_t elastic = 0;
  /// Report active CPU usage from the admission ledger.
  std::size_t active = 0;
  /// Count processors assigned to external callers.
  std::size_t external = 0;
  /// Count in-progress service CPU grants.
  std::size_t services = 0;
  /// Report the number of scheduler records currently claimed.
  std::size_t records = 0;
  /// Report the maximum simultaneous claimed records.
  std::size_t record_limit = 0;
  /// Summarize the applied resource charges across the execution.
  CompileResources resources{};
  /// Give the transient byte budget against which new draws are evaluated.
  std::uint64_t byte_target = 0;
  /// Measure the ordinary locked workspace budget in bytes.
  std::uint64_t normal_locked = 0;
  /// Measure physical workspace including materialized oversized storage.
  std::uint64_t resident = 0;
  /// Report requested bytes leased from ordinary backing, excluding alignment padding.
  std::uint64_t leased = 0;
  /// Measure the materialized exceptional allocation in bytes.
  std::uint64_t exceptional = 0;
  /// Record peak resident bytes during exceptional allocation, including the normal budget.
  std::uint64_t exceptional_peak = 0;
  /// Measure admitted opaque library storage in bytes.
  std::uint64_t opaque_library = 0;
  /// Report workspace protected for completion work.
  std::uint64_t protected_workspace = 0;
  /// Measure capacity shared by source processing.
  std::uint64_t shared_workspace = 0;
  /// Report oversized bytes reserved before or during physical use.
  std::uint64_t exceptional_reserved = 0;
  /// Count ordinary leases that revisit previously used memory.
  std::uint64_t workspace_reuses = 0;
  /// Count observed retirements of materialized exceptional workspace.
  std::uint64_t physical_retirements = 0;
  /// Give the execution's descriptor capacity.
  std::size_t descriptor_limit = 0;
  /// Accumulate successful task record admissions when enabled.
  std::uint64_t admitted = 0;
  /// Accumulate settled record returns when enabled.
  std::uint64_t completed = 0;
  /// Count physical task calls by kind when observation is enabled.
  std::array<std::uint64_t, static_cast<std::size_t>(CompileTaskKind::Count)> task_completed{};
  /// Sum observed execution time per task kind in nanoseconds.
  std::array<std::uint64_t, static_cast<std::size_t>(CompileTaskKind::Count)> task_duration_ns{};
  /// Record the longest observed call per task kind in nanoseconds.
  std::array<std::uint64_t, static_cast<std::size_t>(CompileTaskKind::Count)>
      task_max_duration_ns{};
  /// Attach details of a particular reservation attempt when requested.
  std::optional<CompileReservationObservation> reservation;
  /// Report contiguous free space and physical workspace occupancy.
  CompileArenaObservation arena{};
  /// Include the optional overhead counters from the same execution.
  CompileExecutionCosts costs{};
  /// Supply individual admission decisions when detailed observation is active.
  std::vector<CompileAdmissionObservation> demands;
  /// Accumulate task-body wall time by kind in nanoseconds.
  std::array<std::uint64_t, static_cast<std::size_t>(CompileTaskKind::Count)> task_body_ns{};
  /// Accumulate task CPU time by kind in nanoseconds.
  std::array<std::uint64_t, static_cast<std::size_t>(CompileTaskKind::Count)> task_cpu_ns{};
  /// Sum latency between becoming ready and starting work by kind in nanoseconds.
  std::array<std::uint64_t, static_cast<std::size_t>(CompileTaskKind::Count)> ready_to_start_ns{};
};
MMLTK_REFLECT_FIELDS(CompileExecutionSnapshot)
class CompileResourceWait;

/// Schedule bounded compiler work and dependent services against one shared resource budget.
class CompileExecution final {
  struct Impl;
  struct Job;
  struct Demand;
  struct CompletionState;
  struct DependencyState;
  /// Use the allowance's shared owner to account for resource ancestry.
  using Credits = CompileAllowance::Credits;
  friend class CompileResourceWait;
  /// Attempt an immediate grant and optionally record evidence of the admission decision.
  std::optional<CompileAllowance> try_reserve_observed(CompileResources, const CompileAllowance&,
                                                       std::source_location,
                                                       CompileExecutionSnapshot*);

public:
  /// Initialize workers, placement and limits with optional cancellation and diagnostic delivery.
  explicit CompileExecution(std::size_t workers, std::span<const int> cpus = {},
                            CompileExecutionLimits = {},
                            mmltk::common::concurrency::CancellationObservation = {},
                            CompileExecutionObserver = {},
                            std::exception_ptr cancellation_error = {});
  /// Stop dispatch and retire execution resources through their owning workers.
  ~CompileExecution();
  /// Keep a single owner for the scheduler and its worker threads.
  CompileExecution(const CompileExecution&) = delete;
  /// Prevent replacement of a running scheduler through assignment.
  CompileExecution& operator=(const CompileExecution&) = delete;

  /// Keep a class live while its source can produce work.
  class Producer final {
  public:
    /// Create an empty producer without reserving a class baseline.
    Producer() = default;
    /// Close any live registration when the producer leaves scope.
    ~Producer();
    /// Transfer the registration without incrementing its producer count.
    Producer(Producer&&) noexcept;
    /// Close the current registration before taking the incoming one.
    Producer& operator=(Producer&&) noexcept;
    /// Prohibit duplicating a producer's single registration.
    Producer(const Producer&) = delete;
    /// Require an ownership transfer when replacing a producer.
    Producer& operator=(const Producer&) = delete;
    /// Remove the live producer once and permit baseline redistribution.
    void close() noexcept;

  private:
    friend class CompileExecution;
    /// Adopt a registration for the supplied class in the shared scheduler.
    Producer(std::shared_ptr<Impl>, CompileWorkClass);
    /// Keep the scheduler state available until the registration closes.
    std::shared_ptr<Impl> owner_;
    /// Identify the class receiving this producer's baseline demand.
    CompileWorkClass class_ = CompileWorkClass::Count;
  };

  /// Register a source of work and return the guard that withdraws its class demand.
  [[nodiscard]] Producer open_class(CompileWorkClass);
  // Each task owns its completion independently of reusable scheduler records.
  // Subscribers run once, outside locks, and only post completion/ready work.
  class CompletionSource;

  /// Observe one task's outcome independently of its reusable scheduler record.
  class Completion final {
  public:
    /// Construct an empty handle whose wait succeeds immediately.
    Completion() = default;

    /// Test whether a completion state is attached.
    [[nodiscard]] explicit operator bool() const noexcept { return bool(state_); }

    /// Return true for empty handles and for tasks with a settled result.
    [[nodiscard]] bool ready() const;
    /// Return the recorded exception without blocking for completion.
    [[nodiscard]] std::exception_ptr failure() const;
    /// Wait off the owning CPU lanes and rethrow the terminal failure if present.
    void wait() const;
    /// Deliver the result once outside the state lock, immediately for a settled or empty handle.
    /// Subscribers should only post follow-up work.
    void subscribe(std::function<void(std::exception_ptr)>) const;
    /// Request withdrawal of the associated unfinished record without cancelling a later user of
    /// that record.
    void cancel() const noexcept;

  private:
    friend class CompileExecution;
    friend class CompletionSource;
    friend struct Impl;

    /// Attach a handle to a shared result without retaining the task record.
    explicit Completion(std::shared_ptr<CompletionState> state) : state_(std::move(state)) {}

    /// Keep terminal status and subscriptions available after record recycling.
    std::shared_ptr<CompletionState> state_;
  };

  /// Allow externally completed work to publish through the same completion interface.
  class CompletionSource final {
  public:
    /// Create pending completion state optionally associated with an execution.
    explicit CompletionSource(CompileExecution* owner = nullptr);

    /// Return a new observer sharing this source's outcome.
    [[nodiscard]] Completion completion() const { return Completion(state_); }

    /// Settle pending observers once with success or the supplied failure, ignoring subsequent
    /// attempts.
    void settle(std::exception_ptr = {}) const noexcept;

  private:
    /// Share the externally controlled result with every returned observer.
    std::shared_ptr<CompletionState> state_;
  };

  /// Coordinate parked jobs with a generation counter to avoid missed notifications.
  class Dependency final {
  public:
    /// Bind a dependency to one scheduler's admission lock.
    explicit Dependency(CompileExecution&);
    /// Read the generation before testing the caller's own readiness condition.
    [[nodiscard]] std::uint64_t generation() const;
    /// Advance the generation and enqueue remaining jobs parked on this dependency.
    void notify() noexcept;

  private:
    friend class CompileExecution;
    friend struct Impl;
    /// Retain the generation and weak wait list shared with subscribers.
    std::shared_ptr<DependencyState> state_;
  };

  /// Register retirement of separately allocated per-lane source scratch owned outside the supplied
  /// arenas.
  class Workspace final {
  public:
    /// Bind the source owner's lane retirement callback to this execution.
    Workspace(CompileExecution&, std::function<void(std::size_t)> retire);
    /// Settle outstanding uses and release cached storage before the workspace owner disappears.
    ~Workspace();
    /// Keep lane-retirement identity tied to the original workspace.
    Workspace(const Workspace&) = delete;
    /// Prevent reassignment while lanes may reference this workspace.
    Workspace& operator=(const Workspace&) = delete;

  private:
    friend class CompileExecution;
    friend struct Impl;
    /// Borrow the scheduler responsible for lane retirement.
    CompileExecution& owner_;
    /// Release the actual source backing on the specified lane.
    std::function<void(std::size_t)> retire_;
    /// Track active workspace use during retirement.
    bool active_ = false;
    /// Preserve the first scratch release failure for the owning operation.
    std::exception_ptr failure_;
  };

  /// Specify a bounded schedulable operation and the resources it requires.
  struct Task {
    /// Choose the ready queue and CPU allocation class for this operation.
    CompileTaskKind kind = CompileTaskKind::Metadata;
    /// Declare all resources required to start the task.
    CompileResources resources{};
    /// Receive the physical lane index and its admitted allowance.
    std::function<void(std::size_t, const CompileAllowance&)> work{};
    /// Transfer already granted resources covering the complete task request.
    CompileAllowance allowance{};
    /// Retain an upstream grant for dependent descriptor and byte accounting.
    CompileAllowance parent{};
    /// Borrow the source scratch owner for lane-local reuse and retirement.
    Workspace* workspace = nullptr;
    /// Permit finite loans only for bounded consumers of retained immutable inputs.
    bool finite_consumer = false;
    /// Allow compatible scratch to remain charged on the lane between tasks.
    bool retain_workspace = true;
    /// Receive the terminal exception or null once task inputs have retired.
    std::function<void(std::exception_ptr)> completed{};
  };

  /// Hold a successor record across external work without occupying a CPU. Cancellation and join
  /// wait for surrender of that record. The original task completes normally. Its successor uses
  /// the retained slot after callbacks finish. Successful submission consumes the slot and
  /// destruction releases an unused one.
  class Continuation final {
  public:
    /// Create an empty successor handle.
    Continuation() = default;
    /// Return the unused record to the execution on destruction.
    ~Continuation();
    /// Move the record and allowance together, emptying the old owner.
    Continuation(Continuation&&) noexcept;
    /// Release any held record before accepting a replacement.
    Continuation& operator=(Continuation&&) noexcept;
    /// Prevent two callers from submitting through one retained record.
    Continuation(const Continuation&) = delete;
    /// Disallow copying a successor reservation over another.
    Continuation& operator=(const Continuation&) = delete;

    /// Test whether an unconsumed record remains attached.
    [[nodiscard]] explicit operator bool() const noexcept { return bool(owner_); }

    /// Submit the designated successor after predecessor callbacks finish, consuming custody only
    /// on success.
    [[nodiscard]] std::optional<Completion> try_submit(Task);

    /// Borrow the resource grant retained for the successor.
    [[nodiscard]] const CompileAllowance& allowance() const noexcept { return allowance_; }

  private:
    friend class CompileExecution;
    /// Adopt the record's completion identity and reserved allowance.
    Continuation(std::shared_ptr<Impl>, std::shared_ptr<CompletionState>);
    /// Surrender an unused successor so retirement can proceed.
    void release() noexcept;
    /// Keep the scheduling owner alive while external work retains its record.
    std::shared_ptr<Impl> owner_;
    /// Identify the precise record use being held for its successor.
    std::shared_ptr<CompletionState> completion_;
    /// Retain the reserved resource envelope without an active processor.
    CompileAllowance allowance_;
  };

  /// Reserve the full envelope and a successor record together or return empty with neither held.
  [[nodiscard]] std::optional<Continuation> try_retain(CompileTaskKind, CompileResources = {},
                                                       const CompileAllowance& parent = {},
                                                       bool finite_consumer = false,
                                                       CompileResourceDenial* = nullptr);
  /// Retry a pending continuation demand, consuming its registration only on success.
  [[nodiscard]] std::optional<Continuation> try_retain(CompileResourceWait&,
                                                       CompileResourceDenial* = nullptr);
  /// Keep the current record for a named successor while the current task still settles its own
  /// result.
  [[nodiscard]] Continuation retain_current(CompileTaskKind successor);
  /// Attempt immediate task admission and return empty when no eligible record is available.
  [[nodiscard]] std::optional<Completion> try_submit(Task);
  /// Wait off the execution lanes for record capacity and return the admitted task's completion.
  [[nodiscard]] Completion submit(Task);
  /// Atomically subscribe a task to the previously observed dependency generation or schedule it if
  /// the generation changed. Read that generation before testing the product predicate.
  [[nodiscard]] std::optional<Completion> try_subscribe(Dependency&, std::uint64_t observed, Task);
  /// Wake the matching dependency-blocked completion early if it still belongs to this execution.
  void resume(const Completion&) noexcept;
  /// Propagate the execution's first failure and wake blocked work.
  void fail(std::exception_ptr) noexcept;
  /// Interrupt the execution and wake waiters while retaining outstanding physical ownership.
  void cancel() noexcept;
  /// Return the first failure, cancellation or retirement cause in that order, or empty while
  /// active.
  [[nodiscard]] std::exception_ptr interruption() const noexcept;
  /// Wait outside CPU lanes for all records to return and propagate any terminal cause.
  void join();
  /// Cancel and drain records, compute lanes, services and idle scratch before clearing the
  /// attempt's failure and stop state.
  void retire_attempt() noexcept;
  /// Test whether the calling thread is executing a frame for this scheduler.
  [[nodiscard]] bool on_lane() const noexcept;
  /// Return the calling worker's physical lane or throw outside this execution.
  [[nodiscard]] std::size_t current_lane() const;
  /// Share the active task grant or throw when called outside its CPU frame.
  [[nodiscard]] CompileAllowance current_allowance() const;
  /// Return the number of configured physical execution lanes.
  [[nodiscard]] std::size_t workers() const noexcept;
  /// Borrow the ordered CPU identifiers for the lifetime of the execution.
  [[nodiscard]] std::span<const int> cpus() const noexcept;
  /// Borrow the resolved storage plan used to provision this execution.
  [[nodiscard]] const CompileWorkspacePlan& workspace_plan() const noexcept;
  /// Report the largest compatible normal region in bytes, regardless of current occupancy.
  [[nodiscard]] std::size_t workspace_capacity(
      bool completion = false, CompileWorkClass = CompileWorkClass::Count,
      CompileWorkspaceWindow = CompileWorkspaceWindow::Task) const noexcept;
  /// Capture scheduler and resource state, including requested diagnostics.
  [[nodiscard]] CompileExecutionSnapshot snapshot() const;
  /// Return the byte target used for transient resource admission.
  [[nodiscard]] std::uint64_t transient_target() const noexcept;
  /// Report the descriptor budget available to compiler work.
  [[nodiscard]] std::size_t descriptor_limit() const noexcept;
  /// Read the current aggregate resource charges under the admission lock.
  [[nodiscard]] CompileResources resource_usage() const;
  /// Test for waiting resource draws or parked jobs needing capacity.
  [[nodiscard]] bool resource_pressure() const;
  /// Determine whether releasing the specified quiescent owners would help a blocked demand, even
  /// when further releases are required. Only include credits their physical owners will retire
  /// after freeing backing.
  [[nodiscard]] bool reclamation_useful(const CompileAllowance& workspace,
                                        const CompileAllowance& descriptors = {}) const;
  /// Check for exceptional work that requires every ordinary workspace to retire.
  [[nodiscard]] bool oversized_workspace_pending() const;
  /// Capture the current admission generation before inspecting an external condition.
  [[nodiscard]] std::uint64_t admission_generation() const;
  /// Wait off the compute lanes for a generation change or deadline and propagate interruption.
  void wait_for_admission_change(std::uint64_t, std::chrono::steady_clock::time_point deadline =
                                                    std::chrono::steady_clock::time_point::max());
  /// Wake callers to reconsider owner state after an external change.
  void notify_change(CompileChange) noexcept;
  /// Read the generation specific to resource eligibility.
  [[nodiscard]] std::uint64_t resource_generation() const;

  /// Subscribe an owner to selected readiness changes without assigning it a compute task.
  class Readiness final {
  public:
    /// Describe the accumulated causes delivered in one notification.
    struct Changes {
      /// Identify the combined change kinds since the pending delivery was established.
      CompileChange causes = CompileChange::None;
      /// Request a resource retry only for relevant changes outside a failed local attempt.
      bool retry = false;
    };

    /// Borrow the registration through callback return, including during construction and teardown.
    using Callback = std::function<void(Readiness&, Changes)>;
    /// Register selected interests and an optional callback with the execution.
    Readiness(CompileExecution&, CompileChange interests, Callback = {});
    /// Notify only this owner while advancing the shared wait generation.
    void notify() noexcept;
    /// Replace the set of execution changes that interest this registration.
    void interests(CompileChange) noexcept;
    /// Capture the owner's generation before checking its own condition.
    [[nodiscard]] std::uint64_t generation() const;
    /// Block until the selected notification generation changes or the execution is interrupted.
    void wait(std::uint64_t observed);
    /// Unregister and wait for active callbacks before releasing borrowed owner state.
    ~Readiness();
    /// Keep the callback identity bound to a single registration.
    Readiness(const Readiness&) = delete;
    /// Prevent assignment that could invalidate a borrowed callback owner.
    Readiness& operator=(const Readiness&) = delete;

    /// Attribute local admission changes to one attempt so its own rollback cannot trigger a retry
    /// loop. Other subscriptions still see changes during the attempt.
    class Attempt final {
    public:
      /// Begin thread-local attribution for a nonblocking resource draw and its rollback.
      explicit Attempt(Readiness*);
      /// Restore the enclosing attempt and finish accounting for local changes.
      ~Attempt();
      /// Disallow copying a live thread-local attribution scope.
      Attempt(const Attempt&) = delete;
      /// Keep attempt nesting stable by prohibiting assignment.
      Attempt& operator=(const Attempt&) = delete;

      /// Mark the complete draw successful so its changes can participate in retry.
      void commit() noexcept { committed_ = true; }

    private:
      friend struct Impl;
      /// Track the current attempt on the executing thread.
      static thread_local Attempt* current_;
      /// Identify the subscriber whose local rollback should not request a retry.
      Readiness* owner_;
      /// Restore this enclosing attempt when the scope ends.
      Attempt* previous_;
      /// Accumulate changes raised during the current attempt.
      CompileChange causes_ = CompileChange::None;
      /// Remember whether the entire resource draw succeeded.
      bool committed_ = false;
    };

  private:
    struct State;
    friend struct Impl;
    /// Borrow the execution whose changes feed this registration.
    CompileExecution& owner_;
    /// Keep delivery and wait state alive through final callback settlement.
    std::shared_ptr<State> state_;
  };

  /// Compute retry costs for quiescent grants that will be returned before registration, counting
  /// shared ancestry and padding once. The estimate preserves no ownership.
  [[nodiscard]] CompileRetryCustody retry_custody(CompileResources failed,
                                                  std::span<const CompileAllowance> returning,
                                                  const CompileAllowance& failed_parent = {},
                                                  const CompileAllowance& retry_parent = {}) const;
  /// Register a failed resource draw so its pressure remains visible across retries.
  [[nodiscard]] std::unique_ptr<CompileResourceWait> defer_resources(
      CompileResources = {}, const CompileAllowance& parent = {}, CompileRetryCustody = {});
  /// Register an immutable successor request whose age survives unsuccessful admission attempts.
  [[nodiscard]] std::unique_ptr<CompileResourceWait> defer_continuation(
      CompileTaskKind, CompileResources = {}, const CompileAllowance& parent = {},
      bool finite_consumer = false);
  /// Reject requests that cannot fit the static processor or descriptor constraints.
  void require_feasible(CompileResources) const;
  /// Calculate the per-request descriptor bound after protecting consumer capacity.
  [[nodiscard]] std::size_t descriptor_ceiling(CompileResources) const;
  /// Attempt a resource reservation without blocking and optionally identify its source for
  /// diagnostics.
  [[nodiscard]] std::optional<CompileAllowance> try_reserve(
      CompileResources, const CompileAllowance& parent = {},
      std::source_location = std::source_location::current());
  /// Wait for a feasible grant or propagate interruption while preserving the optional parent's
  /// promises.
  [[nodiscard]] CompileAllowance reserve(CompileResources, const CompileAllowance& parent = {},
                                         std::source_location = std::source_location::current());
  /// Adjust a standalone workspace charge off the compute lanes, returning false for busy or
  /// over-budget growth and rejecting shared loans or arena storage.
  [[nodiscard]] bool try_resize_workspace(const CompileAllowance&, std::uint64_t,
                                          bool retain_capacity = false);
  /// Lend the unused portion beyond a live prefix during the callback and reclaim all draws before
  /// leaving.
  void with_unused_workspace(const CompileAllowance&, std::uint64_t live_bytes,
                             const std::function<void()>&);
  /// Run one bounded operation with an optional existing allowance and settle its completion.
  void run(CompileTaskKind, CompileResources, const std::function<void(std::size_t)>&,
           CompileAllowance = {});
  /// Apply indexed work with uniform resource demand and an optional per-lane retirement callback.
  void for_each(CompileTaskKind, std::size_t, CompileResources,
                const std::function<void(std::size_t)>&,
                const std::function<void(std::size_t)>& retire = {});
  /// Apply indexed work with demand calculated per item and optional scratch retirement.
  void for_each(CompileTaskKind, std::size_t, const std::function<CompileResources(std::size_t)>&,
                const std::function<void(std::size_t)>&,
                const std::function<void(std::size_t)>& retire = {});
  /// Process indexed requests using a caller-managed workspace for lane-local reuse.
  void for_each(CompileTaskKind, std::size_t, const std::function<CompileResources(std::size_t)>&,
                const std::function<void(std::size_t)>&, Workspace&);
  /// Run a nonblocking selection on the current CPU lane and check cancellation before and after.
  void cooperate();
  // File/Curl CPU-bearing pumps replace a compute lane while active. A service's
  // Producer retains the waiting baseline; this short grant covers only a pump.
  class ServiceDemand;

  /// Borrow a CPU lane for one file or transfer service pump.
  class ServiceGrant final {
  public:
    /// Represent the absence of an active service grant.
    ServiceGrant() = default;
    /// Return the borrowed processor to the scheduler on scope exit.
    ~ServiceGrant();
    /// Transfer the granted processor and class without another admission.
    ServiceGrant(ServiceGrant&&) noexcept;
    /// Return an old lane before adopting a new service grant.
    ServiceGrant& operator=(ServiceGrant&&) noexcept;
    /// Prevent duplicate ownership of one physical processor.
    ServiceGrant(const ServiceGrant&) = delete;
    /// Prohibit copying a grant into another service owner.
    ServiceGrant& operator=(const ServiceGrant&) = delete;
    /// Return the assigned processor identifier or minus one for an empty service grant.
    [[nodiscard]] int cpu() const noexcept;

    /// Identify the work class receiving this processor grant.
    [[nodiscard]] CompileWorkClass work_class() const noexcept { return class_; }

  private:
    friend class CompileExecution;
    friend class ServiceDemand;
    /// Bind an admitted service class to a specific lane.
    ServiceGrant(std::shared_ptr<Impl>, CompileWorkClass, std::size_t);
    /// Release the service claim and wake competing processors or work classes.
    void release() noexcept;
    /// Retain execution state until the lane can be returned.
    std::shared_ptr<Impl> owner_;
    /// Remember the service class charged for this grant.
    CompileWorkClass class_ = CompileWorkClass::Count;
    /// Locate the occupied physical processor in scheduler order.
    std::size_t lane_ = 0;
  };

  /// Advertise which classes a service can dispatch without claiming a producer or a physical
  /// operation. Keep demand armed across unsuccessful probes until dispatch capacity actually
  /// changes.
  class ServiceDemand final {
  public:
    /// Represent the bounded set of alternative work classes accepted by this service.
    using Classes = std::array<bool, static_cast<std::size_t>(CompileWorkClass::Count)>;
    /// Associate the service's readiness demand with one execution.
    explicit ServiceDemand(CompileExecution&);
    /// Withdraw outstanding demand when the dispatcher leaves scope.
    ~ServiceDemand();
    /// Keep one registration for each service's alternatives.
    ServiceDemand(const ServiceDemand&) = delete;
    /// Prohibit reassignment that could leave old demand armed.
    ServiceDemand& operator=(const ServiceDemand&) = delete;
    /// Change the advertised classes only when the service's dispatch capacity changes.
    void update(const Classes&) noexcept;
    /// Attempt a grant under serialized owner access. Success clears the demand and refusal leaves
    /// it armed for a readiness wake.
    [[nodiscard]] std::optional<ServiceGrant> try_grant(std::stop_token local_stop = {});

  private:
    friend class CompileExecution;
    /// Adjust class waiter counts and eligibility while holding the scheduler lock.
    void update_locked(const Classes&) noexcept;
    /// Select an eligible service lane under the admission lock with optional local interruption.
    [[nodiscard]] std::optional<ServiceGrant> try_grant_locked(std::stop_token);
    /// Retain the scheduler state needed to update or withdraw this demand.
    std::shared_ptr<Impl> owner_;
    /// Track the alternatives still advertised by the dispatcher.
    Classes pending_{};
  };

  /// Wait off the compute lanes for a service processor or throw on local cancellation without
  /// stopping the execution.
  [[nodiscard]] ServiceGrant service_grant(CompileWorkClass, std::stop_token local_stop = {});

private:
  /// Settle active references to a workspace and retire its per-lane scratch.
  void retire_workspace(Workspace*) noexcept;
  /// Validate and admit a task with an optional dependency and observed generation.
  [[nodiscard]] std::optional<Completion> submit_impl(Task, const std::shared_ptr<DependencyState>&,
                                                      std::uint64_t);
  /// Dispatch indexed work within bounded record capacity and settle outstanding items before
  /// returning.
  void for_each_impl(CompileTaskKind, std::size_t,
                     const std::function<CompileResources(std::size_t)>&,
                     const std::function<void(std::size_t)>&, Workspace*);
  /// Reserve a successor record and its resources together, retaining denial information for failed
  /// draws.
  std::optional<Continuation> retain(CompileTaskKind, CompileResources, const CompileAllowance&,
                                     bool, CompileResourceDenial*, CompileResourceWait*);
  /// Share scheduler ownership with outstanding producer, continuation and service handles.
  std::shared_ptr<Impl> impl_;
};

/// Keep an external demand visible to the admission scheduler while its caller waits.
class CompileResourceWait final {
public:
  /// Withdraw demand and release pressure and fairness claims on destruction.
  ~CompileResourceWait();
  /// Replace an external draw without unregistering pressure. Identical retries are inert and
  /// continuation demands are immutable.
  void update(CompileResources, const CompileAllowance& parent = {}, CompileRetryCustody = {});
  /// Prevent a second registration from sharing this waiter's withdrawal duty.
  CompileResourceWait(const CompileResourceWait&) = delete;
  /// Preserve the identity of a registered wait across retries by forbidding assignment.
  CompileResourceWait& operator=(const CompileResourceWait&) = delete;

private:
  friend class CompileExecution;
  struct State;
  /// Register a resource or successor demand with its existing grants and retry costs.
  explicit CompileResourceWait(std::shared_ptr<CompileExecution::Impl>, CompileTaskKind,
                               CompileResources, CompileAllowance, bool, CompileRetryCustody = {});
  /// Own the scheduler registration and its embedded queue links.
  std::unique_ptr<State> state_;
};
}  // namespace mmltk::backend::data::detail
