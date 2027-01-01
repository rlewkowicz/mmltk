#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <limits>
#include <meta>
#include <span>
#include <string_view>
#include "backend/data/catalog/class_catalog.h"
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"

namespace mmltk::backend::models::rfdetr {
/// Default per-image and per-category evaluation cap, independent of model ranking.
inline constexpr std::size_t kDefaultEvaluationMaxDets = 500U;

/// Resolve a zero request to the default evaluation cap and preserve explicit limits.
[[nodiscard]] constexpr std::size_t resolve_evaluation_max_dets(std::size_t requested) noexcept {
  return requested == 0 ? kDefaultEvaluationMaxDets : requested;
}

/// Maximum distinct images retained from a validation pass.
inline constexpr std::size_t kValidationSampleCapacity = 6U;

/// Selects the geometry and similarity function used for matching.
enum class EvaluationMetricKind : std::uint8_t {
  /// Match continuous boxes by intersection over union.
  Box,
  /// Match declared binary masks by overlap. Empty masks remain valid inputs.
  Mask,
  /// Match annotated joints by object keypoint similarity using class-specific sigmas.
  Keypoint
};

/// COCO source-area bands. Adjacent bands share their endpoints.
enum class EvaluationArea : std::uint8_t {
  /// Include the full supported source-area range.
  All,
  /// Up to 32 squared source pixels. Keypoint metrics omit this band.
  Small,
  /// Between 32 squared and 96 squared source pixels, inclusive.
  Medium,
  /// From 96 squared source pixels to the supported upper bound.
  Large
};
MMLTK_REFLECT_ENUM(EvaluationMetricKind)
MMLTK_REFLECT_ENUM(EvaluationArea)

/// Numerical evaluation axes shared between native matching and generated clients.
struct EvaluationAxes final {
  /// Catalog key identifying the convention used for these axes.
  std::string_view key;
  /// Similarity thresholds for box and mask IoU or joint OKS.
  std::array<double, 10> iou;
  /// Recall grid at which interpolated precision is sampled.
  std::array<double, 101> recall{};
  /// Confidence thresholds used to select the macro F1 operating point.
  std::array<double, 101> confidence{};
};
MMLTK_REFLECT_FIELDS(EvaluationAxes)

/// Shared COCO thresholds and hundredth-step grids for recall and confidence.
inline constexpr EvaluationAxes kEvaluationAxes = [] {
  EvaluationAxes axes{.key = "coco",
                      .iou = {0.50, 0.55, 0.60, 0.65, 0.70, 0.75, 0.80, 0.85, 0.90, 0.95}};
  for (std::size_t index = 0; index < axes.recall.size(); ++index)
    axes.recall[index] = static_cast<double>(index) * 0.01;
  axes.confidence = axes.recall;
  return axes;
}();

/// Borrow the similarity axis directly from the canonical evaluation grid.
inline constexpr auto& kEvaluationIouThresholds = kEvaluationAxes.iou;
/// Number of similarity thresholds per summary and detailed curve.
inline constexpr std::size_t kEvaluationIouCount = kEvaluationAxes.iou.size();
/// Sample count on the interpolated precision-recall axis.
inline constexpr std::size_t kEvaluationRecallCount = kEvaluationAxes.recall.size();
/// Number of candidate operating points used in the F1 sweep.
inline constexpr std::size_t kEvaluationConfidenceCount = kEvaluationAxes.confidence.size();
/// Area bands including the aggregate, derived from the reflected area vocabulary.
inline constexpr std::size_t kEvaluationAreaCount =
    std::meta::enumerators_of(^^EvaluationArea).size();

/// Publishes the evaluation grids to clients through the reflected catalog.
struct EvaluationAxisCatalog final {
  /// Numerical axis record projected into client bindings.
  using row_type = EvaluationAxes;
  /// Stable catalog identity shared by native and generated clients.
  static constexpr std::string_view identity = "rfdetr.evaluation-axes";
  /// Published numerical conventions, each keyed by its axis record.
  static constexpr std::span<const row_type> rows{&kEvaluationAxes, 1U};

  /// Return the borrowed lookup key for one evaluation grid.
  static constexpr std::string_view row_key(const row_type& row) noexcept { return row.key; }

  /// Check ordered unit-interval grids, dense area indices and fixed threshold landmarks.
  static consteval bool valid() noexcept {
    const auto ordered = [](const auto& values) {
      for (std::size_t index = 0U; index < values.size(); ++index)
        if (!(values[index] >= 0.0 && values[index] <= 1.0) ||
            (index != 0U && !(values[index] > values[index - 1U])))
          return false;
      return true;
    };
    std::size_t ordinal = 0U;
    for (const auto enumerator : std::meta::enumerators_of(^^EvaluationArea)) {
      if (static_cast<std::size_t>(std::meta::extract<EvaluationArea>(enumerator)) != ordinal++)
        return false;
    }
    return ordered(kEvaluationAxes.iou) && ordered(kEvaluationAxes.recall) &&
           ordered(kEvaluationAxes.confidence) && kEvaluationIouCount == 10U &&
           kEvaluationIouCount <= std::numeric_limits<std::uint16_t>::digits &&
           kEvaluationAxes.iou.front() == 0.50 && kEvaluationAxes.iou[5] == 0.75 &&
           kEvaluationAxes.iou.back() == 0.95 && kEvaluationRecallCount == 101U &&
           kEvaluationConfidenceCount == kEvaluationRecallCount &&
           kEvaluationAxes.recall.front() == 0.0 && kEvaluationAxes.recall.back() == 1.0 &&
           kEvaluationAxes.confidence == kEvaluationAxes.recall && kEvaluationAreaCount == 4U;
  }
};

static_assert(EvaluationAxisCatalog::valid());

/// Maximum detailed rows returned in a single native response.
inline constexpr std::size_t kEvaluationDetailPageSize = 4U;

/// Precision, recall and F1 at a common confidence threshold and similarity of 0.50.
struct ConfidenceMetrics final {
  /// Compare all three scores without a numerical tolerance.
  bool operator==(const ConfidenceMetrics&) const = default;
  /// Fraction of counted detections that match eligible targets.
  double precision = 0.0;
  /// Fraction of eligible targets matched at this threshold.
  double recall = 0.0;
  /// Harmonic mean per class, macro-averaged independently of precision and recall.
  double f1 = 0.0;
};
MMLTK_REFLECT_FIELDS(ConfidenceMetrics)

/// Compact measurements retained in training snapshots. Detailed curves stay in validation.
struct MetricSummary final {
  /// Compare all scores, availability, detection limits and the selected confidence threshold.
  bool operator==(const MetricSummary&) const = default;
  /// Average precision over the similarity grid and all supported object sizes.
  double ap = 0.0;
  /// Interpolated average precision at similarity 0.50.
  double ap50 = 0.0;
  /// Interpolated average precision at similarity 0.75.
  double ap75 = 0.0;
  /// False when no eligible ground truth exists. Interpret zero measurements only when available.
  bool available = false;
  /// Average recall for each recorded detection limit.
  std::array<std::optional<double>, 3> average_recall{};
  /// Per-image and category caps of one, the smaller of ten and the maximum, and the maximum.
  /// Keypoints use twenty for all three entries.
  std::array<std::uint32_t, 3> detection_limits{};
  /// Small, medium and large average precision with unsupported or empty bands omitted.
  std::array<std::optional<double>, kEvaluationAreaCount - 1U> area_ap{};
  /// Size-specific average recall at the largest recorded detection limit.
  std::array<std::optional<double>, kEvaluationAreaCount - 1U> area_ar{};
  /// Class means evaluated at the selected threshold across classes with ground truth.
  ConfidenceMetrics confidence{};
  /// First ascending confidence threshold attaining maximum macro F1.
  double confidence_threshold = 0.0;
};
MMLTK_REFLECT_FIELDS(MetricSummary)

/// Task measurements and the physical model budget used to produce detections.
struct EvalSummary final {
  /// Compare the model budget and each task summary, including optional metric presence.
  bool operator==(const EvalSummary&) const = default;
  /// Box measurements common to all evaluated tasks.
  MetricSummary bbox;
  /// Mask measurements when the requested pass includes segmentation.
  std::optional<MetricSummary> mask;
  /// OKS measurements when the requested pass includes keypoints.
  std::optional<MetricSummary> keypoint;
  /// Model selection budget before evaluation applies its own per-category caps.
  std::uint32_t model_detection_budget = 0U;
};
MMLTK_REFLECT_FIELDS(EvalSummary)

/// One validation curve row for a metric, source-area band and optional foreground class.
struct EvaluationMetricDetail final {
  /// Selects the interpretation of the similarity axis.
  EvaluationMetricKind kind = EvaluationMetricKind::Box;
  /// Source-area band applied to targets and unmatched detections.
  EvaluationArea area = EvaluationArea::All;
  /// Dense foreground index. An absent value denotes the class aggregate.
  std::optional<std::uint32_t> category;
  /// Catalog name associated with the requested foreground index when supplied.
  std::optional<mmltk::backend::data::catalog::ClassName> category_name;
  /// Whether this row has eligible ground truth for the selected band.
  bool available = false;
  /// Eligible target count after crowd and area exclusions.
  std::uint64_t ground_truth_count = 0U;
  /// Detection cap corresponding to each outer recall row.
  std::array<std::uint32_t, 3> detection_limits{};
  /// Interpolated average precision indexed by similarity threshold.
  std::array<double, kEvaluationIouCount> average_precision{};
  /// Recall indexed first by detection cap and then by similarity threshold.
  std::array<std::array<double, kEvaluationIouCount>, 3> average_recall{};
  /// Precision sampled on the catalog recall grid at each similarity threshold.
  MMLTK_CATALOG(EvaluationAxisCatalog)
  std::array<std::array<double, kEvaluationRecallCount>, kEvaluationIouCount> precision_curve{};
  /// Class or aggregate measurements at the common confidence threshold.
  ConfidenceMetrics confidence{};
  /// Operating point chosen by macro F1 across all supported sizes.
  double confidence_threshold = 0.0;
};
MMLTK_REFLECT_FIELDS(EvaluationMetricDetail)

/// Request a bounded slice of one retained validation result.
struct EvaluationDetailQuery final {
  /// Identity of the result whose detail rows the caller expects.
  std::uint64_t generation = 0U;
  /// Zero-based position of the first requested detail row.
  std::uint32_t offset = 0U;
  /// Requested row count between one and the native page limit.
  MMLTK_MINIMUM(std::uint32_t, 1U)
  MMLTK_MAXIMUM(std::uint32_t, kEvaluationDetailPageSize)
  std::uint32_t count = kEvaluationDetailPageSize;
};
MMLTK_REFLECT_FIELDS(EvaluationDetailQuery)

/// Bounded rows from one validation generation with its full detail count.
struct EvaluationDetailPage final {
  /// Result identity used to avoid mixing pages from separate validations.
  std::uint64_t generation = 0U;
  /// Number of detail rows before pagination.
  std::uint32_t total = 0U;
  /// Position of the first returned row in the complete result.
  std::uint32_t offset = 0U;
  /// Metric details for this page in retained evaluation order.
  MMLTK_MAX_ITEMS(kEvaluationDetailPageSize) std::vector<EvaluationMetricDetail> rows;
};
MMLTK_REFLECT_FIELDS(EvaluationDetailPage)
}  // namespace mmltk::backend::models::rfdetr
