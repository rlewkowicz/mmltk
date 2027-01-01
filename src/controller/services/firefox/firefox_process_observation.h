#pragma once

namespace mmltk::controller::services {
/// Physical disposition of the browser root process.
enum class FirefoxProcessTerminal : unsigned char {
  /// The owner has yet to publish a final result.
  Pending,
  /// The child returned a normal process exit code.
  Exited,
  /// A signal ended the child’s execution.
  Signaled,
  /// Launch or monitoring infrastructure prevented normal settlement.
  StartupFailed,
};

/// Browser process outcome together with shutdown and infrastructure evidence.
struct FirefoxProcessLifecycle final {
  /// Determines how to interpret the recorded process status.
  FirefoxProcessTerminal terminal = FirefoxProcessTerminal::Pending;
  /// Exit code, 128 plus terminating signal, or failure status.
  int status = 1;
  /// The owner received a shutdown request before settlement.
  bool stop_requested = false;
  /// The owner selected forced termination after a stop deadline or supervision failure.
  bool kill_selected = false;
  /// Exact startup or infrastructure errno when available, independent of exit policy.
  int error_code = 0;

  /// Check whether a final disposition has replaced the pending state.
  [[nodiscard]] bool settled() const noexcept {
    return terminal != FirefoxProcessTerminal::Pending;
  }

  /// Compare all process, shutdown and infrastructure facts.
  bool operator==(const FirefoxProcessLifecycle&) const = default;
};
/// Distinguishes process settlement from failure of the monitoring infrastructure.
enum class FirefoxPhysicalObservationKind : unsigned char {
  /// The owner published a final process disposition.
  ProcessTerminal,
  /// An infrastructure error affected process supervision.
  InfrastructureFailure,
};

/// Physical result submitted to the application’s browser lifecycle owner.
struct FirefoxPhysicalObservation final {
  /// Selects the category of evidence supplied to the receiver.
  FirefoxPhysicalObservationKind kind = FirefoxPhysicalObservationKind::InfrastructureFailure;
  /// Captured lifecycle facts at the time of notification.
  FirefoxProcessLifecycle process{};
};
}  // namespace mmltk::controller::services
