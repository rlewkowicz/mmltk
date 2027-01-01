#include "evaluator.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiled/compiled_format.h"
#include "common/concurrency/worker_pool.h"
#include "common/math/checked_arithmetic.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <bit>
#include <cstring>
#include <limits>
#include <numeric>
#include <map>
#include <stdexcept>
#include <type_traits>
#include <unordered_map>
#include <utility>
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::models::rfdetr {
EvaluationMetricSet resolve_evaluation_metric_set(
    const mmltk::backend::data::CompiledDataset& source, bool request_masks,
    bool request_keypoints) {
  if (request_keypoints) {
    if (!source.class_catalog()->has_keypoints())
      throw std::invalid_argument("keypoint evaluation requires an admitted dataset schema");
    return EvaluationMetricSet::BBoxAndKeypoint;
  }
  const bool masks =
      request_masks && std::ranges::all_of(source.eligible_slots(), [&](auto slot) {
        return std::ranges::all_of(source.annotations(slot).labels,
                                   [](const auto& annotation) { return annotation.has_mask(); });
      });
  return masks ? EvaluationMetricSet::BBoxAndMask : EvaluationMetricSet::BBox;
}

/// Uses the public compact record representation for category reduction and ordered merging.
using CompactImageMatchRecord = EvaluationDatasetOwner::MatchRecord;
/// Names the independently computed matches for one staged image.
using ImageEvaluationMatches = EvaluationDatasetOwner::ImageMatches;

/// Owns dense COCO ground truth and compact per-category predictions for one metric set.
class CocoDataset {
public:
  /// Selects the evaluation domains before loading ground-truth storage.
  explicit inline CocoDataset(EvaluationMetricSet metric_set) : metric_set_(metric_set) {}

  /// Copies annotations and merged records while rebuilding reduction scratch and omitting retained
  /// details.
  CocoDataset(const CocoDataset& other);
  /// Builds a replacement dataset snapshot before releasing the current contents.
  CocoDataset& operator=(const CocoDataset& other);
  /// Transfers annotation and reduction storage without copying individual records.
  CocoDataset(CocoDataset&&) noexcept = default;
  /// Replaces the dataset by taking ownership of another instance’s storage.
  CocoDataset& operator=(CocoDataset&&) noexcept = default;
  /// Builds dense image-category ranges from eligible compiled slots and validates the requested
  /// annotation data.
  static CocoDataset load_from_source(const mmltk::backend::data::CompiledDataset& source,
                                      EvaluationMetricSet metric_set);

  /// Counts images still admitted after any prefix restriction.
  inline size_t num_images() const { return image_ids_.size(); }

  /// Reports the complete catalog size including categories without eligible targets.
  inline size_t num_categories() const { return catalog_->size(); }

  /// Borrows the retained shared class schema used to interpret compact category indices.
  inline const std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog>& class_catalog()
      const {
    return catalog_;
  }

  /// Borrows positive compiled image IDs in the evaluator’s current order.
  inline const std::vector<int>& image_ids() const { return image_ids_; }

  /// Reports which overlap domains were selected for this dataset.
  inline EvaluationMetricSet metric_set() const { return metric_set_; }

  /// Counts stored ground-truth boxes across all current image-category ranges.
  inline size_t ground_truth_count() const { return ground_truth_boxes_.size(); }

  /// Reports the number of merged box records retained after selection.
  inline size_t prediction_count() const { return prediction_count_; }

  /// Counts shared ground-truth mask run pairs or returns zero without mask storage.
  inline size_t mask_rle_pair_count() const {
    return ground_truth_mask_runs_ ? ground_truth_mask_runs_->size() : 0U;
  }

  /// Truncates images, annotation payloads and existing matches to a prefix and recomputes
  /// denominators.
  void limit_images(size_t limit);
  /// Checks whether a positive image identity remains in the evaluator’s index.
  bool has_image(int image_id) const;
  /// Validates borrowed predictions against the compiled image and metric mode and returns
  /// independent compact records.
  [[nodiscard]] ImageEvaluationMatches match_staged_predictions(
      std::int64_t dataset_index, const BBoxPredictionView& bbox,
      const std::optional<PackedMaskPredictionView>& mask, size_t max_dets_per_image,
      std::span<const EncodedMask> encoded_masks = {},
      std::optional<KeypointPredictionView> keypoints = {}) const;
  /// Preflights the entire ordered batch and reserves space before committing records and counts.
  void merge_receipt(std::span<const ImageEvaluationMatches> receipt);
  /// Resets match collections, details and the detection cap while preserving the loaded
  /// annotations.
  void clear_predictions();
  /// Reduces compact matches at the admitted detection cap with optional detailed grids and
  /// parallel workers.
  EvalSummary evaluate(size_t max_dets_per_image, EvaluationDetailRetention retention,
                       mmltk::common::concurrency::WorkerPool* worker_pool = nullptr) const;

  /// Transfers retained per-metric rows out and leaves the dataset’s detail list empty.
  std::vector<EvaluationMetricDetail> take_details() { return std::exchange(details_, {}); }

private:
  /// Describes the contiguous ground-truth interval for a single image and category.
  struct GroundTruthSpan {
    /// Indexes the first annotation in the shared dense arrays.
    std::uint32_t offset = 0;
    /// Counts annotation rows belonging to this image-category pair.
    std::uint32_t count = 0;
  };

  /// Locates one target’s compressed foreground in the shared mask payload.
  struct GroundTruthMask {
    /// Indexes the first foreground run for this target.
    std::uint32_t run_offset = 0;
    /// Gives the number of consecutive run pairs representing this mask.
    std::uint32_t run_count = 0;
    /// Stores the foreground pixel count used to compute union area.
    std::uint32_t area = 0;
  };

  /// Accumulates the summary for a category and area range independently of detailed grid
  /// retention.
  struct AreaReduction {
    /// Marks an area slice with ground truth available for reduction.
    bool available = false;
    /// Reports the nonignored target denominator for this category and area.
    std::uint64_t ground_truth_count = 0U;
    /// Accumulates precision summaries across overlap thresholds for the area.
    decltype(EvaluationMetricDetail::average_precision) average_precision{};
    /// Accumulates recall summaries for the configured detection caps.
    decltype(EvaluationMetricDetail::average_recall) average_recall{};
    /// Borrows the optional output row receiving the larger precision-recall grid.
    EvaluationMetricDetail* detail = nullptr;
  };

  /// Reuses per-category working arrays for area and confidence reductions.
  struct CategoryReductionScratch {
    /// Separates summary state for each overlapping COCO area range.
    std::array<AreaReduction, kEvaluationAreaCount> areas{};
    /// Stores precision, recall and F1 at each confidence threshold.
    std::array<ConfidenceMetrics, kEvaluationConfidenceCount> confidence{};
    /// Tracks detection positions that reach the sampled recall levels.
    std::array<size_t, kEvaluationRecallCount> recall_indices{};
    /// Reuses space for the monotone precision envelope over ranked detections.
    std::vector<double> precisions;
  };

  /// Groups reusable category buffers for a single metric domain.
  struct MetricScratch {
    /// Indexes independent reduction work by dense category ordinal.
    std::vector<CategoryReductionScratch> categories;

    /// Resizes category state and clears prior area and confidence summaries.
    inline void reset(size_t category_count) {
      categories.resize(category_count);
      for (CategoryReductionScratch& category : categories) {
        category.areas = {};
        category.confidence = {};
      }
    }
  };

  /// Flattens an image ordinal and catalog index in image-major order.
  [[nodiscard]] inline size_t ground_truth_span_index(size_t image_index,
                                                      size_t category_index) const {
    return image_index * catalog_->size() + category_index;
  }

  /// Recounts noncrowd targets by category and area, handling pose eligibility separately.
  void rebuild_ground_truth_totals();
  /// Clears category match vectors and provisions mask storage only for segmentation evaluation.
  void reset_match_storage();
  /// Fixes the annotation payload and reduction domains for the dataset lifetime.
  EvaluationMetricSet metric_set_;
  /// Maps evaluator order to positive identities from the compiled image slots.
  std::vector<int> image_ids_;
  /// Keeps category interpretation and per-class joint schemas alive across dataset copies.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> catalog_;
  /// Indexes the dense annotation payload by image and catalog category.
  std::vector<GroundTruthSpan> ground_truth_spans_;
  /// Stores ground-truth corners in the compiled image coordinate frame.
  std::vector<std::array<float, 4>> ground_truth_boxes_;
  /// Associates dense annotation rows with catalog slots.
  std::vector<std::uint16_t> ground_truth_categories_;
  /// Preserves original annotation order for deterministic overlap tie resolution.
  std::vector<std::uint32_t> ground_truth_ordinals_;
  /// Converts predicted areas from compiled pixels to source pixel area per image.
  std::vector<double> image_area_scale_;
  /// Scales horizontal and vertical pose errors back to source dimensions.
  std::vector<std::array<double, 2>> image_source_scale_;
  /// Holds per-annotation target joints for keypoint similarity evaluation.
  std::vector<std::vector<mmltk::backend::data::PackedKeypoint>> ground_truth_joints_;
  /// Counts annotated noncrowd pose targets by category and eligible area range.
  std::vector<std::array<size_t, kEvaluationAreaCount>> keypoint_ground_truth_totals_;
  /// Stores source-area values for assigning targets to COCO size ranges.
  std::vector<double> ground_truth_areas_;
  /// Keeps annotation flags with crowd status controlling overlap ignore behavior.
  std::vector<std::uint8_t> ground_truth_flags_;
  /// Holds noncrowd box and mask denominators by category and area range.
  std::vector<std::array<size_t, kEvaluationAreaCount>> area_ground_truth_totals_;
  /// Maps each annotation to its run interval when segmentation evaluation is active.
  std::optional<std::vector<GroundTruthMask>> ground_truth_masks_;
  /// Owns the shared run pairs referenced by ground-truth mask descriptors.
  std::optional<std::vector<std::pair<std::uint32_t, std::uint32_t>>> ground_truth_mask_runs_;
  /// Fixes the row count required of staged prediction masks.
  std::uint32_t ground_truth_mask_height_ = 0;
  /// Fixes the column count required of staged prediction masks.
  std::uint32_t ground_truth_mask_width_ = 0;
  /// Lists categories contributing ground truth to the all-area summary.
  std::vector<size_t> ground_truth_nonempty_categories_;
  /// Resolves positive image identities to current dense evaluator ordinals.
  std::unordered_map<int, size_t> image_id_to_index_;
  /// Groups retained box outcomes by category for confidence-ordered reduction.
  mutable std::vector<std::vector<CompactImageMatchRecord>> bbox_matches_by_category_;
  /// Holds category-indexed segmentation outcomes only in the mask metric mode.
  mutable std::optional<std::vector<std::vector<CompactImageMatchRecord>>>
      mask_matches_by_category_;
  /// Tracks the number of accepted box predictions across merged receipts.
  size_t prediction_count_ = 0;
  /// Remembers the per-category detection limit that all merged batches and reductions must share.
  std::optional<size_t> matched_max_dets_per_image_;
  /// Reuses box precision and recall buffers between evaluations.
  mutable MetricScratch bbox_metric_scratch_;
  /// Reuses pose-specific category reduction storage for the fixed keypoint cap.
  mutable MetricScratch keypoint_metric_scratch_;
  /// Stores compact object keypoint similarity outcomes by category.
  mutable std::vector<std::vector<CompactImageMatchRecord>> keypoint_matches_by_category_;
  /// Allocates independent mask reduction buffers only for datasets evaluated with segmentation.
  mutable std::optional<MetricScratch> mask_metric_scratch_;
  /// Owns optional per-category metric rows until retrieval or the next evaluation.
  mutable std::vector<EvaluationMetricDetail> details_;
};
}  // namespace mmltk::backend::models::rfdetr

namespace mmltk::backend::models::rfdetr {
void encode_mask_from_packed_data_into(const std::uint8_t* data, const uint32_t height,
                                       const uint32_t width, EncodedMask& mask,
                                       std::size_t maximum_runs) {
  mmltk::common::logging::ScopedNvtxRange nvtx_encode_mask_from_packed_data_into{
    "encode_mask_from_packed_data_into", mmltk::common::logging::nvtx_color_blue};
  mmltk::common::logging::ScopedProfile profile_rfdetr_native_eval_encode_mask_packed_reuse{
    "rfdetr.native.eval.encode_mask_packed_reuse"};
  mask.reset(height, width);
  if (width == 0U || height == 0U)
    return;
  const auto pixels = checked_prediction_extent(width, height, kMaximumEncodedMaskPixels);
  maximum_runs = std::min(maximum_runs, kMaximumPredictionMaskRuns);
  std::size_t run_start = 0U, run_length = 0U;
  for (std::size_t base = 0U; base < pixels; base += 64U) {
    const auto valid = std::min(std::size_t{64U}, pixels - base);
    std::uint64_t word = 0U;
    std::memcpy(&word, data + base / 8U, (valid + 7U) / 8U);
    if constexpr (std::endian::native == std::endian::big)
      word = std::byteswap(word);
    std::size_t offset = 0U;
    while (offset < valid) {
      const bool foreground = (word & 1U) != 0U;
      const auto length = std::min(
          valid - offset,
          static_cast<std::size_t>(foreground ? std::countr_one(word) : std::countr_zero(word)));
      if (foreground) {
        if (run_length == 0U)
          run_start = base + offset;
        run_length += length;
        // Count only visited runs: a failed append must expose the scalar oracle's area.
        mask.area += static_cast<std::uint32_t>(length);
      } else if (run_length != 0U) {
        mask.append_run(static_cast<std::uint32_t>(run_start),
                        static_cast<std::uint32_t>(run_length), maximum_runs);
        run_length = 0U;
      }
      offset += length;
      if (length < 64U)
        word >>= length;
    }
  }
  if (run_length != 0U)
    mask.append_run(static_cast<std::uint32_t>(run_start), static_cast<std::uint32_t>(run_length),
                    maximum_runs);
}

EncodedMask encode_mask_from_packed_data(const std::uint8_t* data, const uint32_t height,
                                         const uint32_t width) {
  EncodedMask mask;
  encode_mask_from_packed_data_into(data, height, width, mask);
  return mask;
}

namespace {
/// Uses the common overlap threshold axis for compact match bit positions.
constexpr auto kIouThresholds = kEvaluationIouThresholds;

/// Computes nonnegative pixel area from opposing box corners.
double evaluation_box_area(const std::array<float, 4>& box) {
  return std::max(0.0, static_cast<double>(box[2]) - box[0]) *
         std::max(0.0, static_cast<double>(box[3]) - box[1]);
}

/// Divides intersecting box area by union and returns zero for a nonpositive union.
double bbox_iou(const std::array<float, 4>& lhs, const std::array<float, 4>& rhs, bool crowd) {
  const double left = std::max(lhs[0], rhs[0]), top = std::max(lhs[1], rhs[1]);
  const double right = std::min(lhs[2], rhs[2]), bottom = std::min(lhs[3], rhs[3]);
  const double intersect = std::max(0.0, right - left) * std::max(0.0, bottom - top);
  const double union_area = crowd ? evaluation_box_area(lhs)
                                  : evaluation_box_area(lhs) + evaluation_box_area(rhs) - intersect;
  return union_area <= 0.0 ? 0.0 : intersect / union_area;
}

/// Counts common foreground pixels by scanning two sorted run sequences.
uint32_t intersection_area_runs(
    const std::span<const std::pair<std::uint32_t, std::uint32_t>> lhs_runs,
    const std::span<const std::pair<std::uint32_t, std::uint32_t>> rhs_runs) {
  size_t left_index = 0;
  size_t right_index = 0;
  uint32_t total = 0;
  while (left_index < lhs_runs.size() && right_index < rhs_runs.size()) {
    const auto [left_start, left_len] = lhs_runs[left_index];
    const auto [right_start, right_len] = rhs_runs[right_index];
    const uint32_t left_end = left_start + left_len;
    const uint32_t right_end = right_start + right_len;
    const uint32_t overlap_start = std::max(left_start, right_start);
    const uint32_t overlap_end = std::min(left_end, right_end);
    if (overlap_end > overlap_start) {
      total += overlap_end - overlap_start;
    }
    if (left_end <= right_end) {
      ++left_index;
    } else {
      ++right_index;
    }
  }
  return total;
}

/// Computes intersection with a prediction mask and a borrowed range of target runs.
uint32_t intersection_area(
    const EncodedMask& lhs,
    const std::span<const std::pair<std::uint32_t, std::uint32_t>> rhs_runs) {
  mmltk::common::logging::ScopedNvtxRange nvtx_intersection_area_dense_ground_truth{
    "intersection_area_dense_ground_truth", mmltk::common::logging::nvtx_color_yellow};
  mmltk::common::logging::ScopedProfile
      profile_rfdetr_native_eval_intersection_area_dense_ground_truth{
        "rfdetr.native.eval.intersection_area_dense_ground_truth"};
  return intersection_area_runs(std::span{lhs.runs}, rhs_runs);
}

/// Marks every overlap threshold available before a target receives matches.
constexpr std::uint16_t kAllThresholdBits =
    static_cast<std::uint16_t>((std::uint16_t{1} << std::size(kIouThresholds)) - 1U);

/// Pairs one eligible target with a prediction’s overlap and deterministic tie key.
struct MatchCandidate {
  /// Stores the overlap or pose similarity of this candidate pair.
  double iou = 0.0;
  /// Locates the target within the category’s image-local annotation range.
  std::uint32_t ground_truth_index = 0;
  /// Breaks equal overlaps in favor of the later original annotation.
  std::uint32_t ground_truth_ordinal = 0;
  /// Marks thresholds passed by this pair before accounting for previous matches.
  std::uint16_t eligible_threshold_bits = 0;
};

/// Reuses per-thread temporary storage while matching one image at a time.
struct ImageMatchingScratch {
  /// Buckets candidate row indices by valid category for independent score ordering.
  std::vector<std::vector<std::uint32_t>> predictions_by_category;
  /// Tracks which thresholds remain available for each target in each area range.
  std::vector<std::array<std::uint16_t, kEvaluationAreaCount>> unmatched_threshold_bits;
  /// Holds eligible overlaps for the current prediction in matching priority order.
  std::vector<MatchCandidate> candidates;
  /// Keeps ordered box corners addressable by original prediction index.
  std::vector<std::array<float, 4>> staged_boxes;
  /// Reuses foreground encodings for masks decoded from packed prediction bytes.
  std::vector<EncodedMask> staged_masks;
};

/// Returns calling-thread scratch resized for the current category count.
ImageMatchingScratch& image_matching_scratch(const size_t category_count) {
  thread_local ImageMatchingScratch scratch;
  scratch.predictions_by_category.resize(category_count);
  return scratch;
}

/// Encodes every threshold met by an overlap value into a compact bit mask.
std::uint16_t eligible_threshold_bits(const double iou) {
  std::uint16_t bits = 0;
  for (size_t threshold_index = 0; threshold_index < std::size(kIouThresholds); ++threshold_index) {
    if (iou >= kIouThresholds[threshold_index]) {
      bits |= static_cast<std::uint16_t>(std::uint16_t{1} << threshold_index);
    }
  }
  return bits;
}

/// Skips unknown classes, sorts scores with NaNs last and limits each category independently.
size_t group_staged_predictions_by_category(const BBoxPredictionView& predictions,
                                            const size_t category_count,
                                            const size_t max_dets_per_image,
                                            ImageMatchingScratch& scratch) {
  for (auto& category_predictions : scratch.predictions_by_category) {
    category_predictions.clear();
  }
  size_t selected_count = 0;
  for (size_t prediction_index = 0; prediction_index < predictions.count; ++prediction_index) {
    const std::ptrdiff_t offset = static_cast<std::ptrdiff_t>(prediction_index);
    const std::int64_t label = predictions.labels_zero_based[offset * predictions.label_stride];
    if (label < 0 || label >= static_cast<std::int64_t>(category_count)) {
      continue;
    }
    auto& category_predictions = scratch.predictions_by_category[static_cast<size_t>(label)];
    category_predictions.push_back(static_cast<std::uint32_t>(prediction_index));
  }
  const auto score_order = [&predictions](const std::uint32_t lhs_index,
                                          const std::uint32_t rhs_index) {
    const float lhs_score =
        predictions.scores[static_cast<std::ptrdiff_t>(lhs_index) * predictions.score_stride];
    const float rhs_score =
        predictions.scores[static_cast<std::ptrdiff_t>(rhs_index) * predictions.score_stride];
    if (std::isnan(lhs_score) != std::isnan(rhs_score))
      return !std::isnan(lhs_score);
    return lhs_score > rhs_score ||
           ((lhs_score == rhs_score || std::isnan(lhs_score)) && lhs_index < rhs_index);
  };
  for (auto& category_predictions : scratch.predictions_by_category) {
    if (category_predictions.size() > max_dets_per_image) {
      std::partial_sort(
          category_predictions.begin(),
          category_predictions.begin() + static_cast<std::ptrdiff_t>(max_dets_per_image),
          category_predictions.end(), score_order);
      category_predictions.resize(max_dets_per_image);
    } else {
      std::ranges::sort(category_predictions, score_order);
    }
    selected_count += category_predictions.size();
  }
  return selected_count;
}

/// Checks inclusive COCO area ranges, allowing membership in both adjacent ranges at a boundary.
bool evaluation_area_contains(const size_t area, const double value) {
  constexpr std::array<double, kEvaluationAreaCount> minimum{0.0, 0.0, 1024.0, 9216.0};
  constexpr std::array<double, kEvaluationAreaCount> maximum{1.0e10, 1024.0, 9216.0, 1.0e10};
  return value >= minimum[area] && value <= maximum[area];
}

/// Matches ranked predictions independently per threshold and area, preferring nonignored targets
/// and resolving ties by annotation order.
template <typename ScoreFn, typename IoUFn, typename GroundTruthAreaFn, typename PredictionAreaFn,
          typename CrowdFn>
void match_category_predictions(const std::vector<std::uint32_t>& prediction_indices,
                                const std::span<const std::uint32_t> ground_truth_ordinals,
                                const std::uint32_t image_ordinal,
                                const std::uint16_t category_index, ImageMatchingScratch& scratch,
                                std::vector<CompactImageMatchRecord>& output,
                                size_t& iou_candidate_count, ScoreFn&& score_fn, IoUFn&& iou_fn,
                                GroundTruthAreaFn&& ground_truth_area,
                                PredictionAreaFn&& prediction_area, CrowdFn&& crowd) {
  scratch.unmatched_threshold_bits.assign(
      ground_truth_ordinals.size(),
      {kAllThresholdBits, kAllThresholdBits, kAllThresholdBits, kAllThresholdBits});
  scratch.candidates.reserve(ground_truth_ordinals.size());
  std::uint32_t rank = 0;
  for (const std::uint32_t prediction_index : prediction_indices) {
    scratch.candidates.clear();
    for (size_t ground_truth_index = 0; ground_truth_index < ground_truth_ordinals.size();
         ++ground_truth_index) {
      ++iou_candidate_count;
      const double iou = iou_fn(prediction_index, ground_truth_index);
      if (!(iou >= kIouThresholds.front()))
        continue;
      scratch.candidates.push_back({iou, static_cast<std::uint32_t>(ground_truth_index),
                                    ground_truth_ordinals[ground_truth_index],
                                    eligible_threshold_bits(iou)});
    }
    // evaluateImg replaces a previous match on equal IoU, so the last GT
    // in stable annotation order wins within each ignore group.
    std::ranges::sort(scratch.candidates, [](const MatchCandidate& lhs, const MatchCandidate& rhs) {
      return lhs.iou > rhs.iou ||
             (lhs.iou == rhs.iou && lhs.ground_truth_ordinal > rhs.ground_truth_ordinal);
    });
    CompactImageMatchRecord record;
    record.score = score_fn(prediction_index);
    record.image_ordinal = image_ordinal;
    record.prediction_ordinal = prediction_index;
    record.category_index = category_index;
    record.category_rank = rank++;
    for (size_t area = 0; area < kEvaluationAreaCount; ++area) {
      std::uint16_t matched = 0;
      std::uint16_t ignored = 0;
      // Nonignored GT always takes precedence over ignored GT, even if
      // the latter has a larger IoU. Every area owns independent state.
      for (const bool ignore_group : {false, true}) {
        if (matched == kAllThresholdBits)
          break;
        for (const auto& candidate : scratch.candidates) {
          if (matched == kAllThresholdBits)
            break;
          const bool is_crowd = crowd(candidate.ground_truth_index);
          if ((is_crowd ||
               !evaluation_area_contains(area, ground_truth_area(candidate.ground_truth_index))) !=
              ignore_group)
            continue;
          auto& unmatched = scratch.unmatched_threshold_bits[candidate.ground_truth_index][area];
          const auto available =
              static_cast<std::uint16_t>(unmatched & candidate.eligible_threshold_bits & ~matched);
          matched |= available;
          if (!is_crowd)
            unmatched &= static_cast<std::uint16_t>(~available);
          if (ignore_group)
            ignored |= available;
        }
      }
      if (!evaluation_area_contains(area, prediction_area(prediction_index)))
        ignored |= static_cast<std::uint16_t>(kAllThresholdBits & ~matched);
      record.area_matched_bits[area] = matched;
      record.area_ignored_bits[area] = ignored;
    }
    output.push_back(record);
  }
}

/// Computes precision, recall and harmonic F1 with zero for empty denominators.
ConfidenceMetrics confidence_metrics(const size_t tp, const size_t count, const size_t gt) {
  ConfidenceMetrics result;
  result.precision = count == 0U ? 0.0 : static_cast<double>(tp) / static_cast<double>(count);
  result.recall = gt == 0U ? 0.0 : static_cast<double>(tp) / static_cast<double>(gt);
  const double denominator = result.precision + result.recall;
  result.f1 = denominator == 0.0 ? 0.0 : 2.0 * result.precision * result.recall / denominator;
  return result;
}

/// Reduces score-ordered category records into recall samples, precision envelopes and a single
/// confidence sweep.
template <typename CategoryScratch>
void reduce_category_matches(std::vector<CompactImageMatchRecord>& matches,
                             const std::array<size_t, kEvaluationAreaCount>& ground_truth_count,
                             const std::array<std::uint32_t, 3>& caps, CategoryScratch& scratch) {
  std::ranges::sort(matches,
                    [](const CompactImageMatchRecord& lhs, const CompactImageMatchRecord& rhs) {
                      if (std::isnan(lhs.score) != std::isnan(rhs.score))
                        return !std::isnan(lhs.score);
                      if (!std::isnan(lhs.score) && lhs.score != rhs.score)
                        return lhs.score > rhs.score;
                      if (lhs.image_ordinal != rhs.image_ordinal)
                        return lhs.image_ordinal < rhs.image_ordinal;
                      return lhs.prediction_ordinal < rhs.prediction_ordinal;
                    });
  scratch.precisions.reserve(matches.size());
  for (size_t area = 0; area < kEvaluationAreaCount; ++area) {
    auto& detail = scratch.areas[area];
    detail.ground_truth_count = ground_truth_count[area];
    detail.available = ground_truth_count[area] != 0U;
    if (!detail.available)
      continue;
    for (size_t threshold = 0; threshold < kIouThresholds.size(); ++threshold) {
      const auto bit = static_cast<std::uint16_t>(1U << threshold);
      scratch.precisions.clear();
      scratch.recall_indices.fill(matches.size());
      size_t next_recall = 0U;
      std::array<size_t, 3> true_positives{};
      for (const auto& match : matches) {
        if ((match.area_ignored_bits[area] & bit) != 0U)
          continue;
        const bool tp = (match.area_matched_bits[area] & bit) != 0U;
        for (size_t cap = 0; cap < caps.size(); ++cap)
          if (match.category_rank < caps[cap])
            true_positives[cap] += tp ? 1U : 0U;
        if (match.category_rank >= caps.back())
          continue;
        scratch.precisions.push_back(static_cast<double>(true_positives.back()) /
                                     static_cast<double>(scratch.precisions.size() + 1U));
        const double recall = static_cast<double>(true_positives.back()) /
                              static_cast<double>(ground_truth_count[area]);
        while (next_recall < kEvaluationRecallCount &&
               recall >= kEvaluationAxes.recall[next_recall])
          scratch.recall_indices[next_recall++] = scratch.precisions.size() - 1U;
      }
      for (size_t index = scratch.precisions.size(); index > 1U; --index)
        scratch.precisions[index - 2U] =
            std::max(scratch.precisions[index - 2U], scratch.precisions[index - 1U]);
      for (size_t recall = 0; recall < kEvaluationRecallCount; ++recall) {
        const size_t index = scratch.recall_indices[recall];
        const double precision =
            index < scratch.precisions.size() ? scratch.precisions[index] : 0.0;
        if (detail.detail)
          detail.detail->precision_curve[threshold][recall] = precision;
        detail.average_precision[threshold] +=
            precision / static_cast<double>(kEvaluationRecallCount);
      }
      for (size_t cap = 0; cap < caps.size(); ++cap)
        detail.average_recall[cap][threshold] = static_cast<double>(true_positives[cap]) /
                                                static_cast<double>(ground_truth_count[area]);
    }
  }
  // One monotonic cursor, with scores widened before the inclusive comparison.
  // This is the upstream float64 sweep, without 101 detection rescans.
  size_t cursor = 0, tp = 0, count = 0;
  for (size_t reverse = kEvaluationConfidenceCount; reverse > 0U; --reverse) {
    const size_t threshold_index = reverse - 1U;
    const double threshold = kEvaluationAxes.confidence[threshold_index];
    while (cursor < matches.size() && static_cast<double>(matches[cursor].score) >= threshold) {
      const auto& match = matches[cursor++];
      if (match.category_rank >= caps.back() || (match.area_ignored_bits[0] & 1U) != 0U)
        continue;
      ++count;
      tp += (match.area_matched_bits[0] & 1U) != 0U ? 1U : 0U;
    }
    scratch.confidence[threshold_index] = confidence_metrics(tp, count, ground_truth_count[0]);
  }
}
}  // namespace

CocoDataset::CocoDataset(const CocoDataset& other)
    : metric_set_(other.metric_set_),
      image_ids_(other.image_ids_),
      catalog_(other.catalog_),
      ground_truth_spans_(other.ground_truth_spans_),
      ground_truth_boxes_(other.ground_truth_boxes_),
      ground_truth_categories_(other.ground_truth_categories_),
      ground_truth_ordinals_(other.ground_truth_ordinals_),
      image_area_scale_(other.image_area_scale_),
      image_source_scale_(other.image_source_scale_),
      ground_truth_joints_(other.ground_truth_joints_),
      keypoint_ground_truth_totals_(other.keypoint_ground_truth_totals_),
      ground_truth_areas_(other.ground_truth_areas_),
      ground_truth_flags_(other.ground_truth_flags_),
      area_ground_truth_totals_(other.area_ground_truth_totals_),
      ground_truth_masks_(other.ground_truth_masks_),
      ground_truth_mask_runs_(other.ground_truth_mask_runs_),
      ground_truth_mask_height_(other.ground_truth_mask_height_),
      ground_truth_mask_width_(other.ground_truth_mask_width_),
      ground_truth_nonempty_categories_(other.ground_truth_nonempty_categories_),
      image_id_to_index_(other.image_id_to_index_),
      bbox_matches_by_category_(other.bbox_matches_by_category_),
      mask_matches_by_category_(other.mask_matches_by_category_),
      prediction_count_(other.prediction_count_),
      matched_max_dets_per_image_(other.matched_max_dets_per_image_),
      keypoint_matches_by_category_(other.keypoint_matches_by_category_) {
  bbox_metric_scratch_.reset(catalog_->size());
  if (metric_set_ == EvaluationMetricSet::BBoxAndMask) {
    mask_metric_scratch_.emplace();
    mask_metric_scratch_->reset(catalog_->size());
  }
}

CocoDataset& CocoDataset::operator=(const CocoDataset& other) {
  if (this == &other) {
    return *this;
  }
  CocoDataset replacement(other);
  *this = std::move(replacement);
  return *this;
}

CocoDataset CocoDataset::load_from_source(const mmltk::backend::data::CompiledDataset& source,
                                          const EvaluationMetricSet metric_set) {
  mmltk::common::logging::ScopedProfile profile_rfdetr_native_eval_load_from_loader{
    "rfdetr.native.eval.load_from_loader"};
  CocoDataset out(metric_set);
  const size_t image_count = source.header().num_images;
  const uint32_t num_classes = source.header().num_classes;
  const size_t label_count = source.label_count();
  if (image_count > std::numeric_limits<std::uint32_t>::max() ||
      image_count > static_cast<size_t>(std::numeric_limits<int>::max()) || num_classes == 0 ||
      num_classes > std::numeric_limits<std::uint16_t>::max() ||
      label_count > std::numeric_limits<std::uint32_t>::max() ||
      image_count > std::numeric_limits<size_t>::max() / static_cast<size_t>(num_classes)) {
    throw std::runtime_error("compiled evaluation dataset exceeds the dense evaluator limits");
  }
  out.image_ids_.reserve(image_count);
  out.catalog_ = source.class_catalog();
  const size_t rle_pair_count = source.run_count();
  if (metric_set == EvaluationMetricSet::BBoxAndMask) {
    if (rle_pair_count > std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("bbox-and-mask evaluation requires a bounded mask RLE payload");
    }
    const uint64_t mask_pixels =
        static_cast<uint64_t>(source.header().image_height) * source.header().image_width;
    if (mask_pixels == 0 || mask_pixels > std::numeric_limits<std::uint32_t>::max()) {
      throw std::runtime_error("evaluation masks exceed the encoded-mask area limit");
    }
    out.ground_truth_mask_height_ = source.header().image_height;
    out.ground_truth_mask_width_ = source.header().image_width;
  }
  const auto packed_box = [](const data::PackedInstance& packed) -> std::array<float, 4> {
    return {packed.bbox_x1, packed.bbox_y1, packed.bbox_x2, packed.bbox_y2};
  };
  out.ground_truth_spans_.resize(image_count * static_cast<size_t>(num_classes));
  size_t image_position = 0;
  for (const auto slot : source.eligible_slots()) {
    const int image_id = mmltk::common::math::checked_cast<int>(compiled_image_id(slot),
                                                                "evaluation image ID overflow");
    out.image_id_to_index_.emplace(image_id, image_position);
    out.image_ids_.push_back(image_id);
    const auto annotations = source.annotations(slot);
    for (const auto& packed : annotations.labels) {
      const auto bbox = packed_box(packed);
      if (packed.class_id >= num_classes ||
          !std::ranges::all_of(bbox,
                               [](const float coordinate) { return std::isfinite(coordinate); }) ||
          bbox[2] <= bbox[0] || bbox[3] <= bbox[1]) {
        throw std::runtime_error("compiled evaluation annotation contains an unusable bbox");
      }
      if (metric_set == EvaluationMetricSet::BBoxAndMask) {
        if (!packed.has_mask() ||
            packed.mask_rle_offset % sizeof(mmltk::backend::data::RLEPair) != 0) {
          throw std::runtime_error("bbox-and-mask evaluation requires a mask for every annotation");
        }
        const size_t rle_start_index =
            packed.mask_rle_offset / sizeof(mmltk::backend::data::RLEPair);
        const size_t rle_end_index = rle_start_index + packed.mask_rle_pairs;
        if (rle_end_index < rle_start_index || rle_end_index > annotations.runs.size()) {
          throw std::runtime_error("compiled evaluation mask index exceeds the RLE payload");
        }
      }
      GroundTruthSpan& span = out.ground_truth_spans_[out.ground_truth_span_index(
          image_position, static_cast<size_t>(packed.class_id))];
      ++span.count;
    }
    ++image_position;
  }
  std::uint64_t annotation_offset = 0;
  for (GroundTruthSpan& span : out.ground_truth_spans_) {
    span.offset = static_cast<std::uint32_t>(annotation_offset);
    annotation_offset += span.count;
  }
  if (annotation_offset != label_count) {
    throw std::runtime_error("compiled evaluation dense-span cardinality mismatch");
  }
  out.image_area_scale_.resize(image_count);
  out.image_source_scale_.resize(image_count);
  if (metric_set == EvaluationMetricSet::BBoxAndKeypoint)
    out.ground_truth_joints_.resize(label_count);
  for (size_t image = 0; image < image_count; ++image) {
    const auto slot = compiled_image_slot(out.image_ids_[image]);
    const auto& entry = source.image_entry(slot);
    const auto geometry = source.geometry(slot);
    out.image_source_scale_[image] = {
      static_cast<double>(entry.original_width) / geometry.resized_width,
      static_cast<double>(entry.original_height) / geometry.resized_height};
    out.image_area_scale_[image] =
        (static_cast<double>(entry.original_width) / geometry.resized_width) *
        (static_cast<double>(entry.original_height) / geometry.resized_height);
  }
  out.ground_truth_areas_.resize(label_count);
  out.ground_truth_flags_.resize(label_count);
  out.ground_truth_boxes_.resize(label_count);
  out.ground_truth_categories_.resize(label_count);
  out.ground_truth_ordinals_.resize(label_count);
  std::vector<GroundTruthMask>* ground_truth_masks_storage = nullptr;
  std::vector<std::pair<std::uint32_t, std::uint32_t>>* ground_truth_mask_runs_storage = nullptr;
  if (metric_set == EvaluationMetricSet::BBoxAndMask) {
    ground_truth_masks_storage = &out.ground_truth_masks_.emplace(label_count);
    ground_truth_mask_runs_storage = &out.ground_truth_mask_runs_.emplace();
    ground_truth_mask_runs_storage->reserve(rle_pair_count);
  }
  std::vector<std::uint32_t> span_cursors;
  span_cursors.reserve(out.ground_truth_spans_.size());
  for (const GroundTruthSpan& span : out.ground_truth_spans_) {
    span_cursors.push_back(span.offset);
  }
  const uint64_t mask_pixels =
      static_cast<uint64_t>(out.ground_truth_mask_height_) * out.ground_truth_mask_width_;
  for (size_t image_index = 0; image_index < image_count; ++image_index) {
    const auto annotations = source.annotations(compiled_image_slot(out.image_ids_[image_index]));
    for (uint16_t annotation_ordinal = 0; annotation_ordinal < annotations.labels.size();
         ++annotation_ordinal) {
      const auto& packed = annotations.labels[annotation_ordinal];
      const size_t span_index = out.ground_truth_span_index(image_index, packed.class_id);
      const std::uint32_t dense_index = span_cursors[span_index]++;
      out.ground_truth_boxes_[dense_index] = packed_box(packed);
      out.ground_truth_areas_[dense_index] = packed.original_area;
      // COCO _prepare assigns ignore from iscrowd for bbox and segm,
      // superseding raw ignore. Retain the raw flag without OR-ing it.
      out.ground_truth_flags_[dense_index] = packed.flags;
      out.ground_truth_categories_[dense_index] = packed.class_id;
      out.ground_truth_ordinals_[dense_index] = annotation_ordinal;
      if (metric_set == EvaluationMetricSet::BBoxAndKeypoint) {
        const auto joints = annotations.instance_joints(annotation_ordinal);
        if (joints.size() != out.catalog_->keypoints(packed.class_id).names.size())
          throw std::invalid_argument("evaluation target joint schema differs");
        out.ground_truth_joints_[dense_index].assign(joints.begin(), joints.end());
      }
      if (metric_set == EvaluationMetricSet::BBoxAndMask) {
        if (ground_truth_masks_storage == nullptr || ground_truth_mask_runs_storage == nullptr) {
          throw std::logic_error("mask evaluation storage was not initialized");
        }
        std::vector<GroundTruthMask>& ground_truth_masks = *ground_truth_masks_storage;
        auto& ground_truth_mask_runs = *ground_truth_mask_runs_storage;
        const size_t rle_start_index =
            packed.mask_rle_offset / sizeof(mmltk::backend::data::RLEPair);
        GroundTruthMask& mask = ground_truth_masks[dense_index];
        if (ground_truth_mask_runs.size() >
            std::numeric_limits<std::uint32_t>::max() - packed.mask_rle_pairs) {
          throw std::runtime_error("dense evaluation mask payload exceeds the RLE offset limit");
        }
        mask.run_offset = static_cast<std::uint32_t>(ground_truth_mask_runs.size());
        mask.run_count = packed.mask_rle_pairs;
        uint64_t previous_run_end = 0;
        uint64_t mask_area = 0;
        for (uint16_t run_index = 0; run_index < packed.mask_rle_pairs; ++run_index) {
          const mmltk::backend::data::RLEPair& rle = annotations.runs[rle_start_index + run_index];
          const uint64_t run_end = static_cast<uint64_t>(rle.start) + rle.length;
          if (rle.length == 0 || static_cast<uint64_t>(rle.start) < previous_run_end ||
              run_end > mask_pixels) {
            throw std::runtime_error("compiled evaluation mask contains an invalid RLE run");
          }
          previous_run_end = run_end;
          mask_area += rle.length;
          ground_truth_mask_runs.emplace_back(rle.start, rle.length);
        }
        mask.area = static_cast<std::uint32_t>(mask_area);
      }
    }
  }
  for (size_t span_index = 0; span_index < out.ground_truth_spans_.size(); ++span_index) {
    const GroundTruthSpan& span = out.ground_truth_spans_[span_index];
    if (span_cursors[span_index] != span.offset + span.count) {
      throw std::runtime_error("compiled evaluation dense-span fill mismatch");
    }
  }
  out.rebuild_ground_truth_totals();
  out.reset_match_storage();
  return out;
}

void CocoDataset::rebuild_ground_truth_totals() {
  area_ground_truth_totals_.assign(catalog_->size(), {});
  keypoint_ground_truth_totals_.assign(catalog_->size(), {});
  for (size_t image_index = 0; image_index < image_ids_.size(); ++image_index) {
    for (size_t category_index = 0; category_index < catalog_->size(); ++category_index) {
      const auto span = ground_truth_spans_[ground_truth_span_index(image_index, category_index)];
      for (size_t gt = span.offset; gt < span.offset + span.count; ++gt) {
        if ((ground_truth_flags_[gt] & mmltk::backend::data::kAnnotationCrowd) != 0U)
          continue;
        for (size_t area = 0; area < kEvaluationAreaCount; ++area) {
          const bool included = evaluation_area_contains(area, ground_truth_areas_[gt]);
          area_ground_truth_totals_[category_index][area] += included ? 1U : 0U;
          if (metric_set_ == EvaluationMetricSet::BBoxAndKeypoint &&
              area != static_cast<size_t>(EvaluationArea::Small) && included &&
              std::ranges::any_of(ground_truth_joints_[gt], [](const auto& point) {
                return point.visibility !=
                       mmltk::backend::data::catalog::KeypointVisibility::Unannotated;
              }))
            ++keypoint_ground_truth_totals_[category_index][area];
        }
      }
    }
  }
  ground_truth_nonempty_categories_.clear();
  ground_truth_nonempty_categories_.reserve(catalog_->size());
  for (size_t category_index = 0; category_index < catalog_->size(); ++category_index) {
    if (area_ground_truth_totals_[category_index][0] != 0) {
      ground_truth_nonempty_categories_.push_back(category_index);
    }
  }
  bbox_metric_scratch_.reset(catalog_->size());
  if (metric_set_ == EvaluationMetricSet::BBoxAndMask) {
    if (!mask_metric_scratch_) {
      mask_metric_scratch_.emplace();
    }
    mask_metric_scratch_->reset(catalog_->size());
  } else {
    mask_metric_scratch_.reset();
  }
}

void CocoDataset::reset_match_storage() {
  keypoint_matches_by_category_.resize(catalog_->size());
  for (auto& matches : keypoint_matches_by_category_)
    matches.clear();
  if (bbox_matches_by_category_.size() != catalog_->size()) {
    bbox_matches_by_category_.resize(catalog_->size());
  }
  for (auto& category_matches : bbox_matches_by_category_) {
    category_matches.clear();
  }
  if (metric_set_ == EvaluationMetricSet::BBoxAndMask) {
    if (!mask_matches_by_category_) {
      mask_matches_by_category_.emplace(catalog_->size());
    } else if (mask_matches_by_category_->size() != catalog_->size()) {
      mask_matches_by_category_->resize(catalog_->size());
    }
    for (auto& category_matches : *mask_matches_by_category_) {
      category_matches.clear();
    }
  } else {
    mask_matches_by_category_.reset();
  }
  prediction_count_ = 0;
  details_.clear();
  matched_max_dets_per_image_.reset();
}

void CocoDataset::limit_images(const size_t limit) {
  if (limit >= image_ids_.size()) {
    return;
  }
  const size_t retained_span_count = limit * catalog_->size();
  size_t retained_annotation_count = 0;
  if (retained_span_count > 0) {
    const GroundTruthSpan& last_span = ground_truth_spans_[retained_span_count - 1U];
    retained_annotation_count = static_cast<size_t>(last_span.offset) + last_span.count;
  }
  ground_truth_spans_.resize(retained_span_count);
  image_area_scale_.resize(limit);
  image_source_scale_.resize(limit);
  if (!ground_truth_joints_.empty())
    ground_truth_joints_.resize(retained_annotation_count);
  ground_truth_areas_.resize(retained_annotation_count);
  ground_truth_flags_.resize(retained_annotation_count);
  ground_truth_boxes_.resize(retained_annotation_count);
  ground_truth_categories_.resize(retained_annotation_count);
  ground_truth_ordinals_.resize(retained_annotation_count);
  if (ground_truth_masks_) {
    if (!ground_truth_mask_runs_) {
      throw std::logic_error("mask ground truth is missing its run storage");
    }
    auto& masks = *ground_truth_masks_;
    auto& mask_runs = *ground_truth_mask_runs_;
    masks.resize(retained_annotation_count);
    size_t retained_run_count = 0;
    for (const GroundTruthMask& mask : masks) {
      retained_run_count =
          std::max(retained_run_count, static_cast<size_t>(mask.run_offset) + mask.run_count);
    }
    mask_runs.resize(retained_run_count);
  }
  image_ids_.resize(limit);
  image_id_to_index_.clear();
  for (size_t index = 0; index < image_ids_.size(); ++index) {
    image_id_to_index_.emplace(image_ids_[index], index);
  }
  const auto remove_outside_limit = [limit](const CompactImageMatchRecord& record) {
    return record.image_ordinal >= limit;
  };
  prediction_count_ = 0;
  for (auto& category_matches : bbox_matches_by_category_) {
    std::erase_if(category_matches, remove_outside_limit);
    prediction_count_ += category_matches.size();
  }
  if (mask_matches_by_category_) {
    for (auto& category_matches : *mask_matches_by_category_) {
      std::erase_if(category_matches, remove_outside_limit);
    }
  }
  for (auto& matches : keypoint_matches_by_category_)
    std::erase_if(matches, remove_outside_limit);
  if (prediction_count_ == 0) {
    matched_max_dets_per_image_.reset();
  }
  rebuild_ground_truth_totals();
}

bool CocoDataset::has_image(int image_id) const {
  return image_id_to_index_.contains(image_id);
}

ImageEvaluationMatches CocoDataset::match_staged_predictions(
    const std::int64_t dataset_index, const BBoxPredictionView& bbox,
    const std::optional<PackedMaskPredictionView>& mask, const size_t max_dets_per_image,
    const std::span<const EncodedMask> encoded_masks,
    const std::optional<KeypointPredictionView> keypoints) const {
  constexpr auto outside = "staged prediction image index is outside the evaluation dataset";
  const auto position = image_id_to_index_.find(evaluation_image_id(dataset_index, outside));
  if (position == image_id_to_index_.end())
    throw std::out_of_range(outside);
  if (max_dets_per_image == 0 || bbox.count > std::numeric_limits<std::uint32_t>::max() ||
      (bbox.count != 0U && (bbox.scores == nullptr || bbox.labels_zero_based == nullptr ||
                            bbox.boxes_xyxy == nullptr)) ||
      bbox.score_stride <= 0 || bbox.label_stride <= 0 || bbox.box_stride < 4) {
    throw std::invalid_argument("staged bbox prediction view is invalid");
  }
  const size_t image_index = position->second;
  if (bbox.image_id != image_ids_[image_index]) {
    throw std::invalid_argument(
        "staged prediction image ID does not match the image matcher index");
  }
  const bool mask_mode = metric_set_ == EvaluationMetricSet::BBoxAndMask;
  const bool keypoint_mode = metric_set_ == EvaluationMetricSet::BBoxAndKeypoint;
  constexpr auto keypoint_extent_error = "keypoint evaluation prediction extent or task differs";
  if (keypoint_mode != keypoints.has_value())
    throw std::invalid_argument(keypoint_extent_error);
  if (keypoints)
    keypoints->validate(bbox.count, keypoint_extent_error);
  if ((!mask_mode && (mask || !encoded_masks.empty())) ||
      (mask_mode && bbox.count != 0U && !mask && encoded_masks.size() != bbox.count)) {
    throw std::invalid_argument(
        "staged prediction mask view does not match the dataset metric mode");
  }
  if (mask_mode && (!ground_truth_masks_ || !ground_truth_mask_runs_)) {
    throw std::logic_error("mask evaluation ground truth storage is incomplete");
  }
  const std::uint64_t packed_mask_bytes =
      mask ? (static_cast<std::uint64_t>(mask->height) * mask->width + 7U) / 8U : 0U;
  if (mask &&
      ((bbox.count != 0U && mask->data == nullptr) || mask->prediction_stride <= 0 ||
       static_cast<std::uint64_t>(mask->prediction_stride) < packed_mask_bytes ||
       mask->height != ground_truth_mask_height_ || mask->width != ground_truth_mask_width_)) {
    throw std::invalid_argument("staged mask prediction view is invalid");
  }
  const auto image_ordinal = static_cast<std::uint32_t>(image_index);
  const size_t category_count = catalog_->size();
  ImageMatchingScratch& scratch = image_matching_scratch(category_count);
  ImageEvaluationMatches result;
  result.max_dets_per_image = max_dets_per_image;
  size_t bbox_iou_candidate_count = 0;
  size_t mask_iou_candidate_count = 0;
  const size_t bbox_prediction_count =
      group_staged_predictions_by_category(bbox, category_count, max_dets_per_image, scratch);
  result.bbox.reserve(bbox_prediction_count);
  scratch.staged_boxes.resize(bbox.count);
  for (const auto& category_predictions : scratch.predictions_by_category) {
    for (const std::uint32_t prediction_index : category_predictions) {
      scratch.staged_boxes[prediction_index] = ordered_xyxy(
          bbox.boxes_xyxy + static_cast<std::ptrdiff_t>(prediction_index) * bbox.box_stride);
    }
  }
  const auto category_ground_truth_span = [&](const size_t category_index) {
    return ground_truth_spans_[ground_truth_span_index(image_index, category_index)];
  };
  const auto span_ordinals = [this](const GroundTruthSpan span) {
    return std::span<const std::uint32_t>(ground_truth_ordinals_).subspan(span.offset, span.count);
  };
  const auto bbox_prediction_score = [&bbox](const std::uint32_t prediction_index) {
    return bbox.scores[static_cast<std::ptrdiff_t>(prediction_index) * bbox.score_stride];
  };
  for (size_t category_index = 0; category_index < category_count; ++category_index) {
    const GroundTruthSpan span = category_ground_truth_span(category_index);
    match_category_predictions(
        scratch.predictions_by_category[category_index], span_ordinals(span), image_ordinal,
        static_cast<std::uint16_t>(category_index), scratch, result.bbox, bbox_iou_candidate_count,
        bbox_prediction_score,
        [this, span, &scratch](const std::uint32_t prediction_index,
                               const size_t ground_truth_index) {
          return bbox_iou(scratch.staged_boxes[prediction_index],
                          ground_truth_boxes_[span.offset + ground_truth_index],
                          (ground_truth_flags_[span.offset + ground_truth_index] &
                           mmltk::backend::data::kAnnotationCrowd) != 0U);
        },
        [this, span](size_t index) { return ground_truth_areas_[span.offset + index]; },
        [this, image_index, &scratch](size_t index) {
          return evaluation_box_area(scratch.staged_boxes[index]) * image_area_scale_[image_index];
        },
        [this, span](size_t index) {
          return (ground_truth_flags_[span.offset + index] &
                  mmltk::backend::data::kAnnotationCrowd) != 0U;
        });
  }
  result.prediction_count = result.bbox.size();
  if (mask_mode) {
    auto& mask_matches = result.mask.emplace();
    mask_matches.reserve(bbox_prediction_count);
    if (mask) {
      scratch.staged_masks.resize(bbox.count);
      for (const auto& category_predictions : scratch.predictions_by_category)
        for (const std::uint32_t index : category_predictions)
          encode_mask_from_packed_data_into(
              mask->data + static_cast<std::ptrdiff_t>(index) * mask->prediction_stride,
              mask->height, mask->width, scratch.staged_masks[index]);
    } else {
      for (const auto& encoded : encoded_masks)
        if (encoded.height != ground_truth_mask_height_ ||
            encoded.width != ground_truth_mask_width_)
          throw std::invalid_argument("encoded evaluation masks do not match compiled geometry");
    }
    const auto prediction_mask_at = [&](size_t index) -> const EncodedMask& {
      return mask ? scratch.staged_masks[index] : encoded_masks[index];
    };
    const auto& masks = *ground_truth_masks_;
    const auto& runs = *ground_truth_mask_runs_;
    for (size_t category_index = 0; category_index < category_count; ++category_index) {
      const GroundTruthSpan span = category_ground_truth_span(category_index);
      match_category_predictions(
          scratch.predictions_by_category[category_index], span_ordinals(span), image_ordinal,
          static_cast<std::uint16_t>(category_index), scratch, mask_matches,
          mask_iou_candidate_count, bbox_prediction_score,
          [this, span, &masks, &runs, &prediction_mask_at](const std::uint32_t prediction_index,
                                                           const size_t ground_truth_index) {
            const EncodedMask& prediction_mask = prediction_mask_at(prediction_index);
            const GroundTruthMask& ground_truth_mask = masks[span.offset + ground_truth_index];
            const auto ground_truth_runs =
                std::span<const std::pair<std::uint32_t, std::uint32_t>>(runs).subspan(
                    ground_truth_mask.run_offset, ground_truth_mask.run_count);
            const std::uint32_t intersect = intersection_area(prediction_mask, ground_truth_runs);
            const bool crowd = (ground_truth_flags_[span.offset + ground_truth_index] &
                                mmltk::backend::data::kAnnotationCrowd) != 0U;
            const std::uint64_t union_area =
                crowd ? prediction_mask.area
                      : static_cast<std::uint64_t>(prediction_mask.area) + ground_truth_mask.area -
                            intersect;
            return union_area == 0
                       ? 0.0
                       : static_cast<double>(intersect) / static_cast<double>(union_area);
          },
          [this, span](size_t index) { return ground_truth_areas_[span.offset + index]; },
          [this, image_index, &prediction_mask_at](size_t index) {
            return prediction_mask_at(index).area * image_area_scale_[image_index];
          },
          [this, span](size_t index) {
            return (ground_truth_flags_[span.offset + index] &
                    mmltk::backend::data::kAnnotationCrowd) != 0U;
          });
    }
  }
  if (keypoint_mode) {
    auto& matches = result.keypoint.emplace();
    // Stock keypoint maxDets is always 20, independent of the bbox cap.
    group_staged_predictions_by_category(bbox, category_count, 20, scratch);
    for (size_t category = 0; category < category_count; ++category) {
      const auto& schema = catalog_->keypoints(category);
      if (schema.names.empty())
        continue;
      if (!scratch.predictions_by_category[category].empty() &&
          schema.names.size() > keypoints->joint_capacity)
        throw std::invalid_argument("prediction omitted active keypoints");
      const auto span = category_ground_truth_span(category);
      const auto annotated = [this, span](size_t index) {
        return std::ranges::any_of(
            ground_truth_joints_[span.offset + index], [](const auto& joint) {
              return joint.visibility !=
                     mmltk::backend::data::catalog::KeypointVisibility::Unannotated;
            });
      };
      size_t comparisons = 0;
      match_category_predictions(
          scratch.predictions_by_category[category], span_ordinals(span), image_ordinal,
          static_cast<std::uint16_t>(category), scratch, matches, comparisons,
          bbox_prediction_score,
          [&](std::uint32_t prediction, size_t ground_truth) {
            const auto index = span.offset + ground_truth;
            return keypoint_oks(*keypoints, prediction, ground_truth_joints_[index],
                                schema.oks_sigmas, ground_truth_boxes_[index],
                                ground_truth_areas_[index], image_source_scale_[image_index]);
          },
          [&](size_t index) {
            return annotated(index) ? ground_truth_areas_[span.offset + index] : -1.0;
          },
          [&](size_t index) {
            // COCO keypoint result loading derives area from the active joint bounds.
            float left = std::numeric_limits<float>::infinity(), top = left, right = -left,
                  bottom = -left;
            for (size_t joint = 0; joint < schema.names.size(); ++joint) {
              const auto [x, y] = keypoints->xy(index, joint);
              left = std::min(left, x);
              right = std::max(right, x);
              top = std::min(top, y);
              bottom = std::max(bottom, y);
            }
            return static_cast<double>(right - left) * (bottom - top) *
                   image_area_scale_[image_index];
          },
          [this, span](size_t index) {
            return (ground_truth_flags_[span.offset + index] &
                    mmltk::backend::data::kAnnotationCrowd) != 0U;
          });
    }
  }
  result.bbox_iou_candidate_count = bbox_iou_candidate_count;
  result.mask_iou_candidate_count = mask_iou_candidate_count;
  return result;
}

void CocoDataset::merge_receipt(std::span<const ImageEvaluationMatches> receipt) {
  /// Bounds per-category reservation counts by the catalog capacity during receipt preflight.
  using Growth = std::array<std::size_t, mmltk::backend::data::catalog::kClassCatalogCapacity>;
  Growth boxes{}, auxiliary{};
  auto limit = matched_max_dets_per_image_;
  auto predictions = prediction_count_;
  const auto count = [](const auto& records, const auto& categories, Growth& growth,
                        const char* error) {
    for (const auto& record : records) {
      if (record.category_index >= categories.size())
        throw std::out_of_range(error);
      ++growth[record.category_index];
    }
  };
  for (const auto& image : receipt) {
    if (!image.max_dets_per_image)
      throw std::invalid_argument("cannot merge evaluation matches without a detection limit");
    if (image.prediction_count != image.bbox.size())
      throw std::invalid_argument("compact evaluation batch has an inconsistent prediction count");
    if (limit && *limit != image.max_dets_per_image)
      throw std::invalid_argument("evaluation match batches use inconsistent detection limits");
    limit = image.max_dets_per_image;
    if ((metric_set_ == EvaluationMetricSet::BBoxAndMask) != image.mask.has_value())
      throw std::invalid_argument(
          "compact evaluation batch does not match the dataset metric mode");
    if (image.mask && !mask_matches_by_category_)
      throw std::logic_error("mask evaluation match storage is unavailable");
    count(image.bbox, bbox_matches_by_category_, boxes,
          "bbox match category is outside the evaluation dataset");
    if (image.mask)
      count(*image.mask, *mask_matches_by_category_, auxiliary,
            "mask match category is outside the evaluation dataset");
    if ((metric_set_ == EvaluationMetricSet::BBoxAndKeypoint) != image.keypoint.has_value())
      throw std::invalid_argument("compact keypoint metric mode differs");
    if (image.keypoint)
      count(*image.keypoint, keypoint_matches_by_category_, auxiliary,
            "keypoint match category differs");
    predictions = mmltk::common::math::checked_add(predictions, image.prediction_count,
                                                   "evaluation prediction count overflow");
  }
  const auto reserve = [](auto& categories, const Growth& growth) {
    for (std::size_t i = 0; i < categories.size(); ++i) {
      auto& records = categories[i];
      if (growth[i] <= records.capacity() - records.size())
        continue;
      if (growth[i] > records.max_size() - records.size())
        throw std::length_error("evaluation category capacity exceeded");
      records.reserve(std::max(records.size() + growth[i],
                               std::min(records.max_size(), 2 * records.capacity())));
    }
  };
  reserve(bbox_matches_by_category_, boxes);
  if (mask_matches_by_category_)
    reserve(*mask_matches_by_category_, auxiliary);
  if (metric_set_ == EvaluationMetricSet::BBoxAndKeypoint)
    reserve(keypoint_matches_by_category_, auxiliary);
  static_assert(std::is_nothrow_copy_constructible_v<CompactImageMatchRecord>);
  const auto append = [](const auto& records, auto& categories) {
    for (const auto& record : records)
      categories[record.category_index].push_back(record);
  };
  for (const auto& image : receipt) {
    append(image.bbox, bbox_matches_by_category_);
    if (image.mask)
      append(*image.mask, *mask_matches_by_category_);
    if (image.keypoint)
      append(*image.keypoint, keypoint_matches_by_category_);
  }
  matched_max_dets_per_image_ = limit;
  prediction_count_ = predictions;
}

void CocoDataset::clear_predictions() {
  reset_match_storage();
}

EvalSummary CocoDataset::evaluate(const size_t max_dets_per_image,
                                  EvaluationDetailRetention retention,
                                  mmltk::common::concurrency::WorkerPool* worker_pool) const {
  mmltk::common::logging::ScopedProfile profile_rfdetr_native_eval_total{
    "rfdetr.native.eval.total"};
  if (max_dets_per_image == 0 ||
      (matched_max_dets_per_image_ && *matched_max_dets_per_image_ != max_dets_per_image)) {
    throw std::invalid_argument("evaluation detection limit does not match the image matcher");
  }
  const std::array<std::uint32_t, 3> caps{
    1U, static_cast<std::uint32_t>(std::min<size_t>(10U, max_dets_per_image)),
    static_cast<std::uint32_t>(max_dets_per_image)};
  details_.clear();
  const bool retain_details = retention == EvaluationDetailRetention::Detailed;
  if (retain_details)
    details_.resize((catalog_->size() + 1U) * kEvaluationAreaCount *
                    (metric_set_ == EvaluationMetricSet::BBox ? 1U : 2U));
  const auto reduce_metric = [this, worker_pool, &caps, retain_details](auto& matches_by_category,
                                                                        MetricScratch& scratch,
                                                                        EvaluationMetricKind kind) {
    const auto metric_caps =
        kind == EvaluationMetricKind::Keypoint ? std::array<std::uint32_t, 3>{20, 20, 20} : caps;
    const auto& totals = kind == EvaluationMetricKind::Keypoint ? keypoint_ground_truth_totals_
                                                                : area_ground_truth_totals_;
    scratch.reset(catalog_->size());
    const auto row_width = catalog_->size() + 1U;
    const auto base = kind == EvaluationMetricKind::Box ? 0U : row_width * kEvaluationAreaCount;
    if (retain_details)
      for (size_t category = 0; category < catalog_->size(); ++category)
        for (size_t area = 0; area < kEvaluationAreaCount; ++area)
          scratch.categories[category].areas[area].detail =
              &details_[base + area * row_width + category + 1U];
    const auto reduce_range = [&](const size_t begin, const size_t end) {
      for (size_t category = begin; category < end; ++category) {
        reduce_category_matches(matches_by_category[category], totals[category], metric_caps,
                                scratch.categories[category]);
      }
    };
    if (worker_pool != nullptr && catalog_->size() > 1U) {
      const size_t workers = std::min(worker_pool->size(), catalog_->size());
      worker_pool->parallel_for<size_t>(0, catalog_->size(), static_cast<int>(workers),
                                        reduce_range);
    } else
      reduce_range(0, catalog_->size());
    std::array<ConfidenceMetrics, kEvaluationConfidenceCount> macro{};
    std::size_t nonempty = 0;
    for (const auto category : ground_truth_nonempty_categories_) {
      if (!totals[category][0])
        continue;
      ++nonempty;
      const auto& values = scratch.categories[category].confidence;
      for (size_t threshold = 0; threshold < macro.size(); ++threshold) {
        macro[threshold].precision += values[threshold].precision;
        macro[threshold].recall += values[threshold].recall;
        macro[threshold].f1 += values[threshold].f1;
      }
    }
    size_t best = 0U;
    for (size_t threshold = 0; threshold < macro.size(); ++threshold) {
      if (nonempty != 0) {
        const double divisor = static_cast<double>(nonempty);
        macro[threshold].precision /= divisor;
        macro[threshold].recall /= divisor;
        macro[threshold].f1 /= divisor;
      }
      if (macro[threshold].f1 > macro[best].f1)
        best = threshold;
    }
    MetricSummary summary;
    summary.detection_limits = metric_caps;
    summary.confidence = macro[best];
    summary.confidence_threshold = kEvaluationAxes.confidence[best];
    for (size_t area = 0; area < kEvaluationAreaCount; ++area) {
      AreaReduction aggregate;
      EvaluationMetricDetail* aggregate_detail =
          retain_details ? &details_[base + area * row_width] : nullptr;
      if (aggregate_detail) {
        aggregate_detail->kind = kind;
        aggregate_detail->area = static_cast<EvaluationArea>(area);
        aggregate_detail->detection_limits = metric_caps;
        aggregate_detail->confidence = macro[best];
        aggregate_detail->confidence_threshold = summary.confidence_threshold;
      }
      double available_weight = 0;
      // The pinned evaluator combines per-count COCO evaluations with the full
      // category count of each available group, including its absent categories.
      std::map<std::size_t, std::pair<std::size_t, std::size_t>> joint_groups;
      if (kind == EvaluationMetricKind::Keypoint)
        for (size_t category = 0; category < catalog_->size(); ++category) {
          const auto count = catalog_->keypoints(category).names.size();
          if (!count)
            continue;
          auto& group = joint_groups[count];
          ++group.first;
          group.second += scratch.categories[category].areas[area].available;
        }
      for (size_t category = 0; category < catalog_->size(); ++category) {
        auto& detail = scratch.categories[category].areas[area];
        if (detail.detail) {
          auto& row = *detail.detail;
          row.kind = kind;
          row.area = static_cast<EvaluationArea>(area);
          row.category = static_cast<std::uint32_t>(category);
          row.available = detail.available;
          row.ground_truth_count = detail.ground_truth_count;
          row.detection_limits = metric_caps;
          row.average_precision = detail.average_precision;
          row.average_recall = detail.average_recall;
          row.confidence = scratch.categories[category].confidence[best];
          row.confidence_threshold = summary.confidence_threshold;
        }
        aggregate.ground_truth_count += detail.ground_truth_count;
        if (!detail.available)
          continue;
        const double weight =
            kind == EvaluationMetricKind::Keypoint
                ? static_cast<double>(
                      joint_groups.at(catalog_->keypoints(category).names.size()).first) /
                      static_cast<double>(
                          joint_groups.at(catalog_->keypoints(category).names.size()).second)
                : 1.0;
        available_weight += weight;
        for (size_t iou = 0; iou < kIouThresholds.size(); ++iou) {
          aggregate.average_precision[iou] += weight * detail.average_precision[iou];
          for (size_t cap = 0; cap < metric_caps.size(); ++cap)
            aggregate.average_recall[cap][iou] += weight * detail.average_recall[cap][iou];
          if (aggregate_detail)
            for (size_t recall = 0; recall < kEvaluationRecallCount; ++recall)
              aggregate_detail->precision_curve[iou][recall] +=
                  weight * detail.detail->precision_curve[iou][recall];
        }
      }
      aggregate.available = available_weight != 0;
      double ap = 0.0;
      std::array<double, 3> ar{};
      if (aggregate.available) {
        for (size_t iou = 0; iou < kIouThresholds.size(); ++iou) {
          aggregate.average_precision[iou] /= available_weight;
          ap += aggregate.average_precision[iou] / static_cast<double>(kIouThresholds.size());
          for (size_t cap = 0; cap < metric_caps.size(); ++cap) {
            aggregate.average_recall[cap][iou] /= available_weight;
            ar[cap] +=
                aggregate.average_recall[cap][iou] / static_cast<double>(kIouThresholds.size());
          }
          if (aggregate_detail)
            for (double& precision : aggregate_detail->precision_curve[iou])
              precision /= available_weight;
        }
      }
      if (aggregate_detail) {
        aggregate_detail->available = aggregate.available;
        aggregate_detail->ground_truth_count = aggregate.ground_truth_count;
        aggregate_detail->average_precision = aggregate.average_precision;
        aggregate_detail->average_recall = aggregate.average_recall;
      }
      if (area == 0U) {
        summary.available = aggregate.available;
        summary.ap = ap;
        summary.ap50 = aggregate.average_precision[0];
        summary.ap75 = aggregate.average_precision[5];
        if (aggregate.available)
          for (size_t cap = 0; cap < metric_caps.size(); ++cap)
            summary.average_recall[cap] = ar[cap];
      } else if (aggregate.available) {
        summary.area_ap[area - 1U] = ap;
        summary.area_ar[area - 1U] = ar.back();
      }
    }
    return summary;
  };
  EvalSummary summary;
  summary.model_detection_budget = static_cast<std::uint32_t>(max_dets_per_image);
  summary.bbox =
      reduce_metric(bbox_matches_by_category_, bbox_metric_scratch_, EvaluationMetricKind::Box);
  if (metric_set_ == EvaluationMetricSet::BBoxAndKeypoint)
    summary.keypoint = reduce_metric(keypoint_matches_by_category_, keypoint_metric_scratch_,
                                     EvaluationMetricKind::Keypoint);
  if (metric_set_ == EvaluationMetricSet::BBoxAndMask) {
    if (!mask_matches_by_category_ || !mask_metric_scratch_)
      throw std::logic_error("mask evaluation reduction storage is unavailable");
    summary.mask = reduce_metric(*mask_matches_by_category_, *mask_metric_scratch_,
                                 EvaluationMetricKind::Mask);
  }
  return summary;
}
}  // namespace mmltk::backend::models::rfdetr

namespace mmltk::backend::models::rfdetr {
/// Hides the dense evaluator and its reduction buffers behind the public dataset owner.
struct EvaluationDatasetOwner::Impl final {
  /// Loads the requested metric domains from the compiled dataset into independent evaluation
  /// storage.
  Impl(const mmltk::backend::data::CompiledDataset& source, const EvaluationMetricSet metric_set)
      : dataset(CocoDataset::load_from_source(source, metric_set)) {}

  /// Copies the evaluator’s annotations and merged predictions for an independent pass.
  Impl(const Impl&) = default;
  /// Retains the dense ground truth and accumulated match results.
  CocoDataset dataset;
};

EvaluationDatasetOwner::EvaluationDatasetOwner(const mmltk::backend::data::CompiledDataset& source,
                                               const EvaluationMetricSet metric_set)
    : impl_(std::make_unique<Impl>(source, metric_set)) {
}

EvaluationDatasetOwner::~EvaluationDatasetOwner() = default;

EvaluationDatasetOwner::EvaluationDatasetOwner(const EvaluationDatasetOwner& other)
    : impl_(std::make_unique<Impl>(*other.impl_)) {
}

EvaluationDatasetOwner& EvaluationDatasetOwner::operator=(const EvaluationDatasetOwner& other) {
  if (this != &other)
    impl_ = std::make_unique<Impl>(*other.impl_);
  return *this;
}

EvaluationDatasetOwner::EvaluationDatasetOwner(EvaluationDatasetOwner&&) noexcept = default;
EvaluationDatasetOwner& EvaluationDatasetOwner::operator=(EvaluationDatasetOwner&&) noexcept =
    default;

void EvaluationDatasetOwner::clear_predictions() {
  impl_->dataset.clear_predictions();
}

void EvaluationDatasetOwner::limit_images(const std::size_t limit) {
  impl_->dataset.limit_images(limit);
}

EvaluationDatasetOwner::ImageMatches EvaluationDatasetOwner::match_predictions(
    const std::int64_t dataset_index, const BBoxPredictionView predictions,
    const std::optional<PackedMaskPredictionView> masks, const std::size_t max_dets_per_image,
    const std::span<const EncodedMask> encoded_masks,
    const std::optional<KeypointPredictionView> keypoints) const {
  return impl_->dataset.match_staged_predictions(dataset_index, predictions, masks,
                                                 max_dets_per_image, encoded_masks, keypoints);
}

void EvaluationDatasetOwner::merge_matches(ImageMatches matches) {
  merge_receipt({&matches, 1});
}

void EvaluationDatasetOwner::merge_receipt(std::span<const ImageMatches> receipt) {
  impl_->dataset.merge_receipt(receipt);
}

EvalSummary EvaluationDatasetOwner::evaluate(const std::size_t max_dets_per_image,
                                             EvaluationDetailRetention retention) const {
  return impl_->dataset.evaluate(max_dets_per_image, retention);
}

std::vector<EvaluationMetricDetail> EvaluationDatasetOwner::take_details() {
  return impl_->dataset.take_details();
}

EvalSummary EvaluationDatasetOwner::evaluate(const std::size_t max_dets_per_image,
                                             mmltk::common::concurrency::WorkerPool& worker_pool,
                                             EvaluationDetailRetention retention) const {
  return impl_->dataset.evaluate(max_dets_per_image, retention, &worker_pool);
}

std::vector<int> EvaluationDatasetOwner::image_ids() const {
  return impl_->dataset.image_ids();
}

std::size_t EvaluationDatasetOwner::image_count() const noexcept {
  return impl_->dataset.num_images();
}

const std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog>&
EvaluationDatasetOwner::class_catalog() const noexcept {
  return impl_->dataset.class_catalog();
}

std::size_t EvaluationDatasetOwner::category_count() const noexcept {
  return impl_->dataset.num_categories();
}

EvaluationDatasetOwner::Facts EvaluationDatasetOwner::facts() const noexcept {
  return Facts{
    impl_->dataset.metric_set(),
    impl_->dataset.prediction_count(),
    impl_->dataset.ground_truth_count(),
    impl_->dataset.mask_rle_pair_count(),
  };
}

EvaluationMatchQueue::EvaluationMatchQueue(EvaluationDatasetOwner& dataset, std::size_t capacity)
    : dataset_(dataset), receipts_(capacity) {
  if (!capacity)
    throw std::invalid_argument("evaluation matching requires positive receipt capacity");
}

EvaluationMatchQueue::~EvaluationMatchQueue() {
  cancel();
}

std::size_t EvaluationMatchQueue::next_slot() const {
  if (full())
    throw std::logic_error("evaluation matching capacity exhausted");
  return (head_ + pending_) % receipts_.size();
}

std::exception_ptr EvaluationMatchQueue::Receipt::join(std::exception_ptr first) noexcept {
  for (auto& reader : readers) {
    try {
      reader.get();
    } catch (...) {
      if (!first)
        first = std::current_exception();
    }
  }
  readers.clear();
  return first;
}

void EvaluationMatchQueue::submit(mmltk::common::concurrency::WorkerPool& pool, std::size_t images,
                                  const Match& match) {
  if (!images)
    throw std::invalid_argument("evaluation receipt requires at least one image");
  auto& receipt = receipts_[next_slot()];
  receipt.readers.reserve(images);
  receipt.matches.resize(images);
  try {
    for (std::size_t index = 0; index < images; ++index) {
      receipt.readers.push_back(
          pool.enqueue([this, &receipt, match = Match(match), index]() mutable {
            // Drop the last staged input borrow before the future signals readiness.
            auto reader = std::move(match);
            receipt.matches[index] = reader(dataset_, index);
          }));
    }
  } catch (...) {
    const auto failure = receipt.join(std::current_exception());
    receipt.matches.clear();
    std::rethrow_exception(failure);
  }
  ++pending_;
  images_ += images;
}

std::size_t EvaluationMatchQueue::complete_front(bool reduce) {
  auto& receipt = receipts_[head_];
  const auto images = receipt.matches.size();
  auto failure = receipt.join();
  head_ = (head_ + 1) % receipts_.size();
  --pending_;
  images_ -= images;
  if (reduce && !failure) {
    try {
      dataset_.merge_receipt(receipt.matches);
    } catch (...) {
      failure = std::current_exception();
    }
  }
  receipt.matches.clear();
  if (reduce && failure)
    std::rethrow_exception(failure);
  return images;
}

std::size_t EvaluationMatchQueue::reduce_oldest() {
  if (!pending_)
    throw std::logic_error("no evaluation receipt to reduce");
  return complete_front(true);
}

void EvaluationMatchQueue::cancel() noexcept {
  while (pending_)
    complete_front(false);
}
}  // namespace mmltk::backend::models::rfdetr
