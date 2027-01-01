#include "live_tracker.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace mmltk::backend::media::live {
namespace {
/// Marks a candidate with no assigned track slot.
constexpr std::size_t absent = std::numeric_limits<std::size_t>::max();

/// Convert corner coordinates to center, aspect ratio and height, flooring height at one thousandth
/// of a pixel.
std::array<float, 4> xyah(const std::array<float, 4>& box) {
  const auto height = std::max(box[3] - box[1], .001F);
  return {(box[0] + box[2]) * .5F, (box[1] + box[3]) * .5F, (box[2] - box[0]) / height, height};
}

/// Compute intersection over union, returning zero for a nonpositive union area.
float iou(const std::array<float, 4>& a, const std::array<float, 4>& b) {
  const auto intersection = std::max(0.F, std::min(a[2], b[2]) - std::max(a[0], b[0])) *
                            std::max(0.F, std::min(a[3], b[3]) - std::max(a[1], b[1]));
  const auto area = (a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]) - intersection;
  return area > 0 ? intersection / area : 0;
}
}  // namespace

LiveTracker::LiveTracker(int numa_node)
    : memory_(numa_node, common::system::NumaMemory::Lock::Pages),
      tracks_(&memory_),
      detections_(&memory_),
      rows_(&memory_),
      columns_(&memory_),
      assignments_(&memory_),
      reusable_(&memory_),
      costs_(&memory_),
      matched_rows_(&memory_),
      matched_columns_(&memory_),
      solver_(&memory_) {
}

void LiveTracker::Track::Initialize(const std::array<float, 4>& box) {
  const auto measured = xyah(box);
  for (std::size_t i = 0; i < axes.size(); ++i) {
    const float p = i == 2 ? .01F : measured[3] / 10.F;
    const float v = i == 2 ? .00001F : measured[3] / 16.F;
    axes[i] = {measured[i], 0, p * p, 0, v * v};
  }
  ClearHistory();
}

void LiveTracker::Track::ClearHistory() {
  cursor = count = averaged_frames = 0;
  sum = {};
}

void LiveTracker::Track::Predict(float dt) {
  const auto height = std::max(axes[3].position, .001F);
  for (std::size_t i = 0; i < axes.size(); ++i) {
    auto& a = axes[i];
    const auto p = i == 2 ? .01F : height / 20.F;
    const auto v = i == 2 ? .00001F : height / 160.F;
    a.position += dt * a.velocity;
    a.pp += 2 * dt * a.pv + dt * dt * a.vv + p * p * dt;
    a.pv += dt * a.vv;
    a.vv += v * v * dt;
  }
}

void LiveTracker::Track::Observe(const std::array<float, 4>& box) {
  const auto measured = xyah(box);
  const auto height = std::max(axes[3].position, .001F);
  for (std::size_t i = 0; i < axes.size(); ++i) {
    auto& a = axes[i];
    const auto noise = i == 2 ? .1F : height / 20.F;
    const auto projected = a.pp + noise * noise;
    const auto kp = a.pp / projected, kv = a.pv / projected, residual = measured[i] - a.position;
    a.position += kp * residual;
    a.velocity += kv * residual;
    a.vv -= kv * a.pv;
    a.pv *= 1 - kp;
    a.pp *= 1 - kp;
  }
  Remember(box);
}

void LiveTracker::Track::Remember(const std::array<float, 4>& box) {
  if (averaged_frames)
    for (std::size_t i = 0; i < sum.size(); ++i) {
      if (count >= averaged_frames)
        sum[i] -=
            history[(cursor + kLiveTrackingHistory - averaged_frames) % kLiveTrackingHistory][i];
      sum[i] += box[i];
    }
  history[cursor] = box;
  cursor = (cursor + 1) % kLiveTrackingHistory;
  count = std::min(count + 1, kLiveTrackingHistory);
}

std::array<float, 4> LiveTracker::Track::Box() const {
  const auto h = std::max(axes[3].position, .001F), w = std::max(axes[2].position * h, .001F);
  return {axes[0].position - w * .5F, axes[1].position - h * .5F, axes[0].position + w * .5F,
          axes[1].position + h * .5F};
}

std::array<float, 4> LiveTracker::Track::Smooth(std::uint32_t frames) {
  const auto used = std::min(count, frames);
  if (averaged_frames != frames) {
    sum = {};
    for (std::uint32_t i = 0; i < used; ++i)
      for (std::size_t axis = 0; axis < sum.size(); ++axis)
        sum[axis] += history[(cursor + kLiveTrackingHistory - 1 - i) % kLiveTrackingHistory][axis];
    averaged_frames = frames;
  }
  auto result = sum;
  if (used)
    for (auto& v : result)
      v /= static_cast<float>(used);
  return result;
}

void LiveTracker::Associate(bool high, std::uint64_t sequence) {
  // Prediction already collected active slots in their original order. Keep
  // that list even when the high pass is empty; the low pass only narrows it.
  if (!high)
    std::erase_if(rows_,
                  [&](auto i) { return tracks_[i].matched || tracks_[i].seen != sequence_; });
  columns_.clear();
  for (std::size_t i = 0; i < detections_.size(); ++i)
    if (!detections_[i].matched && (detections_[i].score >= .25F) == high)
      columns_.push_back(i);
  if (rows_.empty() || columns_.empty())
    return;
  // Private dummy columns make leaving a track unmatched an explicit assignment,
  // matching a cost-limited LAP without forcing an over-threshold pair.
  const auto columns = columns_.size() + rows_.size();
  const double limit = high ? .8 : .5;
  costs_.assign(rows_.size() * columns, limit + .000001);
  for (std::size_t r = 0; r < rows_.size(); ++r) {
    const auto& track = tracks_[rows_[r]];
    const auto predicted = track.Box();
    for (std::size_t c = 0; c < columns_.size(); ++c) {
      const auto& detection = detections_[columns_[c]];
      // Confidence selects ByteTrack's association pass; geometry determines the
      // match. Score fusion at .25 otherwise requires .8 IoU and resets jittering IDs.
      costs_[r * columns + c] =
          track.category == detection.category ? 1.0 - iou(predicted, detection.box) : 2.0;
    }
  }
  matched_rows_.resize(rows_.size());
  matched_columns_.resize(rows_.size());
  if (common::math::solve_rectangular_linear_sum_assignment(
          static_cast<std::int64_t>(rows_.size()), static_cast<std::int64_t>(columns),
          costs_.data(), false, matched_rows_.data(), matched_columns_.data(),
          solver_) != common::math::RectangularLsApStatus::kOk)
    throw std::runtime_error("Live tracking assignment failed");
  for (std::size_t i = 0; i < matched_rows_.size(); ++i) {
    const auto r = static_cast<std::size_t>(matched_rows_[i]),
               c = static_cast<std::size_t>(matched_columns_[i]);
    if (c >= columns_.size() || costs_[r * columns + c] > limit)
      continue;
    auto& track = tracks_[rows_[r]];
    auto& detection = detections_[columns_[c]];
    track.Observe(detection.box);
    track.seen = sequence;
    track.matched = detection.matched = true;
    assignments_[detection.ordinal] = rows_[r];
  }
}

void LiveTracker::Update(const LiveDetectionCompletion& source, LiveTrackingSettings settings,
                         LiveFrameDecisions& output, const LiveFrameDecisions* rendered) {
  output.tracking = settings;
  if (!settings.enabled && !settings.smooth_boxes) {
    tracks_.clear();
    frame_ = {};
    policy_.reset();
    return;
  }
  if (!settings.history_frames || settings.history_frames > kLiveTrackingHistory)
    throw std::invalid_argument("Invalid Live smoothing history");
  // Repainting a held result never advances the live temporal state.
  if (source.initial()) {
    const auto& initial = rendered ? *rendered : *source.initial();
    const bool same_policy =
        initial.policy == output.policy || initial.policy->Policy() == output.policy->Policy();
    if (initial.candidates.size() == output.candidates.size())
      for (const auto& group : output.groups) {
        auto& shown = output.candidates[group.representative];
        for (const auto member : output.Members(group)) {
          const auto& retained = initial.candidates[member];
          if (settings.enabled && retained.track_id)
            shown.track_id = retained.track_id;
        }
        const auto& representative = initial.candidates[group.representative];
        if (same_policy && settings.smooth_boxes &&
            initial.tracking.history_frames == settings.history_frames &&
            representative.display_box)
          shown.display_box = representative.display_box;
      }
    return;
  }
  const bool policy_changed =
      policy_ && policy_ != output.policy && policy_->Policy() != output.policy->Policy();
  policy_ = output.policy;
  // Recipes alter the measured silhouette. Keep identity and motion association,
  // but never average coordinates produced by different editing policies.
  if (policy_changed) {
    for (auto& track : tracks_)
      track.ClearHistory();
    if (frame_ == source.frame())
      for (const auto& group : output.groups) {
        const auto assigned = group.representative < assignments_.size()
                                  ? assignments_[group.representative]
                                  : absent;
        if (assigned != absent)
          tracks_[assigned].Remember(group.box);
      }
  }
  const auto binding = spatial_binding(source.capture());
  const auto sequence =
      source.capture_frame().sequence ? source.capture_frame().sequence : source.frame().sequence;
  if (source.generation() != generation_ || binding != binding_ || sequence < sequence_) {
    tracks_.clear();
    frame_ = {};
    sequence_ = 0;
    generation_ = source.generation();
    binding_ = binding;
  }
  if (frame_ != source.frame()) {
    const auto dt = static_cast<float>(std::max(std::uint64_t{1}, sequence - sequence_));
    rows_.clear();
    for (std::size_t i = 0; i < tracks_.size(); ++i) {
      auto& track = tracks_[i];
      if (track.active && sequence - track.seen > std::uint64_t{settings.lost_frames} + 1)
        track.active = false;
      track.matched = false;
      if (track.active) {
        track.Predict(dt);
        rows_.push_back(i);
      }
    }
    detections_.clear();
    assignments_.assign(output.candidates.size(), absent);
    for (const auto& group : output.groups) {
      const auto i = group.representative;
      const auto& d = output.candidates[i];
      if (d.duplicate || d.background || !d.allowed || d.adjusted < .1F)
        continue;
      const auto box = group.box;
      if (!std::ranges::all_of(box, [](float v) { return std::isfinite(v); }) || box[2] <= box[0] ||
          box[3] <= box[1])
        continue;
      detections_.push_back({i, d.class_reference, d.adjusted, box});
    }
    Associate(true, sequence);
    Associate(false, sequence);
    // Retain at most twice the observed candidate high water: one current set and
    // one lost set. Retire the oldest unmatched identity under pressure, never a
    // track assigned to this frame. The fixed history lives with its reusable slot.
    if (tracks_.size() < 2 * output.candidates.size())
      tracks_.resize(2 * output.candidates.size());
    reusable_.clear();
    const auto needs_identity = [&](const auto& d) {
      return !d.matched && d.score >= .25F && output.candidates[d.ordinal].display;
    };
    if (std::ranges::any_of(detections_, needs_identity)) {
      for (std::size_t i = 0; i < tracks_.size(); ++i)
        if (!tracks_[i].matched)
          reusable_.push_back(i);
      std::ranges::sort(reusable_, [&](auto a, auto b) {
        if (tracks_[a].active != tracks_[b].active)
          return tracks_[a].active < tracks_[b].active;
        return tracks_[a].seen < tracks_[b].seen;
      });
    }
    std::size_t next_slot{};
    for (auto& detection : detections_) {
      if (!needs_identity(detection))
        continue;
      const auto index = reusable_.at(next_slot++);
      auto* slot = &tracks_[index];
      slot->Initialize(detection.box);
      slot->id = ++next_id_;
      slot->category = detection.category;
      slot->seen = sequence;
      slot->active = slot->matched = true;
      slot->Observe(detection.box);
      assignments_[detection.ordinal] = index;
    }
    sequence_ = sequence;
    frame_ = source.frame();
  }
  for (auto& group : output.groups) {
    const auto i = group.representative;
    if (i >= assignments_.size() || assignments_[i] == absent)
      continue;
    auto& track = tracks_[assignments_[i]];
    group.association = track.id;
    if (settings.enabled)
      output.candidates[i].track_id = track.id;
    if (settings.smooth_boxes)
      output.candidates[i].display_box = track.Smooth(settings.history_frames);
  }
}
}  // namespace mmltk::backend::media::live
