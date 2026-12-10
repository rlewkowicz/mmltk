#pragma once
#include "../live_decision.h"
#include "../live_detection_completion.h"
#include "src/common/math/linear_assignment.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
namespace mmltk::backend::media::live {
// ByteTrack's two confidence passes and constant-velocity XYAH Kalman model.
// Only the already materialized compact candidates are used; no image readback.
class LiveTracker final {
public:
 void Update(const LiveDetectionCompletion&, LiveTrackingSettings, LiveFrameDecisions&);

private:
 struct Axis {
  float position{}, velocity{}, pp{}, pv{}, vv{};
 };
 struct Track {
  std::uint64_t id{}, seen{};
  std::int32_t category{};
  bool active{}, matched{};
  std::array<Axis, 4> axes{};
  std::array<std::array<float, 4>, kLiveTrackingHistory> history{};
  std::uint32_t cursor{}, count{};
  std::array<float, 4> sum{};
  std::uint32_t averaged_frames{};
  void Initialize(const std::array<float, 4>&);
  void Predict(float dt);
  void Observe(const std::array<float, 4>&);
  void Remember(const std::array<float, 4>&);
  void ClearHistory();
  [[nodiscard]] std::array<float, 4> Box() const;
  [[nodiscard]] std::array<float, 4> Smooth(std::uint32_t);
 };
 struct Detection {
  std::size_t ordinal{};
  std::int32_t category{};
  float score{};
  std::array<float, 4> box{};
  bool matched{};
 };
 void Associate(bool high, std::uint64_t sequence);
 std::vector<Track> tracks_;
 std::vector<Detection> detections_;
 std::vector<std::size_t> rows_, columns_, assignments_, reusable_;
 std::vector<double> costs_;
 std::vector<std::int64_t> matched_rows_, matched_columns_;
 common::math::RectangularLsApWorkspace solver_;
 LiveFrameId frame_{};
 LiveSpatialBinding binding_{};
 std::shared_ptr<const LiveCompiledPolicy> policy_;
 std::uint64_t generation_{}, sequence_{}, next_id_{};
};
}  // namespace mmltk::backend::media::live
