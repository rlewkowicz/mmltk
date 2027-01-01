#pragma once
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>
#include "common/io/scoped_fd.h"

/// Supervise Linux child processes, collect bounded output and acquire cancellable file locks.
namespace mmltk::frameworks::process {
/// Identify which operation failed between fork and exec so the parent can diagnose startup.
enum class ChildSetupStage : std::uint8_t {
  /// The child could not establish its own process group.
  SetProcessGroup,
  /// Routing captured output to the parent's pipe failed.
  RedirectOutput,
  /// The child could not redirect its error stream.
  RedirectErrors,
  /// A descriptor required after exec could not be preserved.
  PreserveDescriptor,
  /// The requested child environment could not be installed.
  SetEnvironment,
  /// The program replacement call returned to the child.
  Exec,
  /// The worker could not unblock inherited termination signals.
  RestoreSignals,
};
/// Return a static diagnostic label, falling back to unknown setup for an unrecognized stage.
[[nodiscard]] const char* child_setup_stage_label(ChildSetupStage stage) noexcept;

/// Fixed-size report carried by the child's dedicated setup pipe.
struct ChildSetupFailure {
  /// Operation that prevented the worker from starting.
  ChildSetupStage stage{};
  /// Value of errno saved before attempting to report the failure.
  int error_number = 0;
};

/// Completed capture including process status and any pre-exec failure reported separately from
/// program output.
struct CapturedChildProcessResult {
  /// Retained bytes in pipe order, including stderr when both streams share the pipe.
  std::string output;
  /// Raw wait status for decoding, initially minus one until the process is reaped.
  int status = -1;
  /// Present only when a full startup failure record arrived.
  std::optional<ChildSetupFailure> setup_failure;
  /// A read discarded bytes beyond the retention cap. The supervised runner treats this as a
  /// failure.
  bool output_limit_exceeded = false;
};
/// Distinguish a caller's stop request from expiration of the process deadline.
enum class CapturedChildAbortReason : std::uint8_t {
  /// The stop callback or cancellation descriptor interrupted the wait.
  Cancelled,
  /// The monotonic deadline expired while the worker was running.
  TimedOut
};

/// Borrow a nonthrowing stop predicate for the duration of a supervised run.
struct ChildCancellationTarget final {
  /// Caller-owned state passed unchanged to the predicate.
  void* context = nullptr;
  /// Check for a stop request at event boundaries. Supply a wake descriptor to interrupt a blocked
  /// poll.
  bool (*requested)(void*) noexcept = nullptr;
  /// Return true when both the predicate and its context are present.
  [[nodiscard]] bool valid() const noexcept;
  /// Sample the predicate, treating an unbound target as an absent request.
  [[nodiscard]] bool is_requested() const noexcept;
};

/// Report an interrupted collection while preserving its reason independently of diagnostic text.
class CapturedChildAborted final : public std::runtime_error {
public:
  /// Associate the failure message with the cancellation or timeout that ended the run.
  CapturedChildAborted(const std::string& message, CapturedChildAbortReason reason);
  /// Classify the interruption without parsing captured child output.
  [[nodiscard]] CapturedChildAbortReason reason() const noexcept;

private:
  /// Stable classification retained alongside the runtime error.
  CapturedChildAbortReason reason_;
};

/// Own the child reaping obligation and the parent's descriptors. Destruction kills and waits for
/// any remaining child.
class CapturedChildProcess final {
public:
  /// Create an empty owner with no process to reap or handles to close.
  CapturedChildProcess() = default;
  /// Adopt a child PID, its pollable descriptor and both parent-side read ends.
  CapturedChildProcess(int pid, int pidfd, int stdout_fd, int setup_error_fd) noexcept;
  /// Keep reaping responsibility unique by disallowing copies.
  CapturedChildProcess(const CapturedChildProcess&) = delete;
  /// Prevent sharing a live set of owned descriptors through copy assignment.
  CapturedChildProcess& operator=(const CapturedChildProcess&) = delete;
  /// Transfer all handles and leave the source without a child to reap.
  CapturedChildProcess(CapturedChildProcess&& other) noexcept;
  /// Close the previous child and handles before accepting ownership from the source.
  CapturedChildProcess& operator=(CapturedChildProcess&& other) noexcept;
  /// Kill and wait for an outstanding child and close retained descriptors.
  ~CapturedChildProcess();
  /// Return the owned process ID, or minus one after transfer or reaping.
  [[nodiscard]] int pid() const noexcept;
  /// Borrow the descriptor used to poll for child exit.
  [[nodiscard]] int pidfd() const noexcept;
  /// Borrow the captured output read end until closed or transferred.
  [[nodiscard]] int stdout_fd() const noexcept;
  /// Borrow the read end for pre-exec failure records.
  [[nodiscard]] int setup_error_fd() const noexcept;
  /// Transfer responsibility for waiting on the process. All descriptors remain with this object.
  [[nodiscard]] int release_pid() noexcept;
  /// Transfer the exit notification descriptor without transferring the child PID.
  [[nodiscard]] int release_pidfd() noexcept;
  /// Take the output read end and assume responsibility for closing it.
  [[nodiscard]] int release_stdout_fd() noexcept;
  /// Take ownership of the setup report reader.
  [[nodiscard]] int release_setup_error_fd() noexcept;
  /// Stop reading captured output without changing responsibility for the process.
  void close_output() noexcept;
  /// Wait and return the raw status or minus one. Clear the PID on success or ECHILD.
  [[nodiscard]] int wait() noexcept;
  /// Request SIGKILL for the selected group or child, falling back to the child on group failure,
  /// then wait.
  [[nodiscard]] int terminate(bool process_group) noexcept;
  /// Close the parent descriptors before terminating and reaping a failed launch or capture.
  void discard(bool process_group) noexcept;
  /// Terminate any retained child individually and release all remaining handles.
  void close() noexcept;

private:
  /// Reset all descriptors without changing the stored PID.
  void close_handles() noexcept;
  /// Positive while this instance is responsible for a child, otherwise minus one.
  int pid_ = -1;
  /// Owned kernel handle that signals the child's exit.
  mmltk::common::io::ScopedFd pidfd_;
  /// Owned read side of the output stream.
  mmltk::common::io::ScopedFd stdout_fd_;
  /// Owned reader for a setup record or close-on-exec EOF.
  mmltk::common::io::ScopedFd setup_error_fd_;
};

/// Pass a borrowed post-fork setup operation through the non-template launcher.
struct ChildSetupTarget final {
  /// Address of the caller's setup object, valid through fork.
  void* context = nullptr;
  /// Run in the child with the output and failure pipe writers. The operation must exec or exit.
  void (*invoke)(void*, int, int) = nullptr;

  /// Bind an lvalue without allocation or ownership transfer. Its lifetime must cover the launch.
  template <class Setup>
    requires std::invocable<Setup&, int&, int&>
  [[nodiscard]] static ChildSetupTarget bind(Setup& setup) noexcept {
    return {std::addressof(setup), [](void* context, int output, int errors) {
              std::invoke(*static_cast<Setup*>(context), output, errors);
            }};
  }
};

/// Fork with two pipes and a pidfd. Optional nonblocking mode applies to the output reader.
/// Parent-side setup errors throw after cleanup.
[[nodiscard]] CapturedChildProcess spawn_captured_child_process_erased(
    std::string_view process_name, ChildSetupTarget child_setup, bool nonblocking_output);
/// Register authenticated supervision with the child PID before collecting output or reaping.
using ChildStarted = std::function<void(int)>;
/// Supervise a bound launch with a positive bounded capture limit. Throw on overflow or read
/// failure and distinguish timeout from cancellation.
[[nodiscard]] CapturedChildProcessResult run_captured_child_process_erased(
    std::string_view process_name, std::string_view output_error_prefix,
    ChildSetupTarget child_setup, ChildCancellationTarget cancellation,
    std::chrono::milliseconds timeout, int cancel_fd, bool kill_process_group,
    std::size_t output_limit, const ChildStarted& started);
/// Attempt to report the failed stage and errno, then exit the child immediately with status 127.
[[noreturn]] void fail_child_setup(int setup_fd, ChildSetupStage stage) noexcept;
/// Continue on success. On failure pass the current errno to the setup pipe and exit without
/// unwinding.
void require_child_setup_step(bool succeeded, int setup_fd, ChildSetupStage stage) noexcept;
/// Start a process group, unblock termination signals and merge stdout and stderr into the supplied
/// writer, closing it after duplication.
void prepare_captured_output_child(int output_fd, int setup_fd) noexcept;
/// Read one fixed-size record, retrying interrupted reads. Return empty on invalid input or an
/// incomplete record.
[[nodiscard]] std::optional<ChildSetupFailure> read_child_setup_failure(int fd);
/// Combine the program name, failed stage and saved system error into a diagnostic.
[[nodiscard]] std::string format_child_setup_failure(const ChildSetupFailure& failure,
                                                     std::string_view process_name);
/// Wait for a positive PID through signal interruptions. Return raw status or minus one with errno
/// set.
[[nodiscard]] int wait_child_process(int pid) noexcept;

/// Interpret a completed wait for both system diagnostics and shell-style reporting.
struct ChildExit final {
  /// Original encoded wait status retained for further inspection.
  int status{};
  /// Terminating signal number, or zero for normal exit.
  int signal{};
  /// Normal exit value or 128 plus the terminating signal number.
  int code{};
};

/// Decode a completed wait status into the original status, termination signal and conventional
/// exit code.
[[nodiscard]] ChildExit decode_child_exit(int status) noexcept;
/// Lock the shared open file description until unlocked or closed. A nonnegative cancellation
/// descriptor can interrupt a contended wait. System errors throw.
void acquire_file_lock(int fd, int mode, int cancel_fd, std::string_view name);
/// Acquire a lock with stop-token cancellation. A stop racing successful acquisition can still
/// throw, so the caller must own descriptor cleanup.
void acquire_file_lock(int fd, int mode, std::stop_token stop, std::string_view name);

/// Keep argument strings and the exec pointer array alive together for a child launch.
class ArgvBuffer final {
public:
  /// Take ownership of the argument list with the program in the first slot.
  explicit ArgvBuffer(std::vector<std::string> arguments);
  /// Release the argument storage and invalidate previously returned views.
  ~ArgvBuffer();
  /// Keep the pointer table bound to its original backing bytes.
  ArgvBuffer(const ArgvBuffer&) = delete;
  /// Prevent replacement of storage through copying.
  ArgvBuffer& operator=(const ArgvBuffer&) = delete;
  /// Borrow the null-terminated array for exec until this buffer is destroyed.
  [[nodiscard]] char* const* data() const noexcept;
  /// Borrow the program argument or return null for an empty input list.
  [[nodiscard]] char* program() const noexcept;

private:
  class Impl;
  /// Own the storage shared by the argument strings and their pointer table.
  std::unique_ptr<Impl> impl_;
};

/// Maximum bytes drained per ordinary read burst before checking other events. Also the default
/// output limit.
inline constexpr std::size_t kCapturedChildReadBudget = std::size_t{64U} * 1024U;
/// Largest permitted byte limit for a supervised capture.
inline constexpr std::size_t kMaximumCapturedChildOutputBytes = std::size_t{8U} * 1024U * 1024U;

/// Wrap a nonthrowing exec operation with process group and stream setup. Report any return as an
/// exec failure. Keep the resulting callable alive through fork.
template <class Exec>
  requires std::is_nothrow_invocable_v<Exec&, int>
[[nodiscard]] auto captured_exec(Exec exec) {
  return [exec = std::move(exec)](int output, int setup) mutable noexcept {
    prepare_captured_output_child(output, setup);
    exec(setup);
    fail_child_setup(setup, ChildSetupStage::Exec);
  };
}

/// Borrow the setup callable through fork and return the parent owner with a nonblocking output
/// reader by default.
template <typename ChildSetupFn>
CapturedChildProcess spawn_captured_child_process(const std::string_view process_name,
                                                  ChildSetupFn&& setup,
                                                  const bool nonblocking_output = true) {
  return spawn_captured_child_process_erased(process_name, ChildSetupTarget::bind(setup),
                                             nonblocking_output);
}

/// Collect bounded output and return raw wait status. A nonpositive timeout disables the timer. A
/// cancellation descriptor wakes blocked polls. Cancellation and timeout throw after stopping the
/// child or its selected process group.
template <typename ChildSetupFn>
CapturedChildProcessResult run_captured_child_process(
    const std::string_view process_name, const std::string_view output_error_prefix,
    ChildSetupFn&& setup, const ChildCancellationTarget cancellation = {},
    const std::chrono::milliseconds timeout = std::chrono::milliseconds{0},
    const int cancel_fd = -1, const bool kill_process_group = false,
    const std::size_t output_limit = kCapturedChildReadBudget, const ChildStarted& started = {}) {
  return run_captured_child_process_erased(process_name, output_error_prefix,
                                           ChildSetupTarget::bind(setup), cancellation, timeout,
                                           cancel_fd, kill_process_group, output_limit, started);
}
}  // namespace mmltk::frameworks::process
