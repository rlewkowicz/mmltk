#pragma once
#include <torch/torch.h>
#include <cstdint>

namespace mmltk::backend::models::rfdetr {
/// Controls how center-based conversion handles negative width and height.
enum class BoxExtentPolicy : std::uint8_t {
  /// Retains signed extents even when the resulting corners are reversed.
  Preserve,
  /// Clamps each negative extent to zero before forming the corresponding corners.
  ClampNonnegative,
};
/// Converts center, width and height to opposing corners, clamping negative extents by default.
[[nodiscard]] torch::Tensor box_cxcywh_to_xyxy(
    const torch::Tensor& boxes, BoxExtentPolicy extent_policy = BoxExtentPolicy::ClampNonnegative);
/// Returns all corner-box IoUs as an M by N matrix per identical leading index.
[[nodiscard]] torch::Tensor pairwise_box_iou(const torch::Tensor& boxes1,
                                             const torch::Tensor& boxes2);
/// Subtracts the unused fraction of the enclosing rectangle from each pairwise IoU.
[[nodiscard]] torch::Tensor pairwise_generalized_box_iou(const torch::Tensor& boxes1,
                                                         const torch::Tensor& boxes2);
/// Computes one IoU per corresponding pair of identically shaped corner-box tensors.
[[nodiscard]] torch::Tensor aligned_box_iou(const torch::Tensor& boxes1,
                                            const torch::Tensor& boxes2);
/// Returns generalized IoU elementwise and rejects mismatched box shapes.
[[nodiscard]] torch::Tensor aligned_generalized_box_iou(const torch::Tensor& boxes1,
                                                        const torch::Tensor& boxes2);
/// Requires a batch prefix shared by both box lists and keeps each group’s M by N comparisons
/// separate.
[[nodiscard]] torch::Tensor batched_pairwise_generalized_box_iou(const torch::Tensor& boxes1,
                                                                 const torch::Tensor& boxes2);
}  // namespace mmltk::backend::models::rfdetr
