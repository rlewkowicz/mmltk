#pragma once
#include <atomic>
#include <cstddef>

namespace mmltk::backend::media::live {
/// Bounds concurrent output callbacks and lets shutdown wait for all issued leases.
class LiveOutputCallbackLifetime final {
public:
  /// Notifies a borrowed owner without throwing when callback capacity returns.
  using Wake = void (*)(void*) noexcept;

  /// Install a fixed callback limit and optional wake target that must outlive all releases.
  LiveOutputCallbackLifetime(const std::size_t capacity, void* owner, const Wake wake) noexcept
      : capacity_(capacity), owner_(owner), wake_(wake) {}

  /// Reserve one callback atomically or return false at capacity.
  [[nodiscard]] bool acquire() noexcept {
    std::size_t active = active_.load(std::memory_order_relaxed);
    while (active < capacity_) {
      if (active_.compare_exchange_weak(active, active + 1U, std::memory_order_acq_rel,
                                        std::memory_order_relaxed))
        return true;
    }
    return false;
  }

  /// Return one outstanding reservation and wake the owner, ignoring an already empty count.
  void release() noexcept {
    std::size_t active = active_.load(std::memory_order_relaxed);
    for (;;) {
      if (active == 0U)
        return;
      if (active_.compare_exchange_weak(active, active - 1U, std::memory_order_acq_rel,
                                        std::memory_order_relaxed))
        break;
    }
    if (wake_ == nullptr)
      return;
    wake_(owner_);
  }

  /// Check whether every reserved output callback has returned.
  [[nodiscard]] bool idle() const noexcept { return active_.load(std::memory_order_acquire) == 0U; }

private:
  /// Sets the maximum number of outstanding callback reservations.
  std::size_t capacity_ = 0U;
  /// Borrows the context passed to the release notification.
  void* owner_ = nullptr;
  /// Optionally signals a successful decrement to the run owner.
  Wake wake_ = nullptr;
  /// Counts issued reservations whose completion paths have not returned.
  std::atomic<std::size_t> active_{0U};
};

/// Returns an existing callback reservation on scope exit.
class LiveOutputCallbackGuard final {
public:
  /// Adopt one already acquired reservation from a lifetime tracker that outlives the guard.
  explicit LiveOutputCallbackGuard(LiveOutputCallbackLifetime& lifetime) noexcept
      : lifetime_(&lifetime) {}

  /// Release the adopted callback capacity and notify the owner.
  ~LiveOutputCallbackGuard() { lifetime_->release(); }

  /// Prevent two guards from returning one reservation.
  LiveOutputCallbackGuard(const LiveOutputCallbackGuard&) = delete;
  /// Keep a pending release bound to its original tracker.
  LiveOutputCallbackGuard& operator=(const LiveOutputCallbackGuard&) = delete;

private:
  /// Borrows the counter that receives the reservation on destruction.
  LiveOutputCallbackLifetime* lifetime_;
};
}  // namespace mmltk::backend::media::live
