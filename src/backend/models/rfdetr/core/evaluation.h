#pragma once
#include "backend/models/rfdetr/contract/prediction_limits.h"
#include "backend/models/rfdetr/contract/evaluation_metrics.h"
#include <array>
#include <span>
#include "backend/data/compiled/compiled_format.h"
#include "keypoints/keypoint_prediction.h"
#include "backend/data/catalog/class_catalog.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mmltk::backend::models::rfdetr {
/// Summarizes elapsed time and image throughput for one measured processing phase.
struct PhaseTiming {
  /// Reports wall-clock duration in seconds.
  double seconds = 0.0;
  /// Reports the phase’s effective throughput in images per second.
  double img_per_s = 0.0;
  /// Counts images included in the phase measurement.
  std::size_t images = 0;
};
/// Chooses the evaluation domains reported alongside box performance.
enum class EvaluationMetricSet : std::uint8_t {
  /// Evaluates bounding-box detections alone.
  BBox,
  /// Evaluates both box overlap and segmentation-mask overlap.
  BBoxAndMask,
  /// Evaluates boxes together with object keypoint similarity.
  BBoxAndKeypoint,
};

/// Returns the stable metric-set label or an unknown marker for unrecognized values.
[[nodiscard]] constexpr const char* evaluation_metric_set_name(
    const EvaluationMetricSet metric_set) noexcept {
  switch (metric_set) {
    case EvaluationMetricSet::BBox:
      return "bbox";
    case EvaluationMetricSet::BBoxAndMask:
      return "bbox_and_mask";
    case EvaluationMetricSet::BBoxAndKeypoint:
      return "bbox_and_keypoint";
  }
  return "unknown";
}

/// Stores foreground pixels as runs over a flattened binary mask.
struct EncodedMask {
  /// Gives the encoded image’s row count in pixels.
  uint32_t height = 0;
  /// Gives the number of pixels per encoded row.
  uint32_t width = 0;
  /// Counts foreground pixels independently of the number of runs.
  uint32_t area = 0;
  /// Pairs zero-based linear pixel offsets with consecutive foreground lengths.
  std::vector<std::pair<uint32_t, uint32_t>> runs;

  /// Sets new pixel dimensions and clears area and runs while keeping allocated capacity.
  void reset(uint32_t new_height, uint32_t new_width) {
    height = new_height;
    width = new_width;
    area = 0;
    runs.clear();
  }

  /// Appends a start and length without updating area and rejects growth beyond the run allowance.
  void append_run(uint32_t start, uint32_t length, std::size_t maximum_runs) {
    if (runs.size() == maximum_runs)
      throw std::invalid_argument("RF-DETR encoded masks exceed aggregate storage capacity");
    // Spare storage follows emitted runs, independently of the aggregate allowance.
    if (runs.size() == runs.capacity())
      runs.reserve(std::min(maximum_runs, std::max(std::size_t{1U}, runs.capacity() * 2U)));
    runs.emplace_back(start, length);
  }
};

/// Replaces an encoding from a linear pixel predicate, enforcing pixel and run limits.
template <typename ValueAt>
void encode_mask_values_into(const uint32_t height, const uint32_t width, EncodedMask& mask,
                             ValueAt&& value_at,
                             std::size_t maximum_runs = kMaximumPredictionMaskRuns) {
  mask.reset(height, width);
  if (width == 0U || height == 0U)
    return;
  const auto pixel_count =
      static_cast<uint32_t>(checked_prediction_extent(width, height, kMaximumEncodedMaskPixels));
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
  if (in_run) {
    mask.append_run(run_start, run_length, maximum_runs);
  }
}

/// Encodes least-significant-bit-first packed pixels into reusable storage under the supplied run
/// bound.
void encode_mask_from_packed_data_into(const std::uint8_t* data, std::uint32_t height,
                                       std::uint32_t width, EncodedMask& mask,
                                       std::size_t maximum_runs = kMaximumPredictionMaskRuns);
/// Returns an owned foreground-run encoding of the packed pixels for the given dimensions.
EncodedMask encode_mask_from_packed_data(const std::uint8_t* data, std::uint32_t height,
                                         std::uint32_t width);

/// Orders both pairs of corner coordinates without clipping them to image bounds.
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

/// Carries a joint location, findability probability and uncertainty in a common coordinate frame.
struct PredictedKeypoint final {
  /// Gives the joint’s horizontal position in the current prediction frame.
  float x = 0;
  /// Gives the joint’s vertical position in the current prediction frame.
  float y = 0;
  /// Reports the probability that the predicted joint can be found.
  float confidence = 0;
  /// Stores the log diagonals surrounding the lower off-diagonal of the precision Cholesky factor.
  std::array<float, 3> precision_cholesky{};
};

/// Decodes findability through sigmoid and preserves the predicted coordinates and precision
/// parameters.
[[nodiscard]] PredictedKeypoint decode_prediction_keypoint(const KeypointPrediction& packet);
/// Transforms coordinates and precision together, requiring positive finite scales and finite
/// offsets.
[[nodiscard]] PredictedKeypoint map_prediction_keypoint(PredictedKeypoint point, double scale_x,
                                                        double scale_y, double offset_x = 0,
                                                        double offset_y = 0);
/// Returns symmetric covariance components xx, xy and yy or NaNs for unusable precision data.
[[nodiscard]] std::array<float, 3> keypoint_covariance(const PredictedKeypoint& point);

/// Borrows contiguous joint coordinate pairs with optional padding between prediction rows.
struct KeypointPredictionView final {
  /// Specifies two consecutive float elements per joint, x followed by y.
  static constexpr std::ptrdiff_t joint_stride = 2;
  /// Points to the first candidate’s coordinates and must remain valid throughout evaluation.
  const float* data = nullptr;
  /// Gives the distance in floats between candidate rows, including trailing padding.
  std::ptrdiff_t prediction_stride = 0;
  /// Bounds the number of joint pairs available in each prediction row.
  std::size_t joint_capacity = 0;

  /// Rejects missing nonempty storage, undersized strides and candidate, joint or byte limits
  /// exceeded.
  void validate(std::size_t candidates, const char* invalid_extent) const {
    if (candidates > kMaximumPredictionCandidates || (candidates && !data) ||
        joint_capacity > mmltk::backend::data::catalog::kKeypointsPerClassCapacity ||
        prediction_stride < static_cast<std::ptrdiff_t>(joint_capacity) * joint_stride)
      throw std::invalid_argument(invalid_extent);
    if (candidates)
      static_cast<void>(checked_prediction_extent(candidates, prediction_stride,
                                                  kMaximumPredictionTensorBytes / sizeof(float)));
  }

  /// Reads one coordinate pair without bounds checks after the caller validates the view and
  /// indices.
  [[nodiscard]] std::array<float, joint_stride> xy(std::size_t prediction,
                                                   std::size_t joint) const noexcept {
    const auto* pair = data + prediction * prediction_stride + joint * joint_stride;
    return {pair[0], pair[1]};
  }
};

/// Computes scale-adjusted object keypoint similarity using annotated joints or expanded-box
/// distance when none are annotated.
[[nodiscard]] double keypoint_oks(const KeypointPredictionView&, std::size_t prediction,
                                  std::span<const mmltk::backend::data::PackedKeypoint> target,
                                  std::span<const double> sigmas,
                                  const std::array<float, 4>& target_box, double target_area,
                                  const std::array<double, 2>& source_scale);

/// Maps a zero-based compiled image slot to its positive one-based identity.
[[nodiscard]] constexpr std::int64_t compiled_image_id(std::uint32_t slot) noexcept {
  return std::int64_t{slot} + 1;
}

/// Recovers the unsigned compiled slot or rejects IDs outside the one-based slot domain.
[[nodiscard]] constexpr std::uint32_t compiled_image_slot(std::int64_t image_id) {
  if (image_id <= 0 || !std::in_range<std::uint32_t>(image_id - 1))
    throw std::out_of_range("invalid compiled image ID");
  return static_cast<std::uint32_t>(image_id - 1);
}

/// Converts a compiled slot to a positive signed evaluation ID and throws with the supplied context
/// on overflow.
[[nodiscard]] constexpr int evaluation_image_id(std::int64_t slot, const char* error) {
  if (slot < 0 || slot >= std::numeric_limits<int>::max())
    throw std::out_of_range(error);
  return static_cast<int>(compiled_image_id(static_cast<std::uint32_t>(slot)));
}

/// Owns one scored detection and its optional segmentation or joint payload.
struct Prediction {
  /// Associates this detection with the image identity used in evaluation.
  int image_id = 0;
  /// Identifies the category in the accompanying class-reference domain.
  int class_reference = 0;
  /// Specifies how to interpret the category value, defaulting to foreground references.
  mmltk::backend::data::catalog::ClassReferenceDomain class_domain =
      mmltk::backend::data::catalog::ClassReferenceDomain::Foreground;
  /// Records the detection confidence used to rank predictions.
  float score = 0.0f;
  /// Stores opposing box corners in image pixel coordinates.
  std::array<float, 4> bbox_xyxy{};
  /// Owns foreground runs when this prediction contains a mask.
  EncodedMask mask{};
  /// Distinguishes an absent mask from an encoded empty foreground.
  bool has_mask = false;
  /// Holds decoded joint locations and uncertainties in class schema order.
  std::vector<PredictedKeypoint> keypoints{};
  /// Carries optional ground-truth visibility codes in joint order for annotated previews.
  std::vector<mmltk::backend::data::catalog::KeypointVisibility> keypoint_visibility{};
};

/// Borrows strided host scores, labels and corners for one image during matching.
struct BBoxPredictionView {
  /// Must equal the evaluation ID derived from the supplied dataset slot.
  int image_id = 0;
  /// Points to confidence values in original candidate order.
  const float* scores = nullptr;
  /// Points to zero-based category indices, with out-of-catalog labels skipped by matching.
  const std::int64_t* labels_zero_based = nullptr;
  /// Points to four consecutive pixel corner coordinates per prediction.
  const float* boxes_xyxy = nullptr;
  /// Counts candidate rows available across all three borrowed arrays.
  size_t count = 0;
  /// Gives the positive element spacing between adjacent confidence values.
  std::ptrdiff_t score_stride = 1;
  /// Gives the positive int64 spacing between adjacent category references.
  std::ptrdiff_t label_stride = 1;
  /// Gives the row spacing in floats, at least four for a complete box.
  std::ptrdiff_t box_stride = 4;
};

/// Borrows one packed foreground plane per candidate for host-side overlap evaluation.
struct PackedMaskPredictionView {
  /// Points to the first mask byte and must cover all candidates until matching finishes.
  const std::uint8_t* data = nullptr;
  /// Separates mask starts by a positive byte stride large enough for a complete plane.
  std::ptrdiff_t prediction_stride = 0;
  /// Specifies the packed height in pixels, which must match compiled mask geometry.
  std::uint32_t height = 0;
  /// Specifies the packed width in pixels, which must match compiled mask geometry.
  std::uint32_t width = 0;
};

/// Summarizes discrepancies between two backends’ highest-ranked predictions on paired images.
struct AlignmentStats {
  /// Counts images where both backends provided a leading prediction.
  size_t images_compared = 0;
  /// Averages the absolute difference in leading confidence over compared images.
  double top1_score_abs_diff_mean = 0.0;
  /// Records the greatest absolute confidence discrepancy among paired predictions.
  double top1_score_abs_diff_max = 0.0;
  /// Averages each image’s largest absolute box coordinate difference in pixels.
  double top1_box_abs_diff_px_mean = 0.0;
  /// Records the largest single-coordinate discrepancy in pixels across all compared images.
  double top1_box_abs_diff_px_max = 0.0;
  /// Reserved for mean top-mask pixel disagreement and left at zero by the score and box
  /// comparison.
  double top1_mask_xor_pixels_mean = 0.0;
  /// Reserved for the largest top-mask pixel disagreement and left at zero by the score and box
  /// comparison.
  double top1_mask_xor_pixels_max = 0.0;
};
}  // namespace mmltk::backend::models::rfdetr
