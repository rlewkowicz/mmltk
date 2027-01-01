#pragma once
#include "controller/services/progress_observer.h"
#include <sys/types.h>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <inplace_vector>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "common/concurrency/event_cancellation.h"
#include "common/io/scoped_fd.h"
#include "controller/contracts/compute.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "frameworks/process/subprocess_utils.h"
#include "frameworks/gpu/memory/device_dma_session.h"

namespace mmltk::controller::services {
/// Read up to 64 KiB of captured training output per pass by default.
inline constexpr std::size_t kTrainProcessReadBudget = std::size_t{64U} * 1024U;

/// Application-facing observation of a training worker’s latest durable and transient progress.
struct TrainProcessProgress final {
  /// Compute phase, counters and status suitable for application updates.
  mmltk::controller::contracts::ComputeProgress progress;
  /// Checkpoint location reported by the training session when available.
  std::filesystem::path checkpoint_path{};
  /// Optional observed metrics record for the current attempt.
  std::optional<mmltk::backend::models::rfdetr::TrainingRecord> metrics{};
  /// Dataset identities associated with the reported work.
  mmltk::backend::models::rfdetr::TrainingSources sources{};
  /// Evidence of what training state has reached durable storage.
  mmltk::backend::models::rfdetr::TrainingPersistence persistence{};
  /// Worker-reported failure explanation when present.
  std::string failure{};
};
/// Physical service result mapped into the public compute outcome by local training.
enum class TrainProcessExitOutcome : std::uint8_t {
  /// The child completed successfully and physical cleanup passed.
  Succeeded,
  /// Setup, execution or cleanup prevented successful completion.
  Failed,
  /// The requested stop accounts for the observed termination.
  Cancelled
};

/// Terminal process evidence with any matching final training record.
struct TrainProcessExit final {
  /// Service-level interpretation of child settlement.
  TrainProcessExitOutcome outcome = TrainProcessExitOutcome::Failed;
  /// Raw wait status retained for process diagnostics.
  std::int32_t wait_status = 0;
  /// Decoded exit code when the process exited normally.
  std::int32_t exit_code = 0;
  /// Terminating signal when the process was killed.
  std::int32_t signal_number = 0;
  /// The child reported an error before executing the training command.
  bool setup_failure = false;
  /// Last recoverable observation collected during terminal settlement.
  std::optional<TrainProcessProgress> final_progress;
  /// Reason for failed execution including any selected rank cause.
  std::string error;
};

/// Optional launch controls for cancellation, diagnostics and GPU memory handoff.
struct TrainProcessOptions final {
  /// Override both normal escalation and cooperative drain delays with a positive number of
  /// milliseconds.
  std::optional<std::chrono::milliseconds> escalation_delay{};
  /// Optional trace target retained during process supervision.
  RuntimeDiagnosticTarget diagnostics{};
  /// Borrow a DMA session during launch to prepare child-owned access.
  const mmltk::frameworks::gpu::DeviceDmaSession* source_memory{};
};
/// Separates per-run training stop capabilities from other cancellation domains.
struct TrainProcessStopTag;
/// Mint one stop pair and retain the source in the requesting system.
using TrainProcessStopSource =
    mmltk::common::concurrency::EventCancellationSource<TrainProcessStopTag, false>;
/// Transfer the matching stop descriptor exclusively to one process run.
using TrainProcessStopToken =
    mmltk::common::concurrency::EventCancellationToken<TrainProcessStopTag>;

/// Collected terminal evidence and retained console output.
struct TrainProcessRunResult final {
  /// Final process disposition after group settlement.
  TrainProcessExit terminal;
  /// Initial console bytes retained by synchronous execution, capped at 64 KiB even when later
  /// output is scanned for failures.
  std::string output;
};

/// Borrow a progress receiver for the duration of synchronous process execution.
using TrainProcessProgressObserver = ProgressObserver<TrainProcessProgress>;

/// Owns one training process group, Linux readiness handles and exact terminal reaping.
class TrainProcessClient final {
public:
  /// Start without an active child or readiness descriptors.
  TrainProcessClient() noexcept;
  /// Force settlement of remaining child custody before destruction.
  ~TrainProcessClient() noexcept;
  /// Keep process-group cleanup responsibility unique.
  TrainProcessClient(const TrainProcessClient&) = delete;
  /// Prevent replacement by copying process handles.
  TrainProcessClient& operator=(const TrainProcessClient&) = delete;
  /// Transfer owned process state and readiness resources.
  TrainProcessClient(TrainProcessClient&&) noexcept;
  /// Disallow assignment over an existing process owner.
  TrainProcessClient& operator=(TrainProcessClient&&) noexcept = delete;
  /// Launch a captured process group with prepared output and optional DMA access, throwing on
  /// invalid options or parent-side setup failure.
  [[nodiscard]] static TrainProcessClient launch(
      const mmltk::backend::models::rfdetr::TrainRequest& request,
      const std::filesystem::path& cli_path, std::string_view fallback_preset_name = {},
      TrainProcessOptions options = {});
  /// Check for installed state whose terminal observation has yet to be consumed.
  [[nodiscard]] bool active() const noexcept;
  /// Return the controlled group identifier or minus one when absent.
  [[nodiscard]] std::int32_t process_group_id() const noexcept;
  /// Borrow the captured output descriptor until EOF or teardown.
  [[nodiscard]] int stdout_fd() const noexcept;
  /// Borrow the root process descriptor for termination readiness.
  [[nodiscard]] int pid_fd() const noexcept;
  /// Borrow the child setup failure channel while available.
  [[nodiscard]] int setup_error_fd() const noexcept;
  /// Borrow the filesystem notification descriptor for progress changes.
  [[nodiscard]] int progress_fd() const noexcept;
  /// Borrow the event counter signaled by stop requests.
  [[nodiscard]] int control_fd() const noexcept;
  /// Borrow the combined lifecycle descriptor for deadlines, DMA failures and member exits.
  [[nodiscard]] int escalation_fd() const noexcept;
  /// Latch a stop, preserving any stronger force request, and report whether notification
  /// succeeded.
  [[nodiscard]] bool request_stop(bool force) noexcept;
  /// Drain control readiness and initiate cooperative, graceful or forced shutdown as required.
  [[nodiscard]] bool consume_stop_request();
  /// Consume lifecycle events and return true when a deadline triggers forced termination.
  [[nodiscard]] bool consume_escalation();
  /// Return the byte count consumed up to budget, scanning for failures even beyond the caller’s
  /// retention limit.
  std::size_t consume_output(std::string& output, std::size_t budget = kTrainProcessReadBudget,
                             std::size_t retention_limit = std::numeric_limits<std::size_t>::max());
  /// Return a refreshed observation after relevant publications or status changes, throwing on
  /// unrecoverable invalid progress.
  [[nodiscard]] std::optional<TrainProcessProgress> consume_progress();
  /// Return one exit after group cleanup and late output drain, returning empty while pending and
  /// rethrowing invalid final progress for otherwise clean exits.
  [[nodiscard]] std::optional<TrainProcessExit> consume_exit(
      std::string* retained_output = nullptr);
  /// Force group shutdown and reap the child, terminating if remaining group settlement cannot be
  /// established safely.
  void force_reap() noexcept;
  /// Consume one stop token and drive an active run to settlement, notifying the borrowed observer
  /// of progress.
  [[nodiscard]] TrainProcessRunResult Run(TrainProcessStopToken token,
                                          TrainProcessProgressObserver progress = {});

private:
  /// Per-run custody, readiness and parsing state retained across nonblocking service calls.
  struct State final {
    /// A tracked process-group member paired with its stable exit handle.
    struct GroupMember final {
      /// Numeric child identity used to associate lifecycle events.
      pid_t pid = -1;
      /// Owned descriptor identifying this member through exit.
      mmltk::common::io::ScopedFd pidfd;
    };

    /// Track at most 16 live members of the process group, including the root when observed.
    static constexpr std::size_t kGroupMemberCapacity = 16U;
    /// Check whether the candidate PID already has a retained watch.
    [[nodiscard]] bool tracks(pid_t candidate) const noexcept;
    /// Discover outstanding members and register their exit descriptors.
    void refresh_group_members();
    /// Handle DMA failure, timer expiry and member termination without blocking.
    [[nodiscard]] bool consume_lifecycle();
    /// Retain up to 3072 bytes from each recognized fatal line.
    static constexpr std::size_t kFailureCapacity = 3072U;
    /// Scan every output byte for a fatal envelope, even beyond console retention.
    void consume_failure_byte(char byte);
    /// Prefer an explicitly retained first cause, otherwise rank complete fatal lines by
    /// specificity and text and bound cleanup after the first failure.
    void finish_failure_line();
    /// Bounded text accumulated from the current fatal line.
    std::string failure_line;
    /// Explicitly retained first cause or the most specific diagnostic selected across rank
    /// failures.
    std::string failure_cause;
    /// Optional receiver of execution and teardown observations.
    RuntimeDiagnosticTarget diagnostics;
    /// Child DMA access retained until physical source settlement.
    mmltk::frameworks::gpu::DeviceDmaChild source_memory;
    /// Matched prefix length of the fatal output marker.
    std::size_t fatal_marker = 0;
    /// A recognized envelope is accumulating its message.
    bool capturing_failure = false;
    /// An explicitly retained first cause prevents replacement by later diagnostics.
    bool claimed_failure = false;
    /// The next byte begins a new output line.
    bool failure_line_start = true;
    /// Training launcher identity until root reaping.
    pid_t pid = -1;
    /// Isolated group targeted for collective shutdown.
    pid_t group = -1;
    /// Owned handle tracking the root process lifetime.
    mmltk::common::io::ScopedFd pidfd;
    /// Read end of the captured console stream.
    mmltk::common::io::ScopedFd stdout_fd;
    /// Child handoff channel for failures before execution.
    mmltk::common::io::ScopedFd setup_fd;
    /// Directory notification handle observing progress publications.
    mmltk::common::io::ScopedFd progress_fd;
    /// Owner wake for asynchronous cancellation requests.
    mmltk::common::io::ScopedFd control_fd;
    /// Timer handle controlling forced shutdown.
    mmltk::common::io::ScopedFd escalation_fd;
    /// Combined readiness set for the timer, source failures and descendants.
    mmltk::common::io::ScopedFd lifecycle_fd;
    /// Bounded set of outstanding processes awaiting group quiescence.
    std::inplace_vector<GroupMember, kGroupMemberCapacity> group_members;
    /// Directory containing the selected training run’s publications.
    std::filesystem::path output_directory;
    /// Known dataset sources used to interpret progress records.
    mmltk::backend::models::rfdetr::TrainingSourceCatalog source_catalog;
    /// Optional requested deployment precision checked against reported progress.
    std::optional<mmltk::backend::models::rfdetr::DeploymentPrecision> requested_precision;
    /// Session identity established by validated progress evidence.
    std::string observed_run;
    /// Attempt identity constraining subsequent status and recovery.
    std::string observed_attempt;
    /// Known training selection constraining any recovered observation.
    std::optional<mmltk::backend::models::rfdetr::TrainingSelection> observed_selection;
    /// Deferred decode error retained while a live DMA borrower drains.
    std::exception_ptr progress_error;
    /// Preparation-stage observation available before normal training records.
    std::optional<mmltk::backend::models::rfdetr::TrainingPreparationProgress> preparation;
    /// Watch identifier used to filter directory notifications.
    int progress_watch = -1;
    /// Last observed publication sequence for progress reconciliation.
    std::uint64_t progress_sequence = 0U;
    /// Matched prefix length of the persistence failure marker.
    std::size_t persistence_marker = 0;
    /// A durable-write failure was detected in captured output.
    bool persistence_failed = false;
    /// A console observation requires refreshing progress without a file event.
    bool status_dirty = false;
    /// Root settlement retained until group cleanup finishes.
    mmltk::frameworks::process::ChildExit terminal{};
    /// A launcher coordinates ranks and receives graceful termination first.
    bool nested_launcher = false;
    /// The caller has requested that execution end.
    bool stop_requested = false;
    /// The strongest stop request requires immediate group termination.
    bool force_requested = false;
    /// Root wait status has already been collected.
    bool reaped = false;
    /// The requested cancellation accounts for the terminal disposition.
    bool stop_explains_exit = false;
    /// Descendant settlement is now being observed.
    bool group_tracking = false;
    /// No outstanding process-group work remains.
    bool group_quiesced = false;
    /// The DMA control channel received a cooperative stop.
    bool cooperative_stop = false;
    /// Graceful termination was sent to the launcher or group.
    bool term_sent = false;
    /// Forced group termination has already been issued.
    bool kill_sent = false;
    /// The one terminal observation has been delivered or consumed on failure.
    bool terminal_consumed = false;
    /// Delay forced escalation for five seconds by default, unless the launch options override this
    /// interval.
    std::chrono::milliseconds escalation_delay{std::chrono::seconds{5}};
    /// Cooperative source drain interval in milliseconds, normally the escalation delay plus the
    /// 30-second rank allowance.
    std::chrono::milliseconds stop_delay{};
    /// Monotonic deadline currently governing escalation.
    std::optional<std::chrono::steady_clock::time_point> escalation_deadline;
    /// Arm a monotonic shutdown deadline in milliseconds without extending an earlier pending
    /// deadline.
    void arm_escalation(std::chrono::milliseconds delay);
  };

  /// Adopt fully prepared child state after successful launch.
  explicit TrainProcessClient(State state) noexcept;
  /// Recover a compatible progress document constrained by known run and attempt evidence.
  [[nodiscard]] std::optional<mmltk::backend::models::rfdetr::TrainingProgressDocument>
  read_document(bool after_exit);
  /// Translate current or terminal training observations and validate application field limits.
  [[nodiscard]] std::optional<TrainProcessProgress> read_progress(bool after_exit = false);
  /// Owns the optional launched process and all associated handles.
  std::optional<State> state_;
};
}  // namespace mmltk::controller::services
