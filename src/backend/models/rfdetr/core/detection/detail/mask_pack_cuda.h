#pragma once
#include <torch/types.h>

namespace mmltk::backend::models::rfdetr {
/// Packs CUDA boolean masks into caller-provided storage for bitwise mask comparisons.
void pack_bool_masks_cuda_into(const torch::Tensor& masks, torch::Tensor& packed_masks);
}  // namespace mmltk::backend::models::rfdetr
