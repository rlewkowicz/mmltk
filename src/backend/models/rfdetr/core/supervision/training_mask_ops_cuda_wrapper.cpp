#include <ATen/ATen.h>
#include <ATen/cuda/CUDAContext.h>
#include "pch_std.h"
#include "training_mask_ops_cuda.h"
#include "training_mask_ops_cuda_launch.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"

namespace mmltk::backend::models::rfdetr {
namespace {
/// Validates borrowed coordinate tensors in the context of a named CUDA sampling operation.
struct PointCoordinates {
  /// Borrows the coordinate tensor for the duration of input validation.
  const torch::Tensor& points;
  /// Supplies the operation label used to identify coordinate errors.
  const char* operation;

  /// Binds a tensor and diagnostic label and immediately checks CUDA residency.
  PointCoordinates(const torch::Tensor& tensor, const char* name)
      : points(tensor), operation(name) {
    TORCH_CHECK(points.is_cuda(), operation, " requires CUDA point_coords");
  }

  /// Requires float32 coordinate elements for the CUDA sampling kernels.
  void CheckType() const {
    TORCH_CHECK(points.scalar_type() == torch::kFloat32, operation,
                " expects float32 point_coords");
  }

  /// Requires rank-three coordinate pairs with a shared or input-matching batch axis.
  void CheckShape(int64_t batch, const char* input) const {
    TORCH_CHECK(points.dim() == 3 && points.size(2) == 2, operation,
                " expects point_coords shaped [N,P,2] or [1,P,2]");
    TORCH_CHECK(points.size(0) == 1 || points.size(0) == batch, operation,
                " point_coords batch must match ", input, " or be shared");
  }

  /// Rejects noncontiguous coordinate storage before exposing raw device pointers.
  void CheckContiguous() const {
    TORCH_CHECK(points.is_contiguous(), operation, " expects contiguous point_coords");
  }
};

/// Recognizes float32 inverse-transform rows of the canonical width with contiguous inner
/// coefficients.
bool inverse_layout(const torch::Tensor& transforms) {
  return transforms.scalar_type() == torch::kFloat32 && transforms.dim() == 2 &&
         transforms.size(1) == kAugmentationTransformSize && transforms.stride(1) == 1;
}
}  // namespace

torch::Tensor matcher_point_sample_cuda_forward(const torch::Tensor& input,
                                                const torch::Tensor& point_coords, bool nearest) {
  const auto input_sizes = input.sizes();
  const auto coord_sizes = point_coords.sizes();
  TORCH_CHECK(input.is_cuda(), "matcher_point_sample_cuda_forward requires CUDA input");
  const PointCoordinates coordinates(point_coords, "matcher_point_sample_cuda_forward");
  TORCH_CHECK(input.scalar_type() == torch::kFloat32,
              "matcher_point_sample_cuda_forward expects float32 input");
  coordinates.CheckType();
  TORCH_CHECK(input.dim() == 4, "matcher_point_sample_cuda_forward expects input shaped [N,C,H,W]");
  coordinates.CheckShape(input_sizes[0], "input");
  TORCH_CHECK(input.is_contiguous(), "matcher_point_sample_cuda_forward expects contiguous input");
  coordinates.CheckContiguous();
  auto output = at::empty({input_sizes[0], input_sizes[1], coord_sizes[1]},
                          input.options().dtype(torch::kFloat32));
  if (output.numel() == 0) {
    return output;
  }
  launch_matcher_point_sample_cuda(training_mask_ops_launch::MatcherPointSampleLaunch{
    .input = input.data_ptr<float>(),
    .coords = point_coords.data_ptr<float>(),
    .output = output.data_ptr<float>(),
    .batch_size = input_sizes[0],
    .coord_batches = coord_sizes[0],
    .channels = input_sizes[1],
    .height = input_sizes[2],
    .width = input_sizes[3],
    .point_count = coord_sizes[1],
    .nearest = nearest,
    .stream = at::cuda::getCurrentCUDAStream(),
  });
  return output;
}

torch::Tensor sample_packed_masks_cuda(const torch::Tensor& packed_mask_bits, const int64_t height,
                                       const int64_t width, const torch::Tensor& mask_indices,
                                       const torch::Tensor& point_coords) {
  return sample_packed_masks_cuda(packed_mask_bits, height, width, mask_indices, point_coords, {},
                                  {}, {}, {});
}

torch::Tensor sample_packed_masks_cuda(const torch::Tensor& packed_mask_bits, int64_t height,
                                       int64_t width, const torch::Tensor& mask_indices,
                                       const torch::Tensor& point_coords,
                                       const torch::Tensor& inverse_transforms,
                                       const torch::Tensor& occluder_mask_indices,
                                       const torch::Tensor& occluder_inverse_transforms,
                                       const torch::Tensor& erasure) {
  const auto packed_sizes = packed_mask_bits.sizes();
  const auto index_sizes = mask_indices.sizes();
  const auto coord_sizes = point_coords.sizes();
  TORCH_CHECK(packed_mask_bits.is_cuda(),
              "sample_packed_masks_cuda requires CUDA packed_mask_bits");
  TORCH_CHECK(mask_indices.is_cuda(), "sample_packed_masks_cuda requires CUDA mask_indices");
  const PointCoordinates coordinates(point_coords, "sample_packed_masks_cuda");
  TORCH_CHECK(packed_mask_bits.scalar_type() == torch::kInt64,
              "sample_packed_masks_cuda expects int64 packed_mask_bits");
  TORCH_CHECK(mask_indices.scalar_type() == torch::kInt64,
              "sample_packed_masks_cuda expects int64 mask_indices");
  coordinates.CheckType();
  TORCH_CHECK(packed_mask_bits.dim() == 2,
              "sample_packed_masks_cuda expects packed_mask_bits shaped [N,words]");
  TORCH_CHECK(mask_indices.dim() == 1, "sample_packed_masks_cuda expects 1D mask_indices");
  coordinates.CheckShape(index_sizes[0], "mask_indices");
  TORCH_CHECK(packed_mask_bits.is_contiguous(),
              "sample_packed_masks_cuda expects contiguous packed_mask_bits");
  TORCH_CHECK(mask_indices.is_contiguous(),
              "sample_packed_masks_cuda expects contiguous mask_indices");
  coordinates.CheckContiguous();
  const bool transformed = inverse_transforms.defined();
  if (erasure.defined()) {
    TORCH_CHECK(transformed, "sample_packed_masks_cuda requires transforms with spatial erasure");
    TORCH_CHECK(erasure.device() == packed_mask_bits.device() &&
                    erasure.scalar_type() == torch::kUInt8 && erasure.dim() == 2 &&
                    erasure.size(0) == packed_sizes[0] &&
                    erasure.size(1) == static_cast<int64_t>(sizeof(AugmentationSpatialErasure)) &&
                    erasure.is_contiguous(),
                "sample_packed_masks_cuda expects contiguous canonical erasure bytes per mask on "
                "its device");
  }
  const bool occluded = occluder_mask_indices.defined() || occluder_inverse_transforms.defined();
  TORCH_CHECK(occluder_mask_indices.defined() == occluder_inverse_transforms.defined(),
              "sample_packed_masks_cuda requires both occluder tensors or neither");
  TORCH_CHECK(!occluded || transformed,
              "sample_packed_masks_cuda requires base transforms when occluders are present");
  if (transformed) {
    TORCH_CHECK(inverse_transforms.is_cuda(), "sample_packed_masks_cuda requires CUDA transforms");
    TORCH_CHECK(inverse_layout(inverse_transforms),
                "sample_packed_masks_cuda expects inverse transforms shaped [N,6]");
    TORCH_CHECK(inverse_transforms.size(0) == packed_sizes[0],
                "sample_packed_masks_cuda transform count must match packed masks");
  }
  if (occluded) {
    TORCH_CHECK(occluder_mask_indices.is_cuda() && occluder_inverse_transforms.is_cuda(),
                "sample_packed_masks_cuda requires CUDA occluder tensors");
    TORCH_CHECK(occluder_mask_indices.scalar_type() == torch::kInt64 &&
                    occluder_mask_indices.dim() == 1 &&
                    occluder_mask_indices.size(0) == packed_sizes[0],
                "sample_packed_masks_cuda expects one int64 occluder index per mask");
    TORCH_CHECK(inverse_layout(occluder_inverse_transforms) &&
                    occluder_inverse_transforms.size(0) == packed_sizes[0],
                "sample_packed_masks_cuda expects occluder transforms shaped [N,6]");
  }
  auto output =
      at::empty({index_sizes[0], coord_sizes[1]}, point_coords.options().dtype(torch::kFloat32));
  if (output.numel() == 0) {
    return output;
  }
  launch_sample_packed_masks_cuda(training_mask_ops_launch::PackedMaskSampleLaunch{
    .packed_bits = packed_mask_bits.data_ptr<int64_t>(),
    .mask_indices = mask_indices.data_ptr<int64_t>(),
    .coords = point_coords.data_ptr<float>(),
    .inverse_transforms = transformed ? inverse_transforms.data_ptr<float>() : nullptr,
    .occluder_mask_indices = occluded ? occluder_mask_indices.data_ptr<int64_t>() : nullptr,
    .occluder_inverse_transforms =
        occluded ? occluder_inverse_transforms.data_ptr<float>() : nullptr,
    .erasure = erasure.defined() ? reinterpret_cast<const AugmentationSpatialErasure*>(
                                       erasure.data_ptr<std::uint8_t>())
                                 : nullptr,
    .output = output.data_ptr<float>(),
    .mask_count = index_sizes[0],
    .coord_batches = coord_sizes[0],
    .words_per_mask = packed_sizes[1],
    .height = height,
    .width = width,
    .point_count = coord_sizes[1],
    .transform_stride = transformed ? inverse_transforms.stride(0) : 0,
    .stream = at::cuda::getCurrentCUDAStream(),
  });
  return output;
}
}  // namespace mmltk::backend::models::rfdetr
