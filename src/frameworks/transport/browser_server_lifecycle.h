#pragma once
#include <cstdint>

/// Track callback identity and output admission across browser connections.
namespace mmltk::frameworks::transport::detail {
/// Distinguish a live peer from a replaced socket and guard its single closure notification.
struct BrowserPeerLifecycle final {
  /// Identity assigned when this socket was admitted.
  std::uint64_t generation = 0U;
  /// Suppress duplicate close callbacks, including those from sockets never opened.
  bool closure_notified = true;

  /// Bind a fresh generation and arm its single close notification.
  void opened(const std::uint64_t value) noexcept {
    generation = value;
    closure_notified = false;
  }

  /// Return true only for the first closure after an open.
  [[nodiscard]] bool begin_close() noexcept {
    if (closure_notified)
      return false;
    closure_notified = true;
    return true;
  }
};
/// Determine which threads may submit records for the current generation.
enum class BrowserOutputPhase : std::uint8_t {
  /// Refuse all submissions until the next peer begins bootstrap.
  Closed,
  /// Reserve admission for owner-thread bootstrap records.
  Opening,
  /// Allow both owner and worker submissions.
  Open,
};

/// Coordinate generation-specific publication so workers cannot overtake initial state.
struct BrowserOutputEpoch final {
  /// Identity of the last peer to begin opening, retained across closure.
  std::uint64_t generation = 0U;
  /// Current admission policy for the stored identity.
  BrowserOutputPhase phase = BrowserOutputPhase::Closed;

  /// Replace the peer identity and reserve output for its owner.
  void begin_open(const std::uint64_t value) noexcept {
    generation = value;
    phase = BrowserOutputPhase::Opening;
  }

  /// Admit workers only if the same generation is still opening.
  void finish_open(const std::uint64_t value) noexcept {
    if (generation == value && phase == BrowserOutputPhase::Opening)
      phase = BrowserOutputPhase::Open;
  }

  /// Revoke all admission without reusing the old generation.
  void close() noexcept { phase = BrowserOutputPhase::Closed; }

  /// Accept either thread when open and only the owner during bootstrap.
  [[nodiscard]] bool admits(const bool owner_thread) const noexcept {
    return phase == BrowserOutputPhase::Open ||
           (phase == BrowserOutputPhase::Opening && owner_thread);
  }
};
}  // namespace mmltk::frameworks::transport::detail
