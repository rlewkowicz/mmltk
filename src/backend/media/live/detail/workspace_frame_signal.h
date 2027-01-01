#pragma once
#include "backend/media/live/live_types.h"
#include <atomic>
#include <cstdint>
#include <exception>
#include <optional>

namespace mmltk::backend::media::live {
/// Publishes one coherent latest frame while move-only compositor leases retain exclusive slot
/// ownership.
class LiveCompletedFramePublication final {
public:
  /// Issue a new monotonic revision independently of whether the frame is published.
  std::uint64_t next_revision() noexcept { return issued_.fetch_add(1U) + 1U; }

  /// Store a valid newer revision, allowing observers to skip intermediate frames.
  void publish(PhysicalFrameRevision revision) noexcept;
  /// Read matching frame, slot and event values, retrying across an overlapping publication.
  [[nodiscard]] PhysicalFrameRevision snapshot() const noexcept;
  /// Return the coherent revision only when its identity is valid.
  [[nodiscard]] std::optional<PhysicalFrameRevision> newest_revision() const noexcept;
  /// Withdraw the published frame without resetting the revision allocator.
  void clear() noexcept;

private:
  /// Store a coherent identity with one writer, terminating if publication overlaps an active
  /// mutation.
  void store(PhysicalFrameRevision revision) noexcept;
  static_assert(std::atomic<std::uint64_t>::is_always_lock_free);
  static_assert(std::atomic<std::uint32_t>::is_always_lock_free);
  // CLEANUP-IGNORE: This production signal owns atomic frame identity fields unrelated to test-backend counters.
  static_assert(std::atomic<std::uintptr_t>::is_always_lock_free);
  // CLEANUP-IGNORE: Frame publication identity is production signal state, not fake-backend transfer telemetry.
  /// Uses odd values during mutation and even values for stable snapshots.
  std::atomic<std::uint64_t> sequence_{0U};
  /// Counts allocated revision numbers across publication resets.
  std::atomic<std::uint64_t> issued_{};
  /// Identifies the current output generation or zero when clear.
  std::atomic<std::uint64_t> revision_{0U};
  /// Identifies the session that owns the published source frame.
  std::atomic<std::uint64_t> frame_session_{0U};
  /// Distinguishes the source frame within its session.
  std::atomic<std::uint64_t> frame_sequence_{0U};
  /// Indexes the compositor slot to request when acquiring the revision.
  std::atomic<std::uint32_t> slot_{0U};
  /// Carries the borrowed readiness event identity for this slot generation.
  std::atomic<std::uintptr_t> ready_{0U};
};
}  // namespace mmltk::backend::media::live
