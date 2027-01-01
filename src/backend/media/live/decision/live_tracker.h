#pragma once
#include "backend/media/live/live_decision.h"
#include "live_detection_completion.h"
#include "common/math/linear_assignment.h"
#include "common/system/numa_memory.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <vector>

namespace mmltk::backend::media::live {
/// Associates compact boxes in two ByteTrack confidence passes using a constant-velocity Kalman
/// model without image readback.
class LiveTracker final {
public:
  /// Bind reusable track history and assignment scratch to locked memory on the requested NUMA
  /// node.
  explicit LiveTracker(int numa_node);
  /// Assign identities and optional smoothed boxes, rejecting invalid history lengths and reusing
  /// held decisions without advancing motion.
  void Update(const LiveDetectionCompletion&, LiveTrackingSettings, LiveFrameDecisions&,
              const LiveFrameDecisions* rendered);

private:
  /// Tracks one center, aspect ratio or height component and its uncertainty.
  struct Axis {
    /// Estimates the current coordinate in pixels or the dimensionless aspect ratio.
    float position{};
    /// Estimates coordinate change per source sequence step.
    float velocity{};
    /// Stores the variance of the estimated position.
    float pp{};
    /// Stores covariance between position and velocity.
    float pv{};
    /// Stores the variance of estimated velocity.
    float vv{};
  };

  /// Maintains one category-specific identity with motion and bounded box history.
  struct Track {
    /// Distinguishes successive occupants of a reusable slot.
    std::uint64_t id{};
    /// Records the last source sequence matched to this identity.
    std::uint64_t seen{};
    /// Restricts association to detections of the same class.
    std::int32_t category{};
    /// Keeps a temporarily lost track eligible within its configured gap.
    bool active{};
    /// Protects this frame's assignments from reuse during the lower-confidence pass.
    bool matched{};
    /// Models center coordinates, width-to-height ratio and height independently.
    std::array<Axis, 4> axes{};
    /// Stores recently observed corner boxes in a bounded ring.
    std::array<std::array<float, 4>, kLiveTrackingHistory> history{};
    /// Indexes the next history entry to overwrite.
    std::uint32_t cursor{};
    /// Counts valid boxes retained up to the history limit.
    std::uint32_t count{};
    /// Maintains coordinate sums for the active smoothing interval.
    std::array<float, 4> sum{};
    /// Identifies the window length represented by the running sums.
    std::uint32_t averaged_frames{};
    /// Seed motion from measured box geometry with zero velocity and discard prior history.
    void Initialize(const std::array<float, 4>&);
    /// Advance position and covariance by the elapsed number of frame sequence steps.
    void Predict(float dt);
    /// Correct the motion estimate with a measured box and remember its corners.
    void Observe(const std::array<float, 4>&);
    /// Append one box and update any active moving sum with the outgoing sample removed.
    void Remember(const std::array<float, 4>&);
    /// Discard smoothing samples without disturbing identity or motion.
    void ClearHistory();
    /// Reconstruct predicted pixel corners with strictly positive dimensions.
    [[nodiscard]] std::array<float, 4> Box() const;
    /// Average the requested number of recent observations or all available samples if fewer.
    [[nodiscard]] std::array<float, 4> Smooth(std::uint32_t);
  };

  /// Represents an eligible merged detection awaiting motion association.
  struct Detection {
    /// Identifies the representative decision receiving this match.
    std::size_t ordinal{};
    /// Selects compatible tracks for cost computation.
    std::int32_t category{};
    /// Selects the confidence pass and permits new identities for visible unmatched detections
    /// scoring at least 0.25.
    float score{};
    /// Supplies finite, positive-area pixel bounds for motion matching.
    std::array<float, 4> box{};
    /// Excludes an assigned detection from further matching or identity creation.
    bool matched{};
  };

  /// Match same-class boxes by IoU of at least 0.2 for scores at or above 0.25 and 0.5 for lower
  /// scores, throwing on solver failure.
  void Associate(bool high, std::uint64_t sequence);
  /// Keeps history and assignment capacity resident through policy edits and enablement changes.
  common::system::NumaMemoryResource memory_;
  /// Reuses slots for current and lost identities up to twice the observed candidate high-water
  /// count.
  std::pmr::vector<Track> tracks_;
  /// Stages eligible representatives with adjusted scores of at least 0.1.
  std::pmr::vector<Detection> detections_;
  /// Indexes predicted tracks, narrowing to recent unmatched tracks for the second pass.
  std::pmr::vector<std::size_t> rows_;
  /// Indexes unmatched detections in the current confidence band.
  std::pmr::vector<std::size_t> columns_;
  /// Maps representative ordinals to track slots or the absent sentinel.
  std::pmr::vector<std::size_t> assignments_;
  /// Prioritizes inactive then oldest unmatched slots for new identities.
  std::pmr::vector<std::size_t> reusable_;
  /// Stores the rectangular overlap costs including explicit unmatched alternatives.
  std::pmr::vector<double> costs_;
  /// Receives selected track row indices from the assignment solver.
  std::pmr::vector<std::int64_t> matched_rows_;
  /// Receives paired detection or dummy column indices.
  std::pmr::vector<std::int64_t> matched_columns_;
  /// Retains linear assignment workspace across both passes and future frames.
  common::math::RectangularLsApWorkspace solver_;
  /// Prevents repeated evaluation of one frame from advancing temporal state.
  LiveFrameId frame_{};
  /// Invalidates tracks when the spatial capture mapping changes.
  LiveSpatialBinding binding_{};
  /// Detects recipe changes that require clearing coordinate history while preserving motion.
  std::shared_ptr<const LiveCompiledPolicy> policy_;
  /// Resets motion association across model admissions.
  std::uint64_t generation_{};
  /// Records the previous source sequence for prediction intervals and rewind detection.
  std::uint64_t sequence_{};
  /// Advances when a visible high-confidence observation needs a fresh identity.
  std::uint64_t next_id_{};
};
}  // namespace mmltk::backend::media::live
