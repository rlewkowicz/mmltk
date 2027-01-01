#pragma once
#include <cstdint>
#include <string>

namespace mmltk::backend::media::capture {
/// Classifies capture operation outcomes for retry, cancellation and failure handling.
enum class StatusCode : std::uint8_t {
  /// The requested operation succeeded.
  kOk = 0,
  /// Current state prevents completion, such as an unavailable filled slot.
  kNotReady,
  /// An argument or ownership token failed validation.
  kInvalidArgument,
  /// An existing run still occupies the session.
  kAlreadyRunning,
  /// The operation requires a run that is no longer active.
  kNotRunning,
  /// The requested camera or its input signal is unavailable.
  kNoDevice,
  /// A CUDA operation failed during capture or resource handling.
  kCudaError,
  /// The requested format, device capability or route cannot be supported.
  kUnsupported,
  /// Screen selection or authorization was cancelled.
  kPermissionCancelled,
  /// Desktop permissions prohibit the requested capture.
  kPermissionDenied,
  /// The authorized session or portal connection closed.
  kPortalClosed,
  /// Portal setup or reply validation failed.
  kPortalError,
  /// The screen stream failed to negotiate or deliver usable buffers.
  kStreamError,
  /// An unexpected acquisition or owner operation failed.
  kInternalError,
  /// The requested resources exceed the available capture budget.
  kCapacityRefused,
};
/// Distinguishes the physical cause of unavailable video input when known.
enum class PhysicalAbsence : std::uint8_t {
  /// No specific physical cause was established.
  Unknown,
  /// The camera device itself is unavailable.
  Camera,
  /// The camera lacks the required HDMI input signal.
  HdmiSignal
};

/// Pairs a capture result category with diagnostic detail and optional physical cause.
struct Status {
  /// Operation outcome, initially successful.
  StatusCode code = StatusCode::kOk;
  /// Owned explanation of the failure for diagnostics or presentation.
  std::string message;
  /// Optional classification of missing hardware or source signal.
  PhysicalAbsence absence{};

  /// Return true exactly for the success category.
  [[nodiscard]] bool ok() const noexcept { return code == StatusCode::kOk; }

  /// Allow an explicit truth test for successful operations.
  [[nodiscard]] explicit operator bool() const noexcept { return ok(); }

  /// Create a successful result with no diagnostic or known absence.
  static Status Ok() { return {}; }
};
}  // namespace mmltk::backend::media::capture
