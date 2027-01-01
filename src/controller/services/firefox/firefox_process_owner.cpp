#include "frameworks/process/subprocess_utils.h"
#include <optional>
#include "firefox_process_owner.h"
#include "common/io/event_fd.h"
#include "pch_linux.h"
#include <spawn.h>
#include "pch_std.h"
#include "common/io/file_memory.h"
#include "common/io/scoped_fd.h"
#include "common/io/json_file.h"
#include <nlohmann/json.hpp>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::controller::services {
namespace {
/// Owned Linux descriptor released during process rollback or teardown.
using mmltk::common::io::ScopedFd;
/// Largest permissible graceful shutdown interval, one minute.
constexpr auto kMaximumFirefoxStopGrace = std::chrono::milliseconds{60'000};
/// Request a browser window 1500 pixels wide at launch.
constexpr std::uint32_t kInitialFirefoxWindowWidth = 1'500U;
/// Request a browser window 1125 pixels high at launch.
constexpr std::uint32_t kInitialFirefoxWindowHeight = 1'125U;

/// Match an environment variable name only at the assignment boundary.
[[nodiscard]] bool environment_entry_has_key(const std::string_view entry,
                                             const std::string_view key) noexcept {
  return entry.size() > key.size() && entry.starts_with(key) && entry[key.size()] == '=';
}

/// Construct the child’s Wayland environment, runtime paths, import endpoint and optional
/// validation preferences.
[[nodiscard]] std::vector<std::string> firefox_environment(
    const std::filesystem::path& runtime_root, const std::filesystem::path& workspace_import_socket,
    const std::string& application_origin, const bool integration, const bool integration_high_dpi,
    const std::uint16_t inspector_port, const std::filesystem::path& inspector_module,
    const std::filesystem::path& fatal_file) {
  static constexpr std::array<std::string_view, 16U> kOverridden{"DISPLAY",
                                                                 "GDK_BACKEND",
                                                                 "LD_LIBRARY_PATH",
                                                                 "MOZILLA_FIVE_HOME",
                                                                 "MOZ_CRASHREPORTER_DISABLE",
                                                                 "MOZ_DBUS_REMOTE",
                                                                 "MOZ_DEFAULT_PREFS",
                                                                 "MOZ_ENABLE_WAYLAND",
                                                                 "MOZ_NOREMOTE",
                                                                 "NO_AT_BRIDGE",
                                                                 "XDG_SESSION_TYPE",
                                                                 "MMLTK_WORKSPACE_IMPORT_SOCKET",
                                                                 "MMLTK_APPLICATION_ORIGIN",
                                                                 "MMLTK_GUI_INSPECT_MODULE",
                                                                 "MMLTK_GUI_INSPECT_PORT",
                                                                 "MMLTK_FIREFOX_FATAL_FILE"};
  std::vector<std::string> result;
  std::string inherited_library_path;
  for (char** current = environ; current && *current; ++current) {
    const std::string_view entry{*current};
    if (environment_entry_has_key(entry, "LD_LIBRARY_PATH"))
      inherited_library_path.assign(entry.substr(16U));
    if (!std::ranges::any_of(kOverridden,
                             [&](const auto key) { return environment_entry_has_key(entry, key); }))
      result.emplace_back(entry);
  }
  result.emplace_back("GDK_BACKEND=wayland");
  result.emplace_back("MOZILLA_FIVE_HOME=" + runtime_root.string());
  result.emplace_back("MOZ_CRASHREPORTER_DISABLE=1");
  result.emplace_back("MOZ_ENABLE_WAYLAND=1");
  result.emplace_back("MOZ_NOREMOTE=1");
  result.emplace_back("NO_AT_BRIDGE=1");
  result.emplace_back("XDG_SESSION_TYPE=wayland");
  result.emplace_back("MMLTK_WORKSPACE_IMPORT_SOCKET=" + workspace_import_socket.string());
  result.emplace_back("MMLTK_FIREFOX_FATAL_FILE=" + fatal_file.string());
  if (!application_origin.empty())
    result.emplace_back("MMLTK_APPLICATION_ORIGIN=" + application_origin);
  std::string default_preferences =
      "pref(\"mousewheel.with_control.action\", 0);\n"
      "pref(\"toolkit.shutdown.fastShutdownStage\", 0);\n"
      "pref(\"dom.allow_scripts_to_close_windows\", true);\n"
      "pref(\"dom.ipc.processPrelaunch.enabled\", false);\n";
  if (integration) {
    default_preferences +=
        "pref(\"full-screen-api.allow-trusted-requests-only\", false);\n"
        "pref(\"permissions.fullscreen.allowed\", true);\n"
        "pref(\"full-screen-api.warning.timeout\", 0);\n";
  }
  if (integration || (inspector_port && integration_high_dpi)) {
    default_preferences += integration_high_dpi ? "pref(\"layout.css.devPixelsPerPx\", \"1.5\");\n"
                                                : "pref(\"layout.css.devPixelsPerPx\", \"1\");\n";
  }
  if (inspector_port) {
    result.emplace_back("MMLTK_GUI_INSPECT_MODULE=" + inspector_module.string());
    result.emplace_back("MMLTK_GUI_INSPECT_PORT=" + std::to_string(inspector_port));
  }
  result.emplace_back("MOZ_DEFAULT_PREFS=" + std::move(default_preferences));
  std::string library_path = "LD_LIBRARY_PATH=" + runtime_root.string();
  if (!inherited_library_path.empty())
    library_path += ":" + inherited_library_path;
  result.push_back(std::move(library_path));
  return result;
}

/// Check that the launching thread blocks all browser runtime signals.
[[nodiscard]] bool runtime_signals_are_blocked() noexcept {
  sigset_t current{};
  if (::pthread_sigmask(SIG_SETMASK, nullptr, &current) != 0)
    return false;
  for (const int signal : kBrowserRuntimeSignals)
    if (::sigismember(&current, signal) != 1)
      return false;
  return true;
}

/// Derive the child mask by unblocking runtime termination signals and preserving others.
[[nodiscard]] int child_runtime_signal_mask(sigset_t& signals) noexcept {
  const int error = ::pthread_sigmask(SIG_SETMASK, nullptr, &signals);
  if (error != 0)
    return error;
  for (const int signal : kBrowserRuntimeSignals)
    if (::sigdelset(&signals, signal) != 0)
      return errno;
  return 0;
}

/// Signal by process descriptor with a retained PID fallback, counting an absent child as
/// successful delivery.
[[nodiscard]] bool signal_child(const int descriptor, const pid_t pid, const int signal) noexcept {
  if (signal == 0)
    return true;
  if (descriptor >= 0) {
    int result = -1;
    do {
      result = static_cast<int>(::syscall(SYS_pidfd_send_signal, descriptor, signal, nullptr, 0U));
    } while (result != 0 && errno == EINTR);
    if (result == 0 || errno == ESRCH)
      return true;
  }
  int result = -1;
  do {
    result = ::kill(pid, signal);
  } while (result != 0 && errno == EINTR);
  return result == 0 || errno == ESRCH;
}

/// Root wait information paired with any error signaling the process group after SIGSEGV.
struct ChildSettlement final {
  /// Kernel-reported termination status and root identity.
  siginfo_t child{};
  /// Error signaling the crashed root’s group, including lack of safe group cleanup when only a
  /// reaping wait succeeds.
  int process_group_error = 0;
};

/// Retain the child’s identity until reaping so crash cleanup can safely signal its isolated
/// process group.
class ChildCustody final {
public:
  /// Start with no process to reap.
  ChildCustody() = default;

  /// Terminate if destruction would abandon an installed child.
  ~ChildCustody() noexcept {
    if (installed())
      std::terminate();
  }

  /// Prevent multiple owners from reaping one process.
  ChildCustody(const ChildCustody&) = delete;
  /// Disallow replacing a pending child through copying.
  ChildCustody& operator=(const ChildCustody&) = delete;

  /// Take responsibility for one positive PID, terminating on invalid or duplicate installation.
  void Install(const pid_t pid) noexcept {
    if (pid <= 0 || pid_ > 0)
      std::terminate();
    pid_ = pid;
  }

  /// Adopt the process descriptor after installing its root PID.
  void InstallPidfd(ScopedFd pidfd) noexcept {
    if (!installed())
      std::terminate();
    pidfd_ = std::move(pidfd);
  }

  /// Return the retained process identifier or a negative sentinel.
  [[nodiscard]] pid_t pid() const noexcept { return pid_; }

  /// Borrow the process descriptor for exit readiness.
  [[nodiscard]] int poll_fd() const noexcept { return pidfd_.get(); }

  /// Check whether child settlement is still owed.
  [[nodiscard]] bool installed() const noexcept { return pid_ > 0; }

  /// Signal the installed child and treat an empty owner as success.
  [[nodiscard]] bool Signal(const int signal) const noexcept {
    return !installed() || signal_child(pidfd_.get(), pid_, signal);
  }

  /// Exercise settlement through the retained numeric PID during tests.
  void PreferRetainedPidWaitForTest() noexcept { prefer_retained_pid_wait_ = true; }

  /// Reap the root and return exit evidence, holding its PID against reuse during SIGSEGV group
  /// cleanup when a nonreaping wait succeeds.
  [[nodiscard]] ChildSettlement Settle(const RuntimeDiagnosticTarget diagnostics) noexcept {
    if (pid_ <= 0)
      std::terminate();
    siginfo_t child{};
    const auto wait = [&](idtype_t kind, id_t identity) -> std::optional<ChildSettlement> {
      for (;;) {
        child = {};
        errno = 0;
        if (::waitid(kind, identity, &child, WEXITED | WNOWAIT) == 0 && child.si_pid != 0) {
          // Retain the root zombie until its isolated group is stopped, so its
          // numeric PID/PGID cannot be reused before the group signal.
          int group_error = 0;
          if (child.si_code != CLD_EXITED && child.si_status == SIGSEGV &&
              ::kill(-pid_, SIGKILL) != 0 && errno != ESRCH)
            group_error = errno;
          siginfo_t reaped{};
          int result;
          do {
            result = ::waitid(kind, identity, &reaped, WEXITED);
          } while (result != 0 && errno == EINTR);
          if (result == 0 || errno == ECHILD)
            return Complete(child, group_error);
          return std::nullopt;
        }
        if (errno == EINTR)
          continue;
        if (errno == ECHILD)
          return Complete({});
        return std::nullopt;
      }
    };
    if (pidfd_.get() >= 0 && !prefer_retained_pid_wait_)
      if (auto settled = wait(P_PIDFD, static_cast<id_t>(pidfd_.get())))
        return *settled;
    if (auto settled = wait(P_PID, static_cast<id_t>(pid_)))
      return *settled;
    int status = 0;
    pid_t waited = -1;
    do {
      waited = ::waitpid(pid_, &status, 0);
    } while (waited < 0 && errno == EINTR);
    if (waited == pid_) {
      child = {};
      child.si_pid = pid_;
      if (WIFEXITED(status)) {
        child.si_code = CLD_EXITED;
        child.si_status = WEXITSTATUS(status);
      } else {
        child.si_code = CLD_KILLED;
        child.si_status = WIFSIGNALED(status) ? WTERMSIG(status) : SIGKILL;
      }
      return Complete(child,
                      child.si_code != CLD_EXITED && child.si_status == SIGSEGV ? ENOTSUP : 0);
    }
    if (waited < 0 && errno == ECHILD)
      return Complete({});
    if (diagnostics.valid())
      diagnostics.Emit([&] {
        return RuntimeDiagnosticFact{
          .owner = contracts::DiagnosticOwner::FirefoxProcess,
          .event = "child.custody_invariant",
          .sequence = static_cast<std::uint64_t>(pid_),
          .value = static_cast<std::uint64_t>(static_cast<std::uint32_t>(waited < 0 ? errno : EIO)),
        };
      });
    std::terminate();
  }

private:
  /// Release PID and descriptor ownership and return the recorded settlement.
  [[nodiscard]] ChildSettlement Complete(const siginfo_t child,
                                         const int process_group_error = 0) noexcept {
    pid_ = -1;
    pidfd_.reset();
    return {.child = child, .process_group_error = process_group_error};
  }

  /// Positive root identity held until settlement.
  pid_t pid_ = -1;
  /// Process descriptor used for polling and targeted signaling.
  ScopedFd pidfd_;
  /// Test choice exercising the retained PID wait path.
  bool prefer_retained_pid_wait_ = false;
};

/// Owns optional POSIX spawn actions for redirecting browser output.
class SpawnFileActions final {
public:
  /// Destroy the initialized action list on scope exit.
  ~SpawnFileActions() noexcept {
    if (initialized_)
      static_cast<void>(::posix_spawn_file_actions_destroy(&actions_));
  }

  /// Begin without any child descriptor changes.
  SpawnFileActions() = default;
  /// Keep action-list destruction responsibility unique.
  SpawnFileActions(const SpawnFileActions&) = delete;
  /// Prevent replacement by a shallow copy of POSIX state.
  SpawnFileActions& operator=(const SpawnFileActions&) = delete;

  /// Initialize once and expose any POSIX failure through errno.
  [[nodiscard]] bool initialize() noexcept {
    const int error = initialized_ ? EINVAL : ::posix_spawn_file_actions_init(&actions_);
    initialized_ = error == 0;
    if (error != 0)
      errno = error;
    return initialized_;
  }

  /// Schedule a child descriptor duplication and report registration failure.
  [[nodiscard]] bool add_dup2(int source, int destination) noexcept {
    const int error =
        initialized_ ? ::posix_spawn_file_actions_adddup2(&actions_, source, destination) : EINVAL;
    if (error != 0)
      errno = error;
    return error == 0;
  }

  /// Schedule closure of a child descriptor after redirection.
  [[nodiscard]] bool add_close(int descriptor) noexcept {
    const int error =
        initialized_ ? ::posix_spawn_file_actions_addclose(&actions_, descriptor) : EINVAL;
    if (error != 0)
      errno = error;
    return error == 0;
  }

  /// Borrow the initialized action list or return null when unused.
  [[nodiscard]] const posix_spawn_file_actions_t* get() const noexcept {
    return initialized_ ? &actions_ : nullptr;
  }

private:
  /// Native child descriptor operations supplied to spawn.
  posix_spawn_file_actions_t actions_{};
  /// The native list is available for use and destruction.
  bool initialized_ = false;
};
}  // namespace

/// Owns Firefox launch, signal handling, restart and terminal observations.
class FirefoxProcessOwner::Implementation final {
public:
  /// Retain process configuration and borrowed observation callbacks for supervision.
  Implementation(std::filesystem::path workspace_import_socket, FirefoxProcessConfig config,
                 FirefoxProcessObservationTarget observations,
                 RuntimeDiagnosticTarget diagnostics) noexcept
      : workspace_import_socket_(std::move(workspace_import_socket)),
        executable_(std::move(config.executable)),
        page_url_(std::move(config.page_url)),
        application_origin_(std::move(config.application_origin)),
        log_file_(std::move(config.log_file)),
        crash_file_(std::move(config.crash_file)),
        observations_(observations),
        diagnostics_(diagnostics),
        stop_grace_(config.stop_grace),
        restart_after_segfault_(config.restart_after_segfault),
        integration_(config.integration),
        integration_high_dpi_(config.integration_high_dpi),
        inspector_port_(config.inspector_port),
        inspector_module_(std::move(config.inspector_module)) {}

  /// Request shutdown, join monitoring and remove the private profile.
  ~Implementation() noexcept {
    request_stop();
    wait();
    cleanup_profile();
  }

  /// Establish wake and deadline resources, launch the child and install monitoring or report
  /// terminal failure.
  [[nodiscard]] FirefoxProcessStartResult start() noexcept {
    {
      std::scoped_lock lock{mutex_};
      if (lifecycle_.settled())
        return FirefoxProcessStartResult::Terminal;
      if (custody_.installed())
        return monitor_.joinable() ? FirefoxProcessStartResult::ChildInstalled
                                   : FirefoxProcessStartResult::Terminal;
    }
    stop_fd_.reset(::eventfd(0U, EFD_CLOEXEC | EFD_NONBLOCK));
    if (stop_fd_.get() < 0)
      return startup_failed("start.stop_event_refused", errno);
    timer_fd_.reset(::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK));
    if (timer_fd_.get() < 0)
      return startup_failed("start.stop_timer_refused", errno);
    if (launch() == FirefoxProcessStartResult::Terminal)
      return FirefoxProcessStartResult::Terminal;
    try {
      monitor_ = std::jthread([this] { monitor(); });
    } catch (const std::system_error& error) {
      settle_failure("child.monitor_refused", EAGAIN, error.code().value());
      return FirefoxProcessStartResult::Terminal;
    } catch (...) {
      settle_failure("child.monitor_refused", EAGAIN);
      return FirefoxProcessStartResult::Terminal;
    }
    return FirefoxProcessStartResult::ChildInstalled;
  }

  /// Prepare an isolated browser profile and process group and install the spawned child.
  [[nodiscard]] FirefoxProcessStartResult launch() noexcept {
    if (!valid_launch_inputs() || !prepare_profile())
      return startup_failed("start.invalid");
    std::array<std::string, 10U> argument_storage;
    std::optional<mmltk::frameworks::process::ArgvBuffer> environment;
    try {
      argument_storage = {executable_.string(),
                          "--no-remote",
                          "--new-instance",
                          "--profile",
                          profile_.string(),
                          "--width",
                          std::to_string(kInitialFirefoxWindowWidth),
                          "--height",
                          std::to_string(kInitialFirefoxWindowHeight),
                          page_url_};
      environment.emplace(firefox_environment(
          executable_.parent_path(), workspace_import_socket_, application_origin_, integration_,
          integration_high_dpi_, inspector_port_, inspector_module_, profile_ / "fatal.json"));
    } catch (...) {
      return startup_failed("start.arguments_refused");
    }
    std::array<char*, 11U> arguments{argument_storage[0].data(),
                                     argument_storage[1].data(),
                                     argument_storage[2].data(),
                                     argument_storage[3].data(),
                                     argument_storage[4].data(),
                                     argument_storage[5].data(),
                                     argument_storage[6].data(),
                                     argument_storage[7].data(),
                                     argument_storage[8].data(),
                                     argument_storage[9].data(),
                                     nullptr};
    SpawnFileActions file_actions;
    if (!prepare_log_handoff(file_actions))
      return startup_failed("start.log_handoff_refused", errno);
    posix_spawnattr_t attributes{};
    const int attributes_error = ::posix_spawnattr_init(&attributes);
    if (attributes_error != 0)
      return startup_failed("start.spawn_attributes_refused", attributes_error);
    sigset_t child_mask{};
    int signal_error = child_runtime_signal_mask(child_mask);
    if (signal_error == 0)
      signal_error = ::posix_spawnattr_setsigmask(&attributes, &child_mask);
    if (signal_error == 0)
      signal_error = ::posix_spawnattr_setpgroup(&attributes, 0);
    if (signal_error == 0)
      signal_error =
          ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETPGROUP);
    if (signal_error != 0) {
      static_cast<void>(::posix_spawnattr_destroy(&attributes));
      return startup_failed("start.signal_mask_refused", signal_error);
    }
    pid_t child = -1;
    const int spawn_result = ::posix_spawn(&child, executable_.c_str(), file_actions.get(),
                                           &attributes, arguments.data(), environment->data());
    const int destroy_result = ::posix_spawnattr_destroy(&attributes);
    firefox_log_.reset();
    if (spawn_result != 0)
      return startup_failed("start.spawn_refused", spawn_result);
    {
      std::scoped_lock lock{mutex_};
      custody_.Install(child);
    }
    if (destroy_result != 0) {
      settle_failure("start.spawn_attributes_destroy_refused", destroy_result, destroy_result);
      return FirefoxProcessStartResult::Terminal;
    }
    ScopedFd pidfd{static_cast<int>(::syscall(SYS_pidfd_open, child, 0U))};
    const int setup_error = pidfd.get() < 0 ? errno : 0;
    {
      std::scoped_lock lock{mutex_};
      custody_.InstallPidfd(std::move(pidfd));
    }
    if (custody_.poll_fd() < 0 || stop_fd_.get() < 0 || timer_fd_.get() < 0 ||
        !observations_.install(child)) {
      settle_failure("child.integration_refused", errno, setup_error);
      return FirefoxProcessStartResult::Terminal;
    }
    trace("child.spawned");
    return FirefoxProcessStartResult::ChildInstalled;
  }

  /// Wake the monitor for shutdown, recording infrastructure failure and attempting forced
  /// termination if the wake fails.
  void request_stop() noexcept {
    int error = 0;
    {
      std::scoped_lock lock{mutex_};
      if (lifecycle_.settled())
        return;
      lifecycle_.stop_requested = true;
      if (stop_fd_.get() < 0)
        return;
      const std::uint64_t value = 1U;
      ssize_t written = -1;
      do {
        written = ::write(stop_fd_.get(), &value, sizeof(value));
      } while (written < 0 && errno == EINTR);
      if (written == static_cast<ssize_t>(sizeof(value)) || (written < 0 && errno == EAGAIN))
        return;
      error = written < 0 ? errno : EIO;
      record_infrastructure_failure_locked(error, written < 0 ? error : 0);
      static_cast<void>(custody_.Signal(SIGKILL));
      const itimerspec immediate{
        .it_interval = {},
        .it_value = {.tv_sec = 0, .tv_nsec = 1L},
      };
      static_cast<void>(::timerfd_settime(timer_fd_.get(), 0, &immediate, nullptr));
    }
    trace("stop.wake_refused", error);
  }

  /// Join monitoring and settle any remaining child custody.
  void wait() noexcept {
    if (monitor_.joinable())
      monitor_.join();
    {
      std::scoped_lock lock{mutex_};
      if (lifecycle_.settled() || !custody_.installed())
        return;
    }
    settle_failure("child.wait_settlement", EIO);
  }

  /// Copy physical process state under the lifecycle lock.
  [[nodiscard]] FirefoxProcessLifecycle lifecycle() const noexcept {
    std::scoped_lock lock{mutex_};
    return lifecycle_;
  }

  /// Select the numeric PID wait path for controlled process tests.
  void prefer_retained_pid_wait_for_test() noexcept {
    std::scoped_lock lock{mutex_};
    custody_.PreferRetainedPidWaitForTest();
  }

private:
  /// Wait for child exit, stop requests or the graceful shutdown deadline.
  void monitor() noexcept {
    for (;;) {
      std::array<pollfd, 3U> descriptors{{
        {.fd = custody_.poll_fd(), .events = POLLIN, .revents = 0},
        {.fd = stop_fd_.get(), .events = POLLIN, .revents = 0},
        {.fd = timer_fd_.get(), .events = POLLIN, .revents = 0},
      }};
      const int result = ::poll(descriptors.data(), descriptors.size(), -1);
      if (result < 0) {
        if (errno == EINTR)
          continue;
        terminal_monitor_failure("child.monitor_wait_refused", errno, errno);
        return;
      }
      constexpr short failed = POLLERR | POLLHUP | POLLNVAL;
      if ((descriptors[1].revents & failed) != 0 || (descriptors[2].revents & failed) != 0 ||
          (descriptors[0].revents & POLLNVAL) != 0) {
        terminal_monitor_failure("child.monitor_descriptor_refused", EIO);
        return;
      }
      if ((descriptors[1].revents & POLLIN) != 0 && !begin_stop())
        return;
      if ((descriptors[2].revents & POLLIN) != 0) {
        const auto consumed = mmltk::common::io::read_counter_fd(timer_fd_.get());
        if (consumed.bytes != static_cast<ssize_t>(sizeof(consumed.count))) {
          terminal_monitor_failure("child.stop_timer_read_refused",
                                   consumed.bytes < 0 ? consumed.error : EIO,
                                   consumed.bytes < 0 ? consumed.error : 0);
          return;
        }
        disarm_timer();
        static_cast<void>(force_stop());
        return;
      }
      if ((descriptors[0].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        if (!reap())
          return;
      }
    }
  }

  /// Request graceful termination and arm escalation for the configured interval.
  [[nodiscard]] bool begin_stop() noexcept {
    static_cast<void>(mmltk::common::io::read_counter_fd(stop_fd_.get()));
    trace("stop.term_selected");
    bool signaled = false;
    {
      std::scoped_lock lock{mutex_};
      signaled = custody_.Signal(SIGTERM);
      if (!signaled)
        record_infrastructure_failure_locked(errno, errno);
    }
    if (!signaled) {
      return force_stop();
    }
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(stop_grace_);
    const auto nanoseconds = stop_grace_ - seconds;
    const itimerspec deadline{
      .it_interval = {},
      .it_value = {
        .tv_sec = static_cast<time_t>(seconds.count()),
        .tv_nsec = static_cast<long>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(nanoseconds).count()),
      }};
    if (::timerfd_settime(timer_fd_.get(), 0, &deadline, nullptr) != 0) {
      terminal_monitor_failure("child.stop_timer_arm_refused", errno, errno);
      return false;
    }
    return true;
  }

  /// Cancel any outstanding forced-termination deadline.
  void disarm_timer() noexcept {
    const itimerspec disarmed{};
    static_cast<void>(::timerfd_settime(timer_fd_.get(), 0, &disarmed, nullptr));
  }

  /// Preserve the first infrastructure status and its underlying error while locked.
  void record_infrastructure_failure_locked(const int status, const int cause) noexcept {
    if (infrastructure_error_)
      return;
    infrastructure_error_ = status != 0 ? status : EIO;
    lifecycle_.error_code = cause;
  }

  /// Cancel the deadline and settle the child after a monitoring failure.
  void terminal_monitor_failure(const std::string_view event, const int error,
                                const int cause = 0) noexcept {
    disarm_timer();
    settle_failure(event, error, cause);
  }

  /// Select SIGKILL once and publish the resulting process settlement.
  [[nodiscard]] bool force_stop() noexcept {
    ChildSettlement settlement;
    pid_t process = -1;
    {
      std::scoped_lock lock{mutex_};
      if (lifecycle_.settled() || lifecycle_.kill_selected)
        return false;
      lifecycle_.kill_selected = true;
      if (diagnostics_.valid())
        process = custody_.pid();
      if (!custody_.Signal(SIGKILL))
        record_infrastructure_failure_locked(errno, errno);
      settlement = custody_.Settle(diagnostics_);
    }
    trace("stop.kill_selected", 0U, process);
    static_cast<void>(publish_settlement(settlement));
    return false;
  }

  /// Disarm escalation and collect final child and group evidence.
  [[nodiscard]] bool reap() noexcept {
    disarm_timer();
    ChildSettlement settlement;
    {
      std::scoped_lock lock{mutex_};
      settlement = custody_.Settle(diagnostics_);
    }
    return publish_settlement(settlement);
  }

  /// Prioritize infrastructure failure, then consider crash replacement before publishing exit
  /// status.
  [[nodiscard]] bool publish_settlement(const ChildSettlement settlement) noexcept {
    const auto& child = settlement.child;
    std::optional<int> failure;
    {
      std::scoped_lock lock{mutex_};
      failure = infrastructure_error_;
    }
    if (failure) {
      if (child.si_code != CLD_EXITED && child.si_status == SIGSEGV)
        record_crash(child, false);
      publish_terminal(FirefoxProcessTerminal::StartupFailed, *failure != 0 ? *failure : 1,
                       child.si_pid);
      return false;
    }
    if (child.si_code != CLD_EXITED && child.si_status == SIGSEGV &&
        restart_after_crash(child, settlement.process_group_error))
      return true;
    publish_terminal(child.si_code == CLD_EXITED ? FirefoxProcessTerminal::Exited
                                                 : FirefoxProcessTerminal::Signaled,
                     child.si_code == CLD_EXITED ? child.si_status : 128 + child.si_status,
                     child.si_pid);
    return false;
  }

  /// Attempt one approved SIGSEGV replacement after group cleanup unless stopping.
  [[nodiscard]] bool restart_after_crash(const siginfo_t child,
                                         const int process_group_error) noexcept {
    bool restart = false;
    {
      std::scoped_lock lock{mutex_};
      restart = process_group_error == 0 && restart_after_segfault_ && !restart_used_ &&
                !lifecycle_.stop_requested && observations_.prepare_restart != nullptr;
    }
    record_crash(child, restart, process_group_error);
    if (!restart)
      return false;
    restart_used_ = true;
    if (!observations_.prepare_restart(observations_.context))
      return false;
    {
      std::scoped_lock lock{mutex_};
      if (lifecycle_.stop_requested)
        return false;
    }
    cleanup_profile();
    trace("child.restarting", 128U + SIGSEGV, child.si_pid);
    return launch() == FirefoxProcessStartResult::ChildInstalled;
  }

  /// Read the exited child’s bounded fault report before removing its private profile, retaining
  /// only the latest crash without normal output, payloads or memory contents.
  void record_crash(const siginfo_t child, const bool restart,
                    const int process_group_error = 0) const noexcept {
    trace("child.signaled", 128U + SIGSEGV, child.si_pid);
    std::string detail;
    try {
      detail = "terminated by SIGSEGV; ";
      detail += restart ? "one UI restart pending safe graphics retirement"
                        : "UI restart unavailable or already used";
      if (!crash_file_.empty()) {
        if (!crash_file_.parent_path().empty())
          std::filesystem::create_directories(crash_file_.parent_path());
        nlohmann::json record{
          {"event", "firefox.crash"},
          {"signal", SIGSEGV},
          {"signal_name", "SIGSEGV"},
          {"status", 128 + SIGSEGV},
          {"process", child.si_pid},
          {"parent_process", ::getpid()},
          {"process_group", child.si_pid},
          {"core_dumped", child.si_code == CLD_DUMPED},
          {"restart_selected", restart},
          {"restart_attempt", restart_used_ ? 1 : 0},
          {"executable", executable_.string()},
          {"process_group_stop_errno", process_group_error},
          {"unix_time_ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count()}};
        // Read only after the root has exited. The private profile is retained until
        // this handoff completes; a replacement gets a different profile and file.
        try {
          const mmltk::common::io::FileHandle fault_file{::open(
              (profile_ / "fatal.json").c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC)};
          if (fault_file.get() < 0)
            throw mmltk::common::io::errno_error("open fatal report");
          struct stat metadata{};
          if (::fstat(fault_file.get(), &metadata) != 0)
            throw mmltk::common::io::errno_error("stat fatal report");
          if (!S_ISREG(metadata.st_mode) || metadata.st_size <= 0 || metadata.st_size > 400 * 1024)
            throw std::runtime_error("expected bounded regular fault report");
          std::string encoded(static_cast<std::size_t>(metadata.st_size), '\0');
          fault_file.pread_all(encoded.data(), encoded.size(), 0U);
          auto fault = nlohmann::json::parse(encoded, [](int depth, auto event, auto&) {
            if (event == nlohmann::json::parse_event_t::array_start ||
                (depth > 0 && event == nlohmann::json::parse_event_t::object_start))
              throw std::runtime_error("unexpected nested fault report");
            return true;
          });
          if (fault.at("event") != "firefox.fault" || fault.at("process") != child.si_pid ||
              fault.at("signal") != child.si_status)
            throw std::runtime_error("fault report identity mismatch");
          if (const auto instruction = fault.find("instruction_pointer");
              instruction != fault.end()) {
            const auto& address = instruction->get_ref<const std::string&>();
            if (!address.starts_with("0x") || address.size() < 3 || address.size() > 18 ||
                address.find_first_not_of("0123456789abcdef", 2) != std::string::npos)
              throw std::runtime_error("invalid fault instruction address");
            detail += "; instruction=" + address;
          }
          record["fault"] = std::move(fault);
        } catch (const nlohmann::json::exception&) {
          record["fault_report_error"] = "invalid fault report JSON or fields";
        } catch (const std::exception& error) {
          record["fault_report_error"] = error.what();
        }
        // Retain only the latest crash. Normal output, image/tensor payloads and
        // memory contents are excluded; mappings are collected only on a fault.
        if (const auto failure =
                mmltk::common::io::write_json_file_atomic(crash_file_, record, -1)) {
          std::error_code ignored;
          std::filesystem::remove(crash_file_.string() + ".tmp", ignored);
          throw std::runtime_error("crash record " +
                                   std::string{mmltk::common::io::to_string(*failure)} + " failed");
        }
        detail += "; crash record=" + crash_file_.string();
      }
    } catch (const std::exception& error) {
      try {
        detail += "; crash record failed: " + std::string{error.what()};
      } catch (...) {
      }
    } catch (...) {
    }
    mmltk::common::logging::report_fatal(
        "Firefox", detail.empty() ? "terminated by SIGSEGV" : std::string_view{detail}, SIGSEGV);
  }

  /// Stop and reap owned work after an infrastructure error and publish its disposition.
  void settle_failure(const std::string_view event, const int error, const int cause = 0) noexcept {
    trace(event, static_cast<std::uint64_t>(static_cast<std::uint32_t>(error)));
    ChildSettlement settlement;
    {
      std::scoped_lock lock{mutex_};
      if (lifecycle_.settled())
        return;
      record_infrastructure_failure_locked(error, cause);
      lifecycle_.kill_selected = true;
      static_cast<void>(custody_.Signal(SIGKILL));
      settlement = custody_.Settle(diagnostics_);
    }
    static_cast<void>(publish_settlement(settlement));
  }

  /// Capture final state and notify the application of process or infrastructure settlement.
  void publish_terminal(FirefoxProcessTerminal terminal, int status, pid_t process) noexcept {
    FirefoxProcessLifecycle published;
    {
      std::scoped_lock lock{mutex_};
      if (lifecycle_.settled())
        return;
      lifecycle_.terminal = terminal;
      lifecycle_.status = status;
      published = lifecycle_;
      stop_fd_.reset();
      timer_fd_.reset();
    }
    const bool infrastructure = terminal == FirefoxProcessTerminal::StartupFailed;
    if (!infrastructure &&
        (terminal != FirefoxProcessTerminal::Signaled || status != 128 + SIGSEGV))
      trace(terminal == FirefoxProcessTerminal::Exited ? "child.exited" : "child.signaled",
            static_cast<std::uint64_t>(static_cast<std::uint32_t>(status)), process);
    observations_.publish({.kind = infrastructure
                                       ? FirefoxPhysicalObservationKind::InfrastructureFailure
                                       : FirefoxPhysicalObservationKind::ProcessTerminal,
                           .process = published});
  }

  /// Require a regular file at the executable path, a nonempty URL, blocked runtime signals and a
  /// positive shutdown grace of at most one minute.
  [[nodiscard]] bool valid_launch_inputs() const noexcept {
    if (executable_.empty() || page_url_.empty() ||
        stop_grace_ <= std::chrono::milliseconds::zero() ||
        stop_grace_ > kMaximumFirefoxStopGrace || !runtime_signals_are_blocked())
      return false;
    try {
      return std::filesystem::is_regular_file(executable_);
    } catch (...) {
      return false;
    }
  }

  /// Create an owner-only temporary profile for this browser incarnation.
  [[nodiscard]] bool prepare_profile() noexcept {
    try {
      const char* runtime = std::getenv("XDG_RUNTIME_DIR");
      const std::filesystem::path root = runtime && runtime[0]
                                             ? std::filesystem::path{runtime}
                                             : std::filesystem::temp_directory_path();
      std::string pattern = (root / "mmltk-firefox-XXXXXX").string();
      char* created = ::mkdtemp(pattern.data());
      if (!created)
        return false;
      profile_ = created;
      if (::chmod(profile_.c_str(), S_IRWXU) != 0)
        return false;
      return true;
    } catch (...) {
      cleanup_profile();
      return false;
    }
  }

  /// Remove the private profile after any pending crash handoff.
  void cleanup_profile() noexcept {
    if (profile_.empty())
      return;
    std::error_code error;
    if (mmltk::common::io::remove_tree_no_follow(profile_, error) && !error)
      profile_.clear();
  }

  /// Emit enabled process lifecycle observations with optional status and PID.
  void trace(std::string_view event, std::uint64_t value = 0U, pid_t process = -1) const noexcept {
    if (!diagnostics_.valid())
      return;
    if (process <= 0) {
      std::scoped_lock lock{mutex_};
      process = custody_.pid();
    }
    diagnostics_.Emit([&] {
      return RuntimeDiagnosticFact{
        .owner = contracts::DiagnosticOwner::FirefoxProcess,
        .event = event,
        .sequence = process > 0 ? static_cast<std::uint64_t>(process) : 0U,
        .value = value};
    });
  }

  /// Append child stdout and stderr to the configured file or inherit streams if absent.
  [[nodiscard]] bool prepare_log_handoff(SpawnFileActions& actions) noexcept {
    if (log_file_.empty())
      return true;
    firefox_log_.reset(
        ::open(log_file_.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, S_IRUSR | S_IWUSR));
    if (firefox_log_.get() < 0)
      return false;
    return actions.initialize() && actions.add_dup2(firefox_log_.get(), STDOUT_FILENO) &&
           actions.add_dup2(firefox_log_.get(), STDERR_FILENO) &&
           actions.add_close(firefox_log_.get());
  }

  /// Record startup error details, release the profile and notify the observer.
  FirefoxProcessStartResult startup_failed(std::string_view event, const int error = 0) noexcept {
    trace(event, static_cast<std::uint64_t>(error));
    FirefoxProcessLifecycle published;
    {
      std::scoped_lock lock{mutex_};
      lifecycle_.terminal = FirefoxProcessTerminal::StartupFailed;
      lifecycle_.status = 1;
      lifecycle_.error_code = error;
      published = lifecycle_;
    }
    cleanup_profile();
    observations_.publish(
        {.kind = FirefoxPhysicalObservationKind::ProcessTerminal, .process = published});
    return FirefoxProcessStartResult::Terminal;
  }

  /// Host endpoint exported to the child for workspace allocation requests.
  const std::filesystem::path workspace_import_socket_;
  /// Firefox binary used for initial launch and any replacement.
  const std::filesystem::path executable_;
  /// Application page opened by the child.
  const std::string page_url_;
  /// Optional trusted origin exported to the browser.
  const std::string application_origin_;
  /// Optional append destination for both child output streams.
  const std::filesystem::path log_file_;
  /// Destination for the most recent browser fault report.
  const std::filesystem::path crash_file_;
  /// Borrowed callbacks retained through process settlement.
  const FirefoxProcessObservationTarget observations_;
  /// Optional receiver of browser lifecycle observations.
  const RuntimeDiagnosticTarget diagnostics_;
  /// Time in milliseconds allowed before forced termination.
  const std::chrono::milliseconds stop_grace_;
  /// Permit a single replacement after an eligible segmentation fault.
  const bool restart_after_segfault_;
  /// Enable controlled fullscreen and pixel scaling preferences for integration runs.
  const bool integration_;
  /// Request a 1.5 device scale during supported inspection or integration runs.
  const bool integration_high_dpi_;
  /// Inspection endpoint port, zero when disabled.
  const std::uint16_t inspector_port_;
  /// Module loaded by an enabled inspection session.
  const std::filesystem::path inspector_module_;
  /// Serializes stop requests, custody changes and lifecycle snapshots.
  mutable std::mutex mutex_;
  /// Temporary directory unique to this browser incarnation.
  std::filesystem::path profile_;
  /// Tracks the root and its outstanding group settlement obligation.
  ChildCustody custody_;
  /// Counter waking the monitor on owner cancellation.
  ScopedFd stop_fd_;
  /// Monotonic deadline descriptor for forced termination.
  ScopedFd timer_fd_;
  /// Parent-side handle used to configure child output redirection.
  ScopedFd firefox_log_;
  /// Joinable thread supervising process exit and escalation.
  std::jthread monitor_;
  /// First infrastructure failure overriding ordinary exit interpretation.
  std::optional<int> infrastructure_error_;
  /// The single crash replacement opportunity has been consumed.
  bool restart_used_ = false;
  /// Most recent synchronized physical outcome and shutdown evidence.
  FirefoxProcessLifecycle lifecycle_{};
};

bool browser_runtime_signal_set(sigset_t& signals) noexcept {
  if (::sigemptyset(&signals) != 0)
    return false;
  for (const int signal : kBrowserRuntimeSignals)
    if (::sigaddset(&signals, signal) != 0)
      return false;
  return true;
}

bool block_browser_runtime_signals() noexcept {
  sigset_t signals{};
  if (!browser_runtime_signal_set(signals))
    std::terminate();
  return ::pthread_sigmask(SIG_BLOCK, &signals, nullptr) == 0;
}

FirefoxProcessOwner::FirefoxProcessOwner(std::filesystem::path workspace_import_socket,
                                         FirefoxProcessConfig config,
                                         const FirefoxProcessObservationTarget observations,
                                         const RuntimeDiagnosticTarget diagnostics) noexcept
    : observations_(observations),
      implementation_(new (std::nothrow) Implementation(
          std::move(workspace_import_socket), std::move(config), observations, diagnostics)) {
}

FirefoxProcessOwner::FirefoxProcessOwner(
    const FirefoxProcessObservationTarget observations) noexcept
    : observations_(observations) {
}

FirefoxProcessOwner::~FirefoxProcessOwner() noexcept = default;

FirefoxProcessStartResult FirefoxProcessOwner::start() noexcept {
  if (implementation_)
    return implementation_->start();
  if (!fallback_published_) {
    fallback_published_ = true;
    observations_.publish(
        {.kind = FirefoxPhysicalObservationKind::ProcessTerminal, .process = fallback_lifecycle_});
  }
  return FirefoxProcessStartResult::Terminal;
}

void FirefoxProcessOwner::request_stop() noexcept {
  if (implementation_)
    implementation_->request_stop();
}

void FirefoxProcessOwner::wait() noexcept {
  if (implementation_)
    implementation_->wait();
}

FirefoxProcessLifecycle FirefoxProcessOwner::lifecycle() const noexcept {
  return implementation_ ? implementation_->lifecycle() : fallback_lifecycle_;
}

void FirefoxProcessOwner::prefer_retained_pid_wait_for_test() noexcept {
  if (implementation_)
    implementation_->prefer_retained_pid_wait_for_test();
}

int browser_runtime_exit_status(const FirefoxProcessLifecycle firefox,
                                const bool application_healthy) noexcept {
  if (!application_healthy)
    return firefox.status != 0 ? firefox.status : 1;
  if (firefox.terminal == FirefoxProcessTerminal::Exited)
    return firefox.status;
  if (firefox.terminal == FirefoxProcessTerminal::Signaled && firefox.stop_requested &&
      !firefox.kill_selected && firefox.status == 128 + SIGTERM)
    return 0;
  return firefox.status != 0 ? firefox.status : 1;
}
}  // namespace mmltk::controller::services
