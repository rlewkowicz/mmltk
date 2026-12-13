#pragma once
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <array>
#include <cuda_runtime_api.h>
#include "src/backend/models/rfdetr/contract/prediction_limits.h"
#include "src/backend/models/rfdetr/contract/postprocess_selection.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/backend/models/rfdetr/core/keypoint_layout.h"
#include "src/backend/models/rfdetr/core/detection_types.h"
#include <torch/types.h>
namespace mmltk::backend::ml::runtime { struct AnalysisRankingWork; }
namespace mmltk::backend::models::rfdetr {
// Coordinate clipping is independent of corner ordering. Bounds are image content in canvas pixels.
// Packet precision P = L L^T transforms with the inverse coordinate Jacobian.
// Coordinates and precision share one domain. Selection converts both from
// the normalized model domain into the requested pixel canvas exactly once.
void map_prediction_keypoints_(const torch::Tensor&, double scale_x, double scale_y, double offset_x = 0, double offset_y = 0);
void clip_prediction_boxes_(const torch::Tensor& boxes, double left, double top, double right, double bottom);
namespace detail {
// One immutable allocation for the most recently used device, stream and geometry.
// Shared by explicit lanes and the bounded classless helper cache.
class FixedBoxScale final {
public:
 [[nodiscard]] torch::Tensor Resolve(const torch::Tensor& boxes, int64_t height, int64_t width);
 [[nodiscard]] const torch::Tensor& retained() const noexcept { return scale_; }

private:
 torch::Tensor scale_;
 cudaStream_t stream_ = nullptr;
 int64_t height_ = 0, width_ = 0;
};
}  // namespace detail
class PostprocessLane final {
public:
 explicit PostprocessLane(std::shared_ptr<const ResolvedClassLayout> layout, std::optional<PostprocessSelectionMethod> method = {})
     : layout_(std::move(layout)), method_(method) { layout_->require_execution(); }
 [[nodiscard]] torch::Tensor Rank(const torch::Tensor& probabilities, std::int64_t k, ml::runtime::AnalysisRankingWork* observation);
 [[nodiscard]] std::size_t RetainedRankingBytes() const { return keys_.defined() ? keys_.storage().nbytes() : 0; }
 void Prepare(const torch::Device& device);
 [[nodiscard]] torch::Tensor ValidateLogits(const torch::Tensor& logits) const;
 [[nodiscard]] torch::Tensor References(const torch::Tensor& physical_indices) const;
 [[nodiscard]] torch::Tensor KeypointMask(const KeypointTensorLayout&, const torch::Device&);
 // Read-only storage for use on the calling stream; the returned tensor retains custody.
 [[nodiscard]] torch::Tensor BoxScale(const torch::Tensor& boxes, int64_t height, int64_t width);
 // Borrowed handle. Copy to retain an allocation across replacement or lane
 // destruction; queued reads belong to the stream on which it was prepared.
 [[nodiscard]] const torch::Tensor& RetainedBoxScale() const noexcept { return box_scale_.retained(); }
 [[nodiscard]] std::size_t eligible_count() const noexcept { return layout_->eligible_count(); }

private:
 std::shared_ptr<const ResolvedClassLayout> layout_;
 std::optional<PostprocessSelectionMethod> method_;
 torch::Tensor keys_;
 cudaStream_t key_stream_{};
 torch::Tensor references_;
 torch::Tensor keypoint_mask_;
 std::vector<std::uint16_t> keypoint_counts_;
 cudaStream_t keypoint_stream_ = nullptr;
 cudaStream_t prepared_stream_ = nullptr;
 detail::FixedBoxScale box_scale_;
};
// Fixed-capacity products contain a compact valid prefix described by device counts.
// Top-k products retain their originating query until the consumer selects survivors.
// Mask logits remain at model resolution; selection never expands them.
struct PostprocessedSelection {
 torch::Tensor scores{};
 torch::Tensor labels{};
 torch::Tensor boxes{};
 torch::Tensor query_indices{};
 std::optional<torch::Tensor> mask_logits{};
 torch::Tensor counts{};
 std::optional<torch::Tensor> keypoints{};
 torch::Tensor keypoint_counts{};
 torch::Tensor proposals{};
};
PostprocessedSelection select_output_batch_fixed_size(
 const OutputTensors&, int64_t height, int64_t width, int64_t count, bool require_masks = false, PostprocessLane* lane = nullptr, bool retain_proposals = false,
 ml::runtime::AnalysisRankingWork* observation = nullptr);
// Complete concurrently live scratch: gathered logits, expanded logits, device
// bools, and host bools. Dense preview storage and encoded records are separate.
struct SelectedMaskCapacity final {
 std::array<std::size_t, 4U> bytes{};
 [[nodiscard]] static SelectedMaskCapacity Resolve(std::size_t count, std::size_t model_height, std::size_t model_width, std::size_t height, std::size_t width, std::size_t dtype_bytes) {
  const auto model_pixels = checked_prediction_extent(model_height, model_width, kMaximumPredictionTensorBytes);
  const auto pixels = checked_prediction_extent(height, width, kMaximumEncodedMaskPixels);
  const auto floating = [&](
                         std::size_t plane) { return checked_prediction_extent(count, checked_prediction_extent(plane, dtype_bytes, kMaximumPredictionTensorBytes), kMaximumPredictionTensorBytes); };
  const auto boolean = checked_prediction_extent(count, pixels, kMaximumPredictionTensorBytes);
  return {{floating(model_pixels), floating(pixels), boolean, boolean}};
 }
 [[nodiscard]] std::size_t Total() const {
  std::size_t result = 0U;
  for (const auto size : bytes) {
   if (size > std::numeric_limits<std::size_t>::max() - result) throw std::invalid_argument("RF-DETR mask scratch sum overflows");
   result += size;
  }
  return result;
 }
};
class SelectedMaskWorkspace final {
public:
 torch::Tensor Materialize(const torch::Tensor& logits, const torch::Tensor& query_indices, int64_t height, int64_t width);
 [[nodiscard]] SelectedMaskCapacity RetainedCapacity(std::size_t host_bytes) const;
 // The caller has completed the previous mask readback before trimming.
 void ResetSettled();

private:
 torch::Tensor gathered_, expanded_, masks_;
};
torch::Tensor materialize_selected_masks(const torch::Tensor& logits, const torch::Tensor& query_indices, int64_t height, int64_t width);
struct PostprocessedBatch {
 torch::Tensor scores;
 torch::Tensor labels;
 torch::Tensor boxes;
 std::optional<torch::Tensor> masks;
 torch::Tensor counts{};
 std::optional<torch::Tensor> keypoints{};
 [[nodiscard]] int64_t size() const { return scores.defined() ? scores.size(0) : 0; }
};
PostprocessedBatch postprocess_output_batch_fixed_size(const OutputTensors& outputs, int64_t target_height, int64_t target_width, int64_t num_select, PostprocessLane* lane = nullptr);
}  // namespace mmltk::backend::models::rfdetr
