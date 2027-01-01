#pragma once
#include <cstdint>
#include <functional>
#include <mutex>

namespace mmltk::controller {
/// Pause acceptance observations while GPU work and socket processing continue.
class PresentationAcceptanceGate final {
public:
  /// Identifies the event intercepted by the acceptance fixture.
  enum class Boundary : std::uint8_t {
    /// A physical read completion is being held.
    Completion,
    /// Capacity pressure was observed for the armed or held read.
    Capacity,
    /// Arena replacement awaits the fallback draw.
    Supersession
  };

  /// Identifies the held read or replacement arena for an observer.
  struct Receipt final {
    /// Upper capability word of the source or replacement.
    std::uint64_t source_high = 0U;
    /// Lower capability word of the source or replacement.
    std::uint64_t source_low = 0U;
    /// Source transfer number when holding a physical completion.
    std::uint64_t transfer = 0U;
    /// Arena publication matched to the held transfer.
    std::uint64_t publication = 0U;
    /// Observation stage reported to the fixture.
    Boundary boundary = Boundary::Completion;
  };

  /// Replace the callback used to wake the writer after release.
  void SetWake(std::function<void()>);
  /// Install the receipt observer required before arming a completion.
  void SetObserver(std::function<void(Receipt)>);
  /// Arm one completion if an observer is installed and no hold is active or pending.
  [[nodiscard]] bool Arm();
  /// Wake the writer after clearing a completion hold or return false if none is active.
  [[nodiscard]] bool Release();
  /// Capture the first armed receipt and return true while completions must remain deferred.
  [[nodiscard]] bool Hold(Receipt);
  /// Remember pressure before capture and notify once per held receipt.
  void ObserveCapacity();
  /// Hold arena supersession independently and report the pending capability once.
  void HoldSupersession(std::uint64_t high, std::uint64_t low);
  /// Check whether the fallback draw still blocks arena replacement.
  [[nodiscard]] bool SupersessionHeld();
  /// Release a pending arena replacement and wake the writer, returning false if no hold exists.
  [[nodiscard]] bool ReleaseSupersession();
  /// Permanently disable holds, clear observers and wake the writer.
  void Stop() noexcept;

private:
  /// Protects gate state while callbacks are copied for invocation outside the lock.
  std::mutex mutex_;
  /// Notification used when blocked processing can resume.
  std::function<void()> wake_;
  /// Receives captured completion, capacity and replacement observations.
  std::function<void(Receipt)> observer_;
  /// The next eligible completion must be captured.
  bool armed_ = false;
  /// An intercepted completion still awaits explicit release.
  bool held_ = false;
  /// Pressure occurred during the current acceptance cycle.
  bool capacity_seen_ = false;
  /// A pending arena must survive until the fallback draw.
  bool supersession_held_ = false;
  /// Captured read identity reused when reporting capacity pressure.
  Receipt receipt_{};
  /// Terminal latch preventing rearming after shutdown.
  bool stopped_ = false;
};
}  // namespace mmltk::controller
