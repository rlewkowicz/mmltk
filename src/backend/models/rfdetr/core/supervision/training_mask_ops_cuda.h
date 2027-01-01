#pragma once
#include <torch/torch.h>

namespace mmltk::backend::models::rfdetr {
/// Samples contiguous float32 CUDA feature maps using shared or per-image normalized coordinate
/// pairs.
torch::Tensor matcher_point_sample_cuda_forward(const torch::Tensor& input,
                                                const torch::Tensor& point_coords, bool nearest);
/// Returns float samples for selected packed CUDA mask rows without geometric augmentation.
torch::Tensor sample_packed_masks_cuda(const torch::Tensor& packed_mask_bits, int64_t height,
                                       int64_t width, const torch::Tensor& mask_indices,
                                       const torch::Tensor& point_coords);
/// Samples packed masks with optional transforms, requiring base transforms for erasure or
/// occlusion and paired occluder indices and transforms.
torch::Tensor sample_packed_masks_cuda(const torch::Tensor& packed_mask_bits, int64_t height,
                                       int64_t width, const torch::Tensor& mask_indices,
                                       const torch::Tensor& point_coords,
                                       const torch::Tensor& inverse_transforms,
                                       const torch::Tensor& occluder_mask_indices,
                                       const torch::Tensor& occluder_inverse_transforms,
                                       const torch::Tensor& erasure);
}  // namespace mmltk::backend::models::rfdetr
