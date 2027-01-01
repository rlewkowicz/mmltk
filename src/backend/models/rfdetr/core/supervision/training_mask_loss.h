#pragma once
#include <torch/torch.h>
#include <torch/nn/functional/vision.h>
#include <cstdint>
#include <optional>
#include "backend/models/rfdetr/core/detection_types.h"
#include "backend/models/rfdetr/core/detection/detail/detection_sampling.h"

namespace mmltk::backend::models::rfdetr {
/// Borrows required packed segmentation targets and reports their absence with the caller’s
/// context.
const PackedTargetMasks& require_target_masks(const PreparedTargets& targets, const char* context);
/// Checks a two-dimensional int64 inventory for positive pixel dimensions and sufficient words per
/// mask.
void validate_packed_mask_extent(const PackedTargetMasks& masks, const char* context);
/// Accepts an exact float32 batch of coordinate pairs on the selected device or generates uniform
/// draws when undefined.
torch::Tensor mask_coordinates(const torch::Tensor& supplied, int64_t batch, int64_t count,
                               const torch::Device& device);
/// Samples selected packed masks from shared or per-mask coordinates on one device, requiring CUDA
/// for augmentation transforms.
torch::Tensor sample_target_masks(const PackedTargetMasks& masks, const torch::Tensor& indices,
                                  const torch::Tensor& coordinates, const char* context);
/// Samples unit-square locations using border padding and unaligned corners, preserving a flat
/// point axis for point lists.
torch::Tensor point_sample(
    const torch::Tensor& input, const torch::Tensor& coordinates,
    torch::nn::functional::GridSampleFuncOptions::mode_t mode = torch::kBilinear);
/// Computes binary cross-entropy directly from logits with no reduction.
torch::Tensor binary_cross_entropy_with_logits_none(const torch::Tensor& inputs,
                                                    const torch::Tensor& targets);
/// Sums per-mask mean cross-entropy over valid rows and divides by the supplied normalizer.
torch::Tensor sigmoid_ce_loss(const torch::Tensor& inputs, const torch::Tensor& targets,
                              const torch::Tensor& count, bool traced,
                              const torch::Tensor& valid = {});
/// Sums smoothed sigmoid Dice penalties over valid masks and divides by the supplied normalizer.
torch::Tensor dice_loss(const torch::Tensor& inputs, const torch::Tensor& targets,
                        const torch::Tensor& count, bool traced, const torch::Tensor& valid = {});
/// Computes all query-target Dice costs from shared sample points using optional tracing.
torch::Tensor batch_dice_loss(const torch::Tensor& inputs, const torch::Tensor& targets,
                              bool traced);
/// Returns pairwise mean sigmoid cross-entropy costs using positive and negative point
/// contractions.
torch::Tensor batch_sigmoid_ce_loss(const torch::Tensor& inputs, const torch::Tensor& targets,
                                    bool traced);
// Direct reconstruction materializes only selected queries before bilinear
// sampling. Pairwise matching deliberately uses a different operation order.
/// Returns an empty mask stack with the spatial factor’s resolution, device and dtype.
torch::Tensor empty_sparse_pred_masks(const SparsePredMasks& sparse);
/// Projects only one image’s selected query rows and requires a one-dimensional index list.
torch::Tensor matched_sparse_pred_masks_for_batch(const SparsePredMasks& sparse,
                                                  int64_t batch_index,
                                                  const torch::Tensor& query_indices);
/// Returns integer spatial area divided by a positive ratio after validating extents and overflow.
int64_t mask_sample_count(const torch::Tensor& spatial, int64_t ratio);
/// Returns the greater of mask height and integer pixel area divided by the positive sample ratio.
int64_t direct_mask_point_count(const torch::Tensor& masks, int64_t ratio);

/// Controls only missing direct mask draws with separate random streams for candidates and
/// remainder.
struct DirectMaskRandomSeeds {
  /// Seeds the oversampled pool used to rank uncertain coordinates.
  std::uint64_t candidates;
  /// Seeds uniform points appended after uncertainty selection.
  std::uint64_t remainder;
  /// Supplies optional semantic row identities for draw stability across reordered physical
  /// storage.
  torch::Tensor rows{};
};

/// Chooses coordinates without gradients and returns differentiable bilinear logits with aligned
/// categorical target samples.
DirectMaskSamples sample_direct_masks(const torch::Tensor& masks, const PreparedTargets& targets,
                                      const torch::Tensor& indices, int64_t ratio,
                                      const LayerMaskSamples& samples,
                                      std::optional<DirectMaskRandomSeeds> seeds = std::nullopt);

/// Shares one uniform coordinate draw across query and target operands for a layer’s pairwise mask
/// objective.
struct PairwiseMaskSamples {
  /// Contains differentiable image features indexed by batch, channel and sampled point.
  torch::Tensor spatial;
  /// Contains differentiable mask scores indexed by batch, query and sampled point.
  torch::Tensor logits;
  /// Contains detached target values indexed by image, padded target and point, with invalid rows
  /// zeroed.
  torch::Tensor targets;
};

/// Requires sparse mask factors and samples spatial features before query contraction using common
/// target coordinates.
PairwiseMaskSamples sample_pairwise_masks(const OutputLayer& layer, const PreparedTargets& targets,
                                          const torch::Tensor& indices, const torch::Tensor& valid,
                                          int64_t point_ratio,
                                          const torch::Tensor& coordinates = {},
                                          std::optional<std::uint64_t> sampling_key = std::nullopt);
}  // namespace mmltk::backend::models::rfdetr
