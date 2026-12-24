#pragma once
#include "src/backend/models/rfdetr/contract/prediction_limits.h"
#include "src/backend/models/rfdetr/contract/evaluation_metrics.h"
#include <array>
#include <span>
#include "src/backend/data/compiled/compiled_format.h"
#include "src/backend/models/rfdetr/core/keypoint_prediction.h"
#include "src/backend/data/catalog/class_catalog.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>
namespace mmltk::backend::models::rfdetr {
struct PhaseTiming {
 double seconds = 0.0;
 double img_per_s = 0.0;
 std::size_t images = 0;
};
enum class EvaluationMetricSet : std::uint8_t {
 BBox,
 BBoxAndMask,
 BBoxAndKeypoint,
};
[[nodiscard]] constexpr const char* evaluation_metric_set_name(const EvaluationMetricSet metric_set) noexcept {
 switch (metric_set) {
  case EvaluationMetricSet::BBox: return "bbox";
  case EvaluationMetricSet::BBoxAndMask: return "bbox_and_mask";
  case EvaluationMetricSet::BBoxAndKeypoint: return "bbox_and_keypoint";
 }
 return "unknown";
}
struct EncodedMask {
 uint32_t height = 0;
 uint32_t width = 0;
 uint32_t area = 0;
 std::vector<std::pair<uint32_t, uint32_t>> runs;
 void reset(uint32_t new_height, uint32_t new_width) {
  height = new_height;
  width = new_width;
  area = 0;
  runs.clear();
 }
 void append_run(uint32_t start, uint32_t length, std::size_t maximum_runs) {
  if (runs.size() == maximum_runs) throw std::invalid_argument("RF-DETR encoded masks exceed aggregate storage capacity");
  // Spare storage follows emitted runs, independently of the aggregate allowance.
  if (runs.size() == runs.capacity()) runs.reserve(std::min(maximum_runs, std::max(std::size_t{1U}, runs.capacity() * 2U)));
  runs.emplace_back(start, length);
 }
};
template <typename ValueAt>
void encode_mask_values_into(const uint32_t height, const uint32_t width, EncodedMask& mask, ValueAt&& value_at, std::size_t maximum_runs = kMaximumPredictionMaskRuns) {
 mask.reset(height, width);
 if (width == 0U || height == 0U) return;
 const auto pixel_count = static_cast<uint32_t>(checked_prediction_extent(width, height, kMaximumEncodedMaskPixels));
 maximum_runs = std::min(maximum_runs, kMaximumPredictionMaskRuns);
 bool in_run = false;
 uint32_t run_start = 0;
 uint32_t run_length = 0;
 for (uint32_t index = 0; index < pixel_count; ++index) {
  const bool value = value_at(index);
  mask.area += value ? 1U : 0U;
  if (value) {
   if (!in_run) {
    in_run = true;
    run_start = index;
    run_length = 1;
   } else {
    ++run_length;
   }
  } else if (in_run) {
   mask.append_run(run_start, run_length, maximum_runs);
   in_run = false;
   run_length = 0;
  }
 }
 if (in_run) { mask.append_run(run_start, run_length, maximum_runs); }
}
void encode_mask_from_packed_data_into(const std::uint8_t* data, std::uint32_t height, std::uint32_t width, EncodedMask& mask, std::size_t maximum_runs = kMaximumPredictionMaskRuns);
EncodedMask encode_mask_from_packed_data(const std::uint8_t* data, std::uint32_t height, std::uint32_t width);
// Ordering does not clip. Producers clip predictions to their image-content bounds.
inline std::array<float, 4> ordered_xyxy(const float* box_values) {
 const float x1 = box_values[0];
 const float y1 = box_values[1];
 const float x2 = box_values[2];
 const float y2 = box_values[3];
 return {
  std::min(x1, x2),
  std::min(y1, y2),
  std::max(x1, x2),
  std::max(y1, y2),
 };
}
struct PredictedKeypoint final {
 float x = 0, y = 0, confidence = 0;
 // Precision P = L L^T in the same coordinate domain as x/y.
 std::array<float, 3> precision_cholesky{};
};
[[nodiscard]] PredictedKeypoint decode_prediction_keypoint(const KeypointPrediction& packet);
[[nodiscard]] PredictedKeypoint map_prediction_keypoint(PredictedKeypoint point, double scale_x, double scale_y, double offset_x = 0, double offset_y = 0);
// Symmetric pixel covariance [xx, xy, yy]; unavailable/degenerate input is NaN.
[[nodiscard]] std::array<float, 3> keypoint_covariance(const PredictedKeypoint& point);
// Contiguous x/y pairs per joint; candidate rows may have trailing padding.
struct KeypointPredictionView final {
 static constexpr std::ptrdiff_t joint_stride = 2;
 const float* data = nullptr;
 std::ptrdiff_t prediction_stride = 0;
 std::size_t joint_capacity = 0;
 void validate(std::size_t candidates, const char* invalid_extent) const {
  if (candidates > kMaximumPredictionCandidates || (candidates && !data) || joint_capacity > mmltk::backend::data::catalog::kKeypointsPerClassCapacity ||
      prediction_stride < static_cast<std::ptrdiff_t>(joint_capacity) * joint_stride)
   throw std::invalid_argument(invalid_extent);
  if (candidates) static_cast<void>(checked_prediction_extent(candidates, prediction_stride, kMaximumPredictionTensorBytes / sizeof(float)));
 }
 [[nodiscard]] std::array<float, joint_stride> xy(std::size_t prediction, std::size_t joint) const noexcept {
  const auto* pair = data + prediction * prediction_stride + joint * joint_stride;
  return {pair[0], pair[1]};
 }
};
[[nodiscard]] double keypoint_oks(const KeypointPredictionView&, std::size_t prediction, std::span<const mmltk::backend::data::PackedKeypoint> target, std::span<const double> sigmas,
 const std::array<float, 4>& target_box, double target_area, const std::array<double, 2>& source_scale);
struct Prediction {
 int image_id = 0;
 int class_reference = 0;
 mmltk::backend::data::catalog::ClassReferenceDomain class_domain = mmltk::backend::data::catalog::ClassReferenceDomain::Foreground;
 float score = 0.0f;
 std::array<float, 4> bbox_xyxy{};
 EncodedMask mask{};
 bool has_mask = false;
 std::vector<PredictedKeypoint> keypoints{};
 std::vector<mmltk::backend::data::catalog::KeypointVisibility> keypoint_visibility{};
};
struct BBoxPredictionView {
 int image_id = 0;
 const float* scores = nullptr;
 const std::int64_t* labels_zero_based = nullptr;
 const float* boxes_xyxy = nullptr;
 size_t count = 0;
 std::ptrdiff_t score_stride = 1;
 std::ptrdiff_t label_stride = 1;
 std::ptrdiff_t box_stride = 4;
};
struct PackedMaskPredictionView {
 const std::uint8_t* data = nullptr;
 std::ptrdiff_t prediction_stride = 0;
 std::uint32_t height = 0;
 std::uint32_t width = 0;
};
struct AlignmentStats {
 size_t images_compared = 0;
 double top1_score_abs_diff_mean = 0.0;
 double top1_score_abs_diff_max = 0.0;
 double top1_box_abs_diff_px_mean = 0.0;
 double top1_box_abs_diff_px_max = 0.0;
 double top1_mask_xor_pixels_mean = 0.0;
 double top1_mask_xor_pixels_max = 0.0;
};
}  // namespace mmltk::backend::models::rfdetr
