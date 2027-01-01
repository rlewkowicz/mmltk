#pragma once
#include <torch/torch.h>
#include <vector>

/// Provides multiscale deformable attention through tensor operations and CUDA kernels.
namespace mmltk::backend::ml::layers {
/// Process contiguous float32 tensors on one GPU with contiguous CPU int64 layout metadata, one to
/// sixteen levels and a positive batch step.
torch::Tensor ms_deform_attn_cuda_forward(const torch::Tensor& value,
                                          const torch::Tensor& spatial_shapes,
                                          const torch::Tensor& level_start_index,
                                          const torch::Tensor& sampling_locations,
                                          const torch::Tensor& attention_weights,
                                          int64_t im2col_step);
/// Require a contiguous float32 gradient matching the flattened query output on the input device
/// and return value, location and weight gradients in order.
std::vector<torch::Tensor> ms_deform_attn_cuda_backward(
    const torch::Tensor& value, const torch::Tensor& spatial_shapes,
    const torch::Tensor& level_start_index, const torch::Tensor& sampling_locations,
    const torch::Tensor& attention_weights, const torch::Tensor& grad_output, int64_t im2col_step);
}  // namespace mmltk::backend::ml::layers
