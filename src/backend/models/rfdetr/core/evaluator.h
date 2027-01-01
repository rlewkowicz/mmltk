#pragma once
#include <array>
#include <span>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <functional>
#include <future>
#include <exception>
#include <optional>
#include <vector>
#include "backend/models/rfdetr/core/evaluation.h"

namespace mmltk::backend::data {
class CompiledDataset;
}

namespace mmltk::common::concurrency {
class WorkerPool;
}

namespace mmltk::backend::models::rfdetr {
/// Requires a keypoint schema for requested pose evaluation and otherwise enables requested masks
/// only when all eligible annotations have them.
[[nodiscard]] EvaluationMetricSet resolve_evaluation_metric_set(
    const mmltk::backend::data::CompiledDataset& source, bool request_masks,
    bool request_keypoints = false);
/// Controls whether evaluation retains per-category precision-recall grids.
enum class EvaluationDetailRetention : std::uint8_t {
  /// Computes aggregate metrics while avoiding allocation of detailed grids.
  CompactOnly,
  /// Retains metric detail rows for later transfer to the caller.
  Detailed
};

/// Owns compiled annotations and accumulated evaluation outcomes independently of asynchronous
/// work.
class EvaluationDatasetOwner final {
public:
  /// Loads eligible images and validates the ground-truth payload for the selected domains.
  EvaluationDatasetOwner(const mmltk::backend::data::CompiledDataset& source,
                         EvaluationMetricSet metric_set);
  /// Releases the dataset after callers have finished all borrowing match queues.
  ~EvaluationDatasetOwner();
  /// Copies ground truth and accumulated matches into independent reduction storage.
  EvaluationDatasetOwner(const EvaluationDatasetOwner&);
  /// Replaces the owned evaluation snapshot from another owner’s annotations and matches.
  EvaluationDatasetOwner& operator=(const EvaluationDatasetOwner&);
  /// Transfers the evaluator implementation and its accumulated outcomes.
  EvaluationDatasetOwner(EvaluationDatasetOwner&&) noexcept;
  /// Takes the source evaluator’s state, releasing this owner’s previous snapshot.
  EvaluationDatasetOwner& operator=(EvaluationDatasetOwner&&) noexcept;
  /// Discards merged predictions and retained details for another pass over the same targets.
  void clear_predictions();
  /// Restricts evaluation to the first requested images and removes later matches and annotations.
  void limit_images(std::size_t limit);

  /// Encodes one ranked prediction’s outcomes for all area ranges and overlap thresholds.
  struct MatchRecord final {
    /// Preserves the confidence used for category-wide sorting and threshold sweeps.
    float score = 0.0F;
    /// Gives the zero-based image position used to break equal-score ties across images.
    std::uint32_t image_ordinal = 0U;
    /// Gives the original candidate row used to break equal scores within one image.
    std::uint32_t prediction_ordinal = 0U;
    /// Identifies the zero-based catalog category receiving this record.
    std::uint16_t category_index = 0U;
    /// Gives the zero-based score rank within the image and category for detection caps.
    std::uint32_t category_rank = 0U;
    /// Marks successful overlap thresholds independently in each area range.
    std::array<std::uint16_t, kEvaluationAreaCount> area_matched_bits{};
    /// Marks thresholds excluded from precision and recall for each area range.
    std::array<std::uint16_t, kEvaluationAreaCount> area_ignored_bits{};
  };

  /// Owns the compact results of matching one image before ordered reduction.
  struct ImageMatches final {
    /// Contains box outcomes for candidates retained by category ranking.
    std::vector<MatchRecord> bbox;
    /// Carries segmentation outcomes only for the box-and-mask metric set.
    std::optional<std::vector<MatchRecord>> mask;
    /// Carries pose matches with the keypoint-specific limit of twenty detections.
    std::optional<std::vector<MatchRecord>> keypoint;
    /// Counts accepted box records, including candidates ignored at individual thresholds.
    std::size_t prediction_count = 0U;
    /// Records the positive detection cap used when matching each box category.
    std::size_t max_dets_per_image = 0U;
    /// Counts box prediction and target comparisons performed during matching.
    std::size_t bbox_iou_candidate_count = 0U;
    /// Counts mask prediction and target comparisons performed during matching.
    std::size_t mask_iou_candidate_count = 0U;
  };

  /// Summarizes active evaluation domains and retained prediction and ground-truth volume.
  struct Facts final {
    /// Identifies the combination of box, segmentation or pose metrics being evaluated.
    EvaluationMetricSet metric_set = EvaluationMetricSet::BBox;
    /// Reports merged box predictions after per-category selection.
    std::size_t prediction_count = 0U;
    /// Reports total stored annotations across the current image prefix.
    std::size_t ground_truth_count = 0U;
    /// Reports the number of compressed ground-truth mask run pairs, zero outside mask mode.
    std::size_t mask_rle_pair_count = 0U;
  };

  /// Matches borrowed predictions for a compiled image slot without publishing results and rejects
  /// mismatched identities or payloads.
  [[nodiscard]] ImageMatches match_predictions(
      std::int64_t dataset_index, BBoxPredictionView predictions,
      std::optional<PackedMaskPredictionView> masks, std::size_t max_dets_per_image,
      std::span<const EncodedMask> encoded_masks = {},
      std::optional<KeypointPredictionView> keypoints = {}) const;
  /// Commits one image’s compact match outcomes through the receipt validation path.
  void merge_matches(ImageMatches matches);
  /// Validates all results and reserves category capacity before publishing a receipt as a unit.
  void merge_receipt(std::span<const ImageMatches> receipt);
  /// Computes a summary at the matching detection limit with optional retention of detail rows.
  [[nodiscard]] EvalSummary evaluate(std::size_t max_dets_per_image,
                                     EvaluationDetailRetention retention) const;
  /// Uses the supplied worker pool for category reductions at the same cap used for matching.
  [[nodiscard]] EvalSummary evaluate(std::size_t max_dets_per_image,
                                     mmltk::common::concurrency::WorkerPool& worker_pool,
                                     EvaluationDetailRetention retention) const;
  /// Moves out retained metric rows and clears the owner’s detail storage.
  [[nodiscard]] std::vector<EvaluationMetricDetail> take_details();
  /// Returns a copy of the admitted image IDs in evaluation order.
  [[nodiscard]] std::vector<int> image_ids() const;
  /// Counts eligible images remaining after any evaluation limit.
  [[nodiscard]] std::size_t image_count() const noexcept;
  /// Counts catalog entries even when some have no annotations in the selected images.
  [[nodiscard]] std::size_t category_count() const noexcept;
  /// Borrows the evaluator’s shared class catalog for label and pose interpretation.
  [[nodiscard]] const std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog>&
  class_catalog() const noexcept;
  /// Returns current metric mode and storage counts without performing a reduction.
  [[nodiscard]] Facts facts() const noexcept;

private:
  struct Impl;
  /// Owns the private evaluator snapshot and its reusable metric buffers.
  std::unique_ptr<Impl> impl_;
};

/// Bounds outstanding matching batches and merges successful receipts in submission order. The pass
/// owns active matching independently of dataset copies.
class EvaluationMatchQueue final {
public:
  /// Computes one image result against read-only ground truth using a receipt-local image index.
  using Match = std::function<EvaluationDatasetOwner::ImageMatches(const EvaluationDatasetOwner&,
                                                                   std::size_t)>;
  /// Borrows a dataset that must outlive the queue and requires positive receipt capacity.
  EvaluationMatchQueue(EvaluationDatasetOwner& dataset, std::size_t capacity);
  /// Joins outstanding readers and discards their unpublished results.
  ~EvaluationMatchQueue();
  /// Prevents copies from claiming the same pending match tasks.
  EvaluationMatchQueue(const EvaluationMatchQueue&) = delete;
  /// Forbids replacing live receipts by copying another queue.
  EvaluationMatchQueue& operator=(const EvaluationMatchQueue&) = delete;

  /// Counts receipts submitted but not yet joined and removed.
  [[nodiscard]] std::size_t pending() const noexcept { return pending_; }

  /// Counts image readers represented by all outstanding receipts.
  [[nodiscard]] std::size_t pending_images() const noexcept { return images_; }

  /// Returns the maximum number of simultaneous receipts regardless of their image counts.
  [[nodiscard]] std::size_t capacity() const noexcept { return receipts_.size(); }

  /// Reports whether another submission requires completion of the oldest receipt.
  [[nodiscard]] bool full() const noexcept { return pending_ == capacity(); }

  /// Returns the next reusable ring slot or throws when capacity is exhausted.
  [[nodiscard]] std::size_t next_slot() const;
  /// Requires a nonempty image batch and a free slot, copying one callback per image and joining
  /// partial submissions on failure.
  void submit(mmltk::common::concurrency::WorkerPool&, std::size_t images, const Match&);
  /// Waits for the oldest receipt, merges it on success and returns its image count or propagates
  /// failure.
  [[nodiscard]] std::size_t reduce_oldest();
  /// Joins every outstanding task without merging results or propagating reader failures.
  void cancel() noexcept;

private:
  /// Groups asynchronous readers and their disjoint result slots for one ordered submission.
  struct Receipt {
    /// Retains a completion future for each admitted image task.
    std::vector<std::future<void>> readers;
    /// Keeps per-image outcomes in original submission order regardless of completion order.
    std::vector<EvaluationDatasetOwner::ImageMatches> matches;
    /// Waits for every reader, clears futures and preserves the first exception including any
    /// supplied failure.
    std::exception_ptr join(std::exception_ptr first = {}) noexcept;
  };

  /// Removes the oldest receipt after joining and optionally commits its results or rethrows the
  /// failure.
  std::size_t complete_front(bool reduce);
  /// Borrows the read-only match source and ordered merge destination throughout the pass.
  EvaluationDatasetOwner& dataset_;
  /// Reuses a fixed ring of receipt storage allocated at construction.
  std::vector<Receipt> receipts_;
  /// Identifies the ring position of the next receipt to retire.
  std::size_t head_ = 0;
  /// Counts occupied receipt slots from the head of the ring.
  std::size_t pending_ = 0;
  /// Tracks the total images across all occupied receipt slots.
  std::size_t images_ = 0;
};
}  // namespace mmltk::backend::models::rfdetr
