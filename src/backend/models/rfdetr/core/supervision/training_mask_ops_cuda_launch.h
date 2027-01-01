#pragma once
#include "common/types/cuda_qualifiers.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cuda_runtime.h>
#include <cstdint>
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"

namespace mmltk::backend::models::rfdetr {
/// Defines the shared indexing rules and borrowed launch descriptors for CUDA training mask
/// sampling.
namespace training_mask_ops_launch {
/// Describes the flattened sampling workload and coordinate broadcast extent.
struct LinearPointSampleShape {
  /// Counts sample rows, including independent channel rows for dense features.
  std::int64_t sample_count = 0;
  /// Specifies the number of coordinate pairs evaluated per row.
  std::int64_t point_count = 0;
  /// Distinguishes one shared point set from independently supplied coordinate batches.
  std::int64_t coord_batches = 0;
  /// Counts output elements in the flattened launch domain.
  std::int64_t total = 0;
};

/// Forms a checked linear sample count while preserving coordinate batching metadata.
[[nodiscard]] inline LinearPointSampleShape make_linear_point_sample_shape(
    const std::int64_t sample_count, const std::int64_t coord_batches,
    const std::int64_t point_count) {
  return LinearPointSampleShape{
    sample_count, point_count, coord_batches,
    frameworks::gpu::launch::linear_item_count(sample_count, point_count)};
}

/// Extracts the zero-based point within a row using the positive point count.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ std::int64_t point_index(
    const std::int64_t index, const std::int64_t point_count) {
  return index % point_count;
}

/// Recovers the sample row from a flattened index and its positive point count.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ std::int64_t sample_index(
    const std::int64_t index, const std::int64_t point_count) {
  return index / point_count;
}

/// Selects row zero for broadcast coordinates or the caller’s sample row otherwise.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ std::int64_t coord_batch_index(
    const std::int64_t coord_batches, const std::int64_t sample_index) {
  return coord_batches == 1 ? 0 : sample_index;
}

/// Returns the float offset of the x component for a given coordinate batch and point.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ std::int64_t coord_offset(
    const std::int64_t coord_batch, const std::int64_t point_index,
    const std::int64_t point_count) {
  return (coord_batch * point_count + point_index) * 2;
}

/// Borrows dense feature and sample buffers through completion on the specified CUDA stream.
struct MatcherPointSampleLaunch {
  /// Points to contiguous float32 features in batch, channel, height and width order.
  const float* input = nullptr;
  /// Points to normalized x and y pairs shared across channels.
  const float* coords = nullptr;
  /// Receives one float per image, channel and requested location.
  float* output = nullptr;
  /// Counts images in the dense input tensor.
  int64_t batch_size = 0;
  /// Specifies one shared coordinate set or one per input image.
  int64_t coord_batches = 0;
  /// Counts independently sampled feature planes per image.
  int64_t channels = 0;
  /// Sets the source feature height in pixels for grid conversion.
  int64_t height = 0;
  /// Sets the source feature width in pixels for grid conversion.
  int64_t width = 0;
  /// Gives the requested sample locations per channel plane.
  int64_t point_count = 0;
  /// Chooses nearest sampling when true and bilinear interpolation otherwise.
  bool nearest = false;
  /// Orders dense sampling with the producer and later consumers of its borrowed buffers.
  cudaStream_t stream = nullptr;
};

/// Describes selected packed mask rows and optional augmentation data borrowed by a CUDA sampling
/// launch.
struct PackedMaskSampleLaunch {
  /// Points to the physical foreground inventory arranged in 64-bit words.
  const int64_t* packed_bits = nullptr;
  /// Maps each output sample row to a valid physical mask row.
  const int64_t* mask_indices = nullptr;
  /// Points to normalized output coordinates for shared or per-mask draws.
  const float* coords = nullptr;
  /// Provides optional per-mask inverse affine rows and selects transformed sampling when present.
  const float* inverse_transforms = nullptr;
  /// Maps physical targets to their occluders, with negative values indicating none.
  const int64_t* occluder_mask_indices = nullptr;
  /// Supplies inverse coordinates into the corresponding occluder for each transformed target.
  const float* occluder_inverse_transforms = nullptr;
  /// Points to optional canonical erasure records indexed by physical target row.
  const AugmentationSpatialErasure* erasure = nullptr;
  /// Receives zero or one as a float for every selected mask and point.
  float* output = nullptr;
  /// Counts selected masks independently of the physical inventory size.
  int64_t mask_count = 0;
  /// Selects broadcast or per-selected-mask coordinate addressing.
  int64_t coord_batches = 0;
  /// Specifies the physical mask row stride in 64-bit words.
  int64_t words_per_mask = 0;
  /// Gives the source mask row count in pixels for inverse lookup.
  int64_t height = 0;
  /// Gives the pixel width used to flatten mask coordinates into bit indices.
  int64_t width = 0;
  /// Determines how many foreground decisions each selected mask produces.
  int64_t point_count = 0;
  /// Gives the spacing in float elements between inverse-transform rows.
  int64_t transform_stride = 0;
  /// Carries the stream that must finish before releasing any packet buffers.
  cudaStream_t stream = nullptr;
};
}  // namespace training_mask_ops_launch

/// Enqueues dense point sampling for the descriptor’s checked workload and reports CUDA launch
/// errors. Callers initialize named descriptor fields.
void launch_matcher_point_sample_cuda(
    const training_mask_ops_launch::MatcherPointSampleLaunch& launch);
/// Dispatches direct or transformed packed sampling on the requested stream and checks the launch
/// status.
void launch_sample_packed_masks_cuda(
    const training_mask_ops_launch::PackedMaskSampleLaunch& launch);
}  // namespace mmltk::backend::models::rfdetr
