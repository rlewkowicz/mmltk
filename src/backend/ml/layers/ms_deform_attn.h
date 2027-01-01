#pragma once
#include <torch/types.h>
#include <cstdint>

namespace mmltk::backend::ml::layers {
/// Run attention on one GPU for float32, half or bfloat16 inputs with CPU int64 level metadata and
/// a positive batch step, returning the value dtype.
torch::Tensor ms_deform_attn_cuda_autograd(const torch::Tensor& value,
                                           const torch::Tensor& spatial_shapes,
                                           const torch::Tensor& level_start_index,
                                           const torch::Tensor& sampling_locations,
                                           const torch::Tensor& attention_weights,
                                           int64_t im2col_step);
/// Combine weighted per-level bilinear samples using zero padding and unaligned corners, returning
/// contiguous queries with flattened head channels.
torch::Tensor ms_deform_attn_reference(const torch::Tensor& value,
                                       const torch::Tensor& spatial_shapes,
                                       const torch::Tensor& sampling_locations,
                                       const torch::Tensor& attention_weights);
}  // namespace mmltk::backend::ml::layers
