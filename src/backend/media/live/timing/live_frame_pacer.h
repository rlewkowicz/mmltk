#pragma once
#include "backend/media/live/analysis/analysis_frame.h"
#include "backend/media/live/ingress/live_capture.h"
#include "backend/media/live/decision/live_detection_completion.h"
#include "backend/media/live/live_display_settings.h"
#include "backend/media/capture/capture_types.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#include <cuda_runtime_api.h>

namespace mmltk::backend::media::live {
/// Advance per distinct admitted completion, repeating a picture on depth growth and skipping one
/// on shrinkage. Redraws and source skips leave the history depth unchanged.
class LivePlaybackClock final {
public:
  /// Wait eight qualifying intervals between one-frame changes in playback depth.
  static constexpr std::uint32_t kRampIntervals = 8;
  /// Reject missing or nonincreasing source identities and ramp toward the requested depth bounded
  /// by capacity and tracking history.
  [[nodiscard]] bool advance(capture::SourceArrival, std::uint32_t requested,
                             std::uint32_t capacity) noexcept;

  /// Report the current intentional delay in admitted completions.
  [[nodiscard]] std::uint32_t depth() const noexcept { return depth_; }

  /// Request a detached copy while delayed or one step before a possible depth increase.
  [[nodiscard]] bool needs_copy() const noexcept {
    return depth_ || intervals_ == kRampIntervals - 1;
  }

private:
  /// Remember the last accepted session and ordinal independently of redraw and feedback.
  LiveSourceOrder previous_{};
  /// Count how many admitted pictures behind the newest to select.
  std::uint32_t depth_{};
  /// Count steps away from the target since the last depth adjustment.
  std::uint32_t intervals_{};
};

/// Let the decision worker pace annotations using detached history that cannot prolong capture slot
/// ownership.
class LiveFramePacer final {
public:
  /// Budget retained bytes while allowing for outputs held by external readers.
  LiveFramePacer(std::size_t readers, std::size_t bytes) : readers_(readers), budget_(bytes) {}

  /// Queue initialized frame and annotation prefixes before the shared readback fence when needed,
  /// requiring the caller to quarantine both copies and source on uncertain settlement.
  [[nodiscard]] cudaError_t Enqueue(const LiveDetectionCompletion&, cudaStream_t,
                                    std::shared_ptr<void>& custody) noexcept;
  /// Install settled copies on the original completion before it escapes, dropping discarded models
  /// and yielding history on allocation failure.
  void Detach(LiveDetectionCompletion&, const LiveCandidateProduct&);

  /// Account for the decision worker's actual assist allocation in bytes before staging more
  /// history.
  void AssistStorage(std::size_t bytes) noexcept { assist_bytes_ = bytes; }

  /// Release idle slots and yield optional history when required assist bytes would exceed the
  /// shared budget.
  [[nodiscard]] bool YieldForAssist(std::size_t required) noexcept;
  /// Reset playback history and trim idle slots, limiting future growth to acquired bytes on
  /// allocation refusal.
  void Pressure(bool allocation_failure = false) noexcept;
  /// Consume the outstanding request to trim optional assistance allocations.
  [[nodiscard]] bool TrimRequested() noexcept;
  /// Choose a delayed picture under current byte pressure, returning empty for an invalid or
  /// repeated arrival.
  [[nodiscard]] LiveAnalyzedInput Select(const LiveAnalyzedInput&, std::uint64_t decided_ns,
                                         std::size_t active_assist);

private:
  struct Slot;

  /// Keep just enough per-track geometry for centered smoothing beyond the retained image window.
  struct Observation {
    /// Match the same internal tracking association on both sides of a picture.
    std::uint64_t id;
    /// Preserve observed group corners in sample pixels before centered averaging.
    std::array<float, 4> box;
  };

  /// Keep a selected input and its decision time and storage cost together.
  struct Picture {
    /// Retain the analyzed picture, decisions and optional assistance for delayed display.
    LiveAnalyzedInput input;
    /// Mark when decisions completed in steady nanoseconds for measuring playback delay.
    std::uint64_t decided_ns{};
    /// Account for the associated detached slot and active assist capacity in bytes.
    std::size_t bytes{};
  };

  /// Average complete neighboring pairs from the same track while preserving hard-clipped
  /// silhouettes.
  void Center(LiveAnalyzedInput&) const;
  /// Free only unstaged available slots and subtract their allocated bytes from reservations.
  void TrimIdle() noexcept;
  /// Allow capacity headroom for this many readers outside the picture queue.
  const std::size_t readers_;
  /// Limit shared playback and assistance capacity in bytes, reducing it on actual allocation
  /// failure.
  std::size_t budget_;
  /// Charge the existing assist storage in bytes before making optional copies.
  std::size_t assist_bytes_{};
  /// Estimate bytes for one aligned image and its initialized annotation prefixes.
  std::size_t needed_{};
  /// Track bytes held by queued pictures including their assistance.
  std::size_t retained_{};
  /// Retain the preceding ramp interval's high-water cost to stabilize depth under size
  /// fluctuations.
  std::size_t previous_peak_{};
  /// Track the largest image, annotation and assist byte cost in the current ramp interval.
  std::size_t peak_{};
  /// Count pictures contributing to the current peak measurement.
  std::uint32_t samples_{};
  /// Pool detached device allocations, excluding busy readers from reuse decisions.
  std::vector<std::shared_ptr<Slot>> slots_;
  /// Keep the slot chosen for this completion until selection or pressure reset.
  std::shared_ptr<Slot> staged_;
  /// Account for all allocated playback slot bytes including idle and externally held slots.
  std::size_t reserved_{};
  /// Mark capacity pressure until a successful detachment restores optional history.
  bool refused_{};
  /// Request release of optional assist capacity after pressure or a sustained size decrease.
  bool trim_{};
  /// Drive delay changes by accepted source order independently of rendering cadence.
  LivePlaybackClock clock_;
  /// Index admitted completions consecutively even when source ordinals skip.
  std::uint64_t sequence_{};
  /// Retain the current picture and up to the maximum tracking history in a ring.
  std::array<Picture, kLiveTrackingHistory + 1> pictures_;
  /// Keep sorted compact observations for the additional left half of the smoothing window.
  std::array<std::vector<Observation>, kLiveTrackingHistory + kLiveTrackingHistory / 2 + 1>
      observations_;
};
}  // namespace mmltk::backend::media::live
