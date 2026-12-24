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
#include "src/backend/models/rfdetr/core/evaluation.h"
namespace mmltk::backend::data {
class CompiledDataset;
}
namespace mmltk::common::concurrency {
class WorkerPool;
}
namespace mmltk::backend::models::rfdetr {
[[nodiscard]] EvaluationMetricSet resolve_evaluation_metric_set(const mmltk::backend::data::CompiledDataset& source, bool request_masks, bool request_keypoints = false);
enum class EvaluationDetailRetention : std::uint8_t { CompactOnly, Detailed };
class EvaluationDatasetOwner final {
public:
 EvaluationDatasetOwner(const mmltk::backend::data::CompiledDataset& source, EvaluationMetricSet metric_set);
 ~EvaluationDatasetOwner();
 EvaluationDatasetOwner(const EvaluationDatasetOwner&);
 EvaluationDatasetOwner& operator=(const EvaluationDatasetOwner&);
 EvaluationDatasetOwner(EvaluationDatasetOwner&&) noexcept;
 EvaluationDatasetOwner& operator=(EvaluationDatasetOwner&&) noexcept;
 void clear_predictions();
 void limit_images(std::size_t limit);
 void merge_bbox_predictions(std::int64_t dataset_index, BBoxPredictionView predictions, std::size_t max_dets_per_image);
 struct MatchRecord final {
  float score = 0.0F;
  std::uint32_t image_ordinal = 0U;
  std::uint32_t prediction_ordinal = 0U;
  std::uint16_t category_index = 0U;
  std::uint32_t category_rank = 0U;
  std::array<std::uint16_t, kEvaluationAreaCount> area_matched_bits{};
  std::array<std::uint16_t, kEvaluationAreaCount> area_ignored_bits{};
 };
 struct ImageMatches final {
  std::vector<MatchRecord> bbox;
  std::optional<std::vector<MatchRecord>> mask;
  std::optional<std::vector<MatchRecord>> keypoint;
  std::size_t prediction_count = 0U;
  std::size_t max_dets_per_image = 0U;
  std::size_t bbox_iou_candidate_count = 0U;
  std::size_t mask_iou_candidate_count = 0U;
 };
 struct Facts final {
  EvaluationMetricSet metric_set = EvaluationMetricSet::BBox;
  std::size_t prediction_count = 0U;
  std::size_t ground_truth_count = 0U;
  std::size_t mask_rle_pair_count = 0U;
 };
 [[nodiscard]] ImageMatches match_predictions(std::int64_t dataset_index, BBoxPredictionView predictions, std::optional<PackedMaskPredictionView> masks, std::size_t max_dets_per_image,
  std::span<const EncodedMask> encoded_masks = {}, std::optional<KeypointPredictionView> keypoints = {}) const;
 void merge_matches(ImageMatches matches);
 [[nodiscard]] EvalSummary evaluate(std::size_t max_dets_per_image, EvaluationDetailRetention retention) const;
 [[nodiscard]] EvalSummary evaluate(std::size_t max_dets_per_image, mmltk::common::concurrency::WorkerPool& worker_pool, EvaluationDetailRetention retention) const;
 [[nodiscard]] std::vector<EvaluationMetricDetail> take_details();
 [[nodiscard]] std::vector<int> image_ids() const;
 [[nodiscard]] std::size_t image_count() const noexcept;
 [[nodiscard]] std::size_t category_count() const noexcept;
 [[nodiscard]] const std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog>& class_catalog() const noexcept;
 [[nodiscard]] Facts facts() const noexcept;

private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
// Active matching belongs to a pass, separately from its copyable dataset.
class EvaluationMatchQueue final {
public:
 using Match = std::function<EvaluationDatasetOwner::ImageMatches(const EvaluationDatasetOwner&, std::size_t)>;
 EvaluationMatchQueue(EvaluationDatasetOwner& dataset, std::size_t capacity);
 ~EvaluationMatchQueue();
 EvaluationMatchQueue(const EvaluationMatchQueue&) = delete;
 EvaluationMatchQueue& operator=(const EvaluationMatchQueue&) = delete;
 [[nodiscard]] std::size_t pending() const noexcept { return pending_; }
 [[nodiscard]] std::size_t pending_images() const noexcept { return images_; }
 [[nodiscard]] std::size_t capacity() const noexcept { return receipts_.size(); }
 [[nodiscard]] bool full() const noexcept { return pending_ == capacity(); }
 [[nodiscard]] std::size_t next_slot() const;
 void submit(mmltk::common::concurrency::WorkerPool&, std::size_t images, const Match&);
 [[nodiscard]] std::size_t reduce_oldest();
 void cancel() noexcept;

private:
 struct Receipt {
  std::vector<std::future<void>> readers;
  std::vector<EvaluationDatasetOwner::ImageMatches> matches;
  std::exception_ptr join(std::exception_ptr first = {}) noexcept;
 };
 EvaluationDatasetOwner& dataset_;
 std::vector<Receipt> receipts_;
 std::size_t head_ = 0, pending_ = 0, images_ = 0;
};
}  // namespace mmltk::backend::models::rfdetr
