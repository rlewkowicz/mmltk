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
#include "backend/models/rfdetr/contract/prediction_limits.h"
#include "backend/models/rfdetr/contract/postprocess_selection.h"
#include "class_layout.h"
#include "keypoint_layout.h"
#include "detection_types.h"
#include <torch/types.h>

namespace mmltk::backend::ml::runtime {
struct AnalysisRankingWork;
}

namespace mmltk::backend::models::rfdetr {
/// Updates coordinates in place and applies the inverse Jacobian to precision, requiring positive
/// finite scales and finite offsets. Transform coordinates and precision together exactly once from
/// normalized model space to the pixel canvas. Clipping is independent of corner order.
void map_prediction_keypoints_(const torch::Tensor&, double scale_x, double scale_y,
                               double offset_x = 0, double offset_y = 0);
/// Clamps each corner independently to ordered pixel limits without changing corner order and
/// rejects reversed bounds.
void clip_prediction_boxes_(const torch::Tensor& boxes, double left, double top, double right,
                            double bottom);

namespace detail {
/// Reuses a corner scale until target dimensions, device or producer stream change.
class FixedBoxScale final {
public:
  /// Returns a float32 width-height-width-height scale without rewriting tensors still used by
  /// queued work.
  [[nodiscard]] torch::Tensor Resolve(const torch::Tensor& boxes, int64_t height, int64_t width);

  /// Borrows the currently cached scale handle, undefined before first resolution.
  [[nodiscard]] const torch::Tensor& retained() const noexcept { return scale_; }

private:
  /// Keeps the most recently constructed broadcastable corner scale.
  torch::Tensor scale_;
  /// Restricts scale reuse to its creating CUDA stream.
  cudaStream_t stream_ = nullptr;
  /// Records the target pixel height represented by the cached scale.
  int64_t height_ = 0;
  /// Records the target pixel width represented by the cached scale.
  int64_t width_ = 0;
};
}  // namespace detail

/// Retains class mappings, ranking scratch and coordinate caches for one postprocessing lane.
class PostprocessLane final {
public:
  /// Requires an executable class layout and accepts an optional selection algorithm preference.
  explicit PostprocessLane(std::shared_ptr<const ResolvedClassLayout> layout,
                           std::optional<PostprocessSelectionMethod> method = {})
      : layout_(std::move(layout)), method_(method) {
    layout_->require_execution();
  }

  /// Returns descending indices for float32 rows with stable tie order and requires k between zero
  /// and row width.
  [[nodiscard]] torch::Tensor Rank(const torch::Tensor& probabilities, std::int64_t k,
                                   ml::runtime::AnalysisRankingWork* observation);

  /// Counts bytes retained by the eager ranking key allocation, excluding capture-private keys.
  [[nodiscard]] std::size_t RetainedRankingBytes() const {
    return keys_.defined() ? keys_.storage().nbytes() : 0;
  }

  /// Materializes physical class references for the requested device and current stream.
  void Prepare(const torch::Device& device);
  /// Returns the supplied rank-three logits after checking the physical classifier width.
  [[nodiscard]] torch::Tensor ValidateLogits(const torch::Tensor& logits) const;
  /// Maps physical indices to class references on the prepared device and stream and rejects
  /// mismatched lane use.
  [[nodiscard]] torch::Tensor References(const torch::Tensor& physical_indices) const;
  /// Reuses an active joint mask only for the same counts, device and current stream.
  [[nodiscard]] torch::Tensor KeypointMask(const KeypointTensorLayout&, const torch::Device&);
  /// Returns a retained read-only scale for converting normalized corners to pixels on the calling
  /// stream.
  [[nodiscard]] torch::Tensor BoxScale(const torch::Tensor& boxes, int64_t height, int64_t width);

  /// Borrows the cached scale handle for its preparation stream, requiring a copy for use beyond
  /// replacement or lane destruction.
  [[nodiscard]] const torch::Tensor& RetainedBoxScale() const noexcept {
    return box_scale_.retained();
  }

  /// Counts physical classifier slots admitted for returned predictions.
  [[nodiscard]] std::size_t eligible_count() const noexcept { return layout_->eligible_count(); }

private:
  /// Keeps class interpretation and selection eligibility stable for this lane.
  std::shared_ptr<const ResolvedClassLayout> layout_;
  /// Enables bounded CUDA selection when requested and supported, otherwise retaining stable
  /// sorting.
  std::optional<PostprocessSelectionMethod> method_;
  /// Holds reusable int64 ranking keys for eager CUDA operations only.
  torch::Tensor keys_;
  /// Identifies the stream allowed to reuse the current eager ranking buffer.
  cudaStream_t key_stream_{};
  /// Maps logit columns to external labels, including negative references for excluded positions.
  torch::Tensor references_;
  /// Retains the boolean active-joint table for the current physical pose schema.
  torch::Tensor keypoint_mask_;
  /// Records the class counts used to build the retained joint table.
  std::vector<std::uint16_t> keypoint_counts_;
  /// Prevents reuse of joint mask storage across unrelated CUDA streams.
  cudaStream_t keypoint_stream_ = nullptr;
  /// Associates the class-reference table with the stream used for its preparation.
  cudaStream_t prepared_stream_ = nullptr;
  /// Caches a single pixel scale for this lane’s most recent geometry.
  detail::FixedBoxScale box_scale_;
};

/// Retains ranked predictions and source-query links so mask expansion can be deferred. Device
/// counts delimit the valid prefix. Selection keeps mask logits at model resolution.
struct PostprocessedSelection {
  /// Holds ranked sigmoid confidences with optional pose uncertainty adjustment.
  torch::Tensor scores{};
  /// Carries selected physical or remapped class references, with excluded entries beyond each
  /// valid prefix.
  torch::Tensor labels{};
  /// Contains selected pixel corners clipped to the target image extent.
  torch::Tensor boxes{};
  /// Identifies the source query for each retained score and deferred mask gather.
  torch::Tensor query_indices{};
  /// Keeps the original query-aligned mask logits when available, before resizing or thresholding.
  std::optional<torch::Tensor> mask_logits{};
  /// Gives each image’s valid prefix length after class eligibility filtering.
  torch::Tensor counts{};
  /// Stores selected joint packets in target pixels with NaN precision channels for inactive
  /// joints.
  std::optional<torch::Tensor> keypoints{};
  /// Counts active joints for each selected physical class when pose packets are present.
  torch::Tensor keypoint_counts{};
  /// Retains selected pixel boxes before clipping only when requested.
  torch::Tensor proposals{};
};

/// Ranks a nonnegative number of candidates per image, preserves valid prefixes and rejects missing
/// required masks or incompatible task tensors.
PostprocessedSelection select_output_batch_fixed_size(
    const OutputTensors&, int64_t height, int64_t width, int64_t count, bool require_masks = false,
    PostprocessLane* lane = nullptr, bool retain_proposals = false,
    ml::runtime::AnalysisRankingWork* observation = nullptr);

/// Accounts separately for selected logits, upsampled values and device and host mask storage.
struct SelectedMaskCapacity final {
  /// Lists byte counts for gathered logits, resized logits, boolean masks and host masks in that
  /// order.
  std::array<std::size_t, 4U> bytes{};

  /// Requires positive extents and dtype size and bounds each concurrent buffer to one GiB before
  /// returning byte counts.
  [[nodiscard]] static SelectedMaskCapacity Resolve(std::size_t count, std::size_t model_height,
                                                    std::size_t model_width, std::size_t height,
                                                    std::size_t width, std::size_t dtype_bytes) {
    const auto model_pixels =
        checked_prediction_extent(model_height, model_width, kMaximumPredictionTensorBytes);
    const auto pixels = checked_prediction_extent(height, width, kMaximumEncodedMaskPixels);
    const auto floating = [&](std::size_t plane) {
      return checked_prediction_extent(
          count, checked_prediction_extent(plane, dtype_bytes, kMaximumPredictionTensorBytes),
          kMaximumPredictionTensorBytes);
    };
    const auto boolean = checked_prediction_extent(count, pixels, kMaximumPredictionTensorBytes);
    return {{floating(model_pixels), floating(pixels), boolean, boolean}};
  }

  /// Sums all four storage requirements and rejects byte-count overflow.
  [[nodiscard]] std::size_t Total() const {
    std::size_t result = 0U;
    for (const auto size : bytes) {
      if (size > std::numeric_limits<std::size_t>::max() - result)
        throw std::invalid_argument("RF-DETR mask scratch sum overflows");
      result += size;
    }
    return result;
  }
};

/// Reuses mask gather, interpolation and threshold storage across ordered postprocessing calls.
class SelectedMaskWorkspace final {
public:
  /// Returns a reusable boolean view after bilinear resizing and a strict positive-logit test,
  /// valid until workspace reuse.
  torch::Tensor Materialize(const torch::Tensor& logits, const torch::Tensor& query_indices,
                            int64_t height, int64_t width);
  /// Reports allocated tensor bytes together with the supplied host mask allocation size.
  [[nodiscard]] SelectedMaskCapacity RetainedCapacity(std::size_t host_bytes) const;
  /// Drops retained scratch after the caller has settled all outstanding uses.
  void ResetSettled();

private:
  /// Stores selected model-resolution logits in batch and selection order.
  torch::Tensor gathered_;
  /// Holds bilinearly upsampled prediction planes at target resolution.
  torch::Tensor expanded_;
  /// Holds boolean threshold results backing the returned mask view.
  torch::Tensor masks_;
};

/// Materializes only indexed queries into independently retained boolean masks at the requested
/// pixel resolution.
torch::Tensor materialize_selected_masks(const torch::Tensor& logits,
                                         const torch::Tensor& query_indices, int64_t height,
                                         int64_t width);

/// Groups fixed-width detections with optional fully materialized masks or joint packets.
struct PostprocessedBatch {
  /// Provides one confidence per ranked output position and image.
  torch::Tensor scores;
  /// Provides aligned class references in the selected lane’s label domain.
  torch::Tensor labels;
  /// Stores clipped pixel corners for each returned detection.
  torch::Tensor boxes;
  /// Holds optional boolean foreground planes resized to the common output resolution.
  std::optional<torch::Tensor> masks;
  /// Identifies how many leading entries in each padded result row are eligible.
  torch::Tensor counts{};
  /// Carries decoded pose packets aligned with the returned detections when available.
  std::optional<torch::Tensor> keypoints{};

  /// Returns the number of image rows or zero if no score tensor is defined.
  [[nodiscard]] int64_t size() const { return scores.defined() ? scores.size(0) : 0; }
};

/// Selects fixed-resolution detections and materializes requested output geometry including any
/// available segmentation masks.
PostprocessedBatch postprocess_output_batch_fixed_size(const OutputTensors& outputs,
                                                       int64_t target_height, int64_t target_width,
                                                       int64_t num_select,
                                                       PostprocessLane* lane = nullptr);
}  // namespace mmltk::backend::models::rfdetr
