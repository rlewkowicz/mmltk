#pragma once
#include <signal.h>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <sys/types.h>
#include "firefox_process_observation.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"

/// Test-only access to controlled browser process supervision paths.
namespace mmltk::test {
/// Allows fixtures to exercise fallback construction and retained PID settlement.
class FirefoxProcessOwnerTestAccess;
}  // namespace mmltk::test

namespace mmltk::controller::services {
/// Launch inputs and shutdown policy for a private Firefox process group.
struct FirefoxProcessConfig final {
  /// Path to a regular Firefox executable.
  std::filesystem::path executable;
  /// Nonempty application URL opened on launch.
  std::string page_url;
  /// Optional origin supplied to the browser’s application integration.
  std::string application_origin{};
  /// Optional file receiving appended browser stdout and stderr.
  std::filesystem::path log_file{};
  /// Path retaining the latest fault report.
  std::filesystem::path crash_file{};
  /// Allow at most one coordinated replacement after SIGSEGV.
  bool restart_after_segfault = true;
  /// Enable browser preferences for controlled fullscreen integration.
  bool integration = false;
  /// Request 1.5 device pixels per CSS pixel during integration or enabled inspection.
  bool integration_high_dpi = false;
  /// Nonzero port enables the inspection module.
  std::uint16_t inspector_port = 0;
  /// Browser inspection module path exported when inspection is enabled.
  std::filesystem::path inspector_module{};
  /// Allow 1 to 60000 milliseconds before forced termination, defaulting to five seconds.
  std::chrono::milliseconds stop_grace{std::chrono::seconds{5}};
};

/// Borrowed process-group, lifecycle and replacement callbacks that must outlive supervision.
struct FirefoxProcessObservationTarget final {
  /// Application state supplied to every installed callback.
  void* context = nullptr;
  /// Required callback accepting the child process group for browser communication, with refusal
  /// causing launch failure.
  bool (*install_process_group)(void*, pid_t) noexcept = nullptr;
  /// Receive final physical observations without throwing.
  void (*submit_observation)(void*, FirefoxPhysicalObservation) noexcept = nullptr;
  /// Authorize and prepare application state for the single crash replacement.
  bool (*prepare_restart)(void*) noexcept = nullptr;

  /// Require an installed callback to accept the child’s group.
  [[nodiscard]] bool install(const pid_t process_group) const noexcept {
    return install_process_group != nullptr && install_process_group(context, process_group);
  }

  /// Deliver process evidence when an observer is installed.
  void publish(const FirefoxPhysicalObservation observation) const noexcept {
    if (submit_observation != nullptr)
      submit_observation(context, observation);
  }
};
/// Immediate launch disposition before normal monitor settlement.
enum class FirefoxProcessStartResult : unsigned char {
  /// The owner installed the child and its monitor.
  ChildInstalled,
  /// Startup failed or the owner has already settled.
  Terminal,
};

/// Owns one monitored Firefox session with optional coordinated crash replacement.
class FirefoxProcessOwner final {
public:
  /// Retain launch configuration and borrow callbacks through termination, deferring initialization
  /// failure reporting until start.
  FirefoxProcessOwner(std::filesystem::path workspace_import_socket, FirefoxProcessConfig config,
                      FirefoxProcessObservationTarget observations,
                      RuntimeDiagnosticTarget diagnostics = {}) noexcept;
  /// Request stop and wait for process and profile cleanup.
  ~FirefoxProcessOwner() noexcept;
  /// Prevent duplicate ownership of a monitored process.
  FirefoxProcessOwner(const FirefoxProcessOwner&) = delete;
  /// Prohibit overwriting supervision state by copying.
  FirefoxProcessOwner& operator=(const FirefoxProcessOwner&) = delete;
  /// Keep the monitored owner at a stable address.
  FirefoxProcessOwner(FirefoxProcessOwner&&) = delete;
  /// Disallow transferring a live monitor by assignment.
  FirefoxProcessOwner& operator=(FirefoxProcessOwner&&) = delete;
  /// Launch the isolated child or report terminal failure, requiring SIGINT and SIGTERM to be
  /// blocked on the calling thread.
  [[nodiscard]] FirefoxProcessStartResult start() noexcept;
  /// Request graceful shutdown and let the monitor enforce the deadline.
  void request_stop() noexcept;
  /// Join monitoring and ensure any installed child is settled.
  void wait() noexcept;
  /// Read a synchronized copy of process disposition and stop evidence.
  [[nodiscard]] FirefoxProcessLifecycle lifecycle() const noexcept;

private:
  /// Construct a fallback owner capable of reporting failed initialization.
  explicit FirefoxProcessOwner(FirefoxProcessObservationTarget observations) noexcept;
  /// Route test settlement through the retained PID wait implementation.
  void prefer_retained_pid_wait_for_test() noexcept;
  class Implementation;
  /// Borrowed notification target available even when initialization fails.
  FirefoxProcessObservationTarget observations_{};
  /// Startup failure reported when no implementation could be created.
  FirefoxProcessLifecycle fallback_lifecycle_{.terminal = FirefoxProcessTerminal::StartupFailed};
  /// Suppress duplicate publication of fallback failure.
  bool fallback_published_ = false;
  /// Owns child custody, monitoring descriptors and restart policy.
  std::unique_ptr<Implementation> implementation_;
  friend class ::mmltk::test::FirefoxProcessOwnerTestAccess;
};

/// Interrupt and termination signals handled by the application runtime.
inline constexpr std::array kBrowserRuntimeSignals{SIGINT, SIGTERM};
/// Populate a signal set with runtime shutdown signals and report success.
[[nodiscard]] bool browser_runtime_signal_set(sigset_t& signals) noexcept;
/// Block runtime shutdown signals on the calling thread before creating workers.
[[nodiscard]] bool block_browser_runtime_signals() noexcept;
/// Preserve normal exit codes in healthy applications and accept requested SIGTERM only without
/// forced termination, returning a nonzero status on unhealthy shutdown.
[[nodiscard]] int browser_runtime_exit_status(FirefoxProcessLifecycle firefox,
                                              bool application_healthy) noexcept;
}  // namespace mmltk::controller::services
