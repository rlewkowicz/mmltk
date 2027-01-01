#pragma once
#include <torch/types.h>

/// Exposes CUDA overlap matrices for pairs of box collections.
namespace mmltk::backend::ml::ops {
/// Return the pairwise IoU matrix for contiguous four-column float32 or float64 corner boxes of one
/// dtype on one GPU, with pair count fitting a signed int.
[[nodiscard]] torch::Tensor box_iou_cuda(const torch::Tensor& boxes1, const torch::Tensor& boxes2);
/// Compute generalized IoU on one GPU for contiguous four-column corner boxes of matching float32
/// or float64 type, requiring a signed-int pair count.
[[nodiscard]] torch::Tensor generalized_box_iou_cuda(const torch::Tensor& boxes1,
                                                     const torch::Tensor& boxes2);
}  // namespace mmltk::backend::ml::ops
