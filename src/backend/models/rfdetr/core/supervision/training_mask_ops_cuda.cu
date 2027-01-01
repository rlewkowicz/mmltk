#include <c10/cuda/CUDAException.h>
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cuda_runtime.h>
#include "backend/imaging/sampling.h"
#include "training_mask_ops_cuda_launch.h"
#include "backend/models/rfdetr/augmentation/spatial_erasure.h"

namespace mmltk::backend::models::rfdetr {
namespace {
/// Maps normalized output positions through inverse affine transforms for mask lookup.
using mmltk::backend::imaging::sampling::affine_point;
/// Sets the thread count per linear point-sampling CUDA block to 256.
constexpr int kCudaThreads = 256;
using frameworks::gpu::launch::linear_blocks_for;
/// Computes interpolation neighbors and weights on each floating-point source axis.
using mmltk::backend::imaging::sampling::bilinear_axis;

/// Bounds a source coordinate to the interval from zero through the supplied last pixel.
__device__ float clamp_coord(float value, float limit) {
  return fminf(fmaxf(value, 0.0f), limit);
}

/// Reproduces the rounded unaligned grid-sample conversion from unit coordinates to source pixel
/// positions.
__device__ float grid_sample_source(float coord, int64_t size) {
  // Tensor normalization uses two separately rounded kernels. The CUDA
  // grid_sample kernel then contracts its own multiply/subtract into an FMA.
  const float grid = __fsub_rn(__fmul_rn(2.0f, coord), 1.0f);
  return __fmaf_rn(__fadd_rn(grid, 1.0f), static_cast<float>(size), -1.0f) * 0.5f;
}

/// Rounds a border-clamped source position to its nearest pixel index on device.
__device__ int64_t nearest_grid_sample_index(float coord, int64_t size) {
  return static_cast<int64_t>(
      nearbyintf(clamp_coord(grid_sample_source(coord, size), static_cast<float>(size - 1))));
}

/// Evaluates one image-channel-point tuple per thread using nearest or bilinear border sampling.
__global__ void matcher_point_sample_kernel(const float* input, const float* coords, float* output,
                                            int64_t batch_size, int64_t coord_batches,
                                            int64_t channels, int64_t height, int64_t width,
                                            int64_t point_count, bool nearest) {
  const int64_t index = static_cast<int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  const int64_t total = batch_size * channels * point_count;
  if (index >= total) {
    return;
  }
  const int64_t point_index = training_mask_ops_launch::point_index(index, point_count);
  const int64_t channel_index = (index / point_count) % channels;
  const int64_t batch_index = index / (channels * point_count);
  const int64_t coord_batch =
      training_mask_ops_launch::coord_batch_index(coord_batches, batch_index);
  const int64_t coord_offset =
      training_mask_ops_launch::coord_offset(coord_batch, point_index, point_count);
  const float coord_x = coords[coord_offset];
  const float coord_y = coords[coord_offset + 1];
  const int64_t input_base = (batch_index * channels + channel_index) * height * width;
  if (nearest) {
    const int64_t x = nearest_grid_sample_index(coord_x, width);
    const int64_t y = nearest_grid_sample_index(coord_y, height);
    output[index] = input[input_base + y * width + x];
    return;
  }
  const float x = clamp_coord(grid_sample_source(coord_x, width), static_cast<float>(width - 1));
  const float y = clamp_coord(grid_sample_source(coord_y, height), static_cast<float>(height - 1));
  const auto [x0, x1, wx] = bilinear_axis(x, static_cast<int64_t>(floorf(x)), width);
  const auto [y0, y1, wy] = bilinear_axis(y, static_cast<int64_t>(floorf(y)), height);
  const float v00 = input[input_base + y0 * width + x0];
  const float v01 = input[input_base + y0 * width + x1];
  const float v10 = input[input_base + y1 * width + x0];
  const float v11 = input[input_base + y1 * width + x1];
  output[index] = (1.0f - wx) * (1.0f - wy) * v00 + wx * (1.0f - wy) * v01 +
                  (1.0f - wx) * wy * v10 + wx * wy * v11;
}

/// Describes the selected mask and coordinate pair assigned to a CUDA thread. Threads past the last
/// sample in the final block are inactive.
struct MaskSampleSlot {
  /// Gives the flattened output position for this mask sample.
  int64_t index;
  /// Indexes the selected mask list before lookup of its physical source row.
  int64_t mask_slot;
  /// Identifies the x component of the chosen pair in the flattened coordinate tensor.
  int64_t coord_offset;
  /// Distinguishes valid work from excess threads at the end of a launch.
  bool active;
};

/// Decodes a thread’s masked point address while supporting a shared coordinate batch.
__device__ MaskSampleSlot resolve_mask_sample_slot(const int64_t mask_count,
                                                   const int64_t coord_batches,
                                                   const int64_t point_count) {
  const int64_t index = static_cast<int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  if (index >= mask_count * point_count) {
    return {index, 0, 0, false};
  }
  const int64_t point_index = training_mask_ops_launch::point_index(index, point_count);
  const int64_t mask_slot = training_mask_ops_launch::sample_index(index, point_count);
  const int64_t coord_batch = training_mask_ops_launch::coord_batch_index(coord_batches, mask_slot);
  return {index, mask_slot,
          training_mask_ops_launch::coord_offset(coord_batch, point_index, point_count), true};
}

/// Reads the nearest source bit from a 64-bit packed foreground word into a float sample.
__global__ void sample_packed_masks_kernel(const int64_t* packed_bits, const int64_t* mask_indices,
                                           const float* coords, float* output, int64_t mask_count,
                                           int64_t coord_batches, int64_t words_per_mask,
                                           int64_t height, int64_t width, int64_t point_count) {
  const MaskSampleSlot slot = resolve_mask_sample_slot(mask_count, coord_batches, point_count);
  if (!slot.active) {
    return;
  }
  const float coord_x = coords[slot.coord_offset];
  const float coord_y = coords[slot.coord_offset + 1];
  const int64_t x = nearest_grid_sample_index(coord_x, width);
  const int64_t y = nearest_grid_sample_index(coord_y, height);
  const int64_t pixel_index = y * width + x;
  const int64_t word_index = pixel_index / 64;
  const int64_t bit_index = pixel_index % 64;
  const int64_t mask_index = mask_indices[slot.mask_slot];
  const auto* words =
      reinterpret_cast<const unsigned long long*>(packed_bits + mask_index * words_per_mask);
  const unsigned long long word = words[word_index];
  output[slot.index] = static_cast<float>((word >> bit_index) & 1ULL);
}

/// Applies inverse geometry and removes erased, out-of-frame or occluded foreground samples.
__global__ void sample_transformed_packed_masks_kernel(
    const int64_t* packed_bits, const int64_t* mask_indices, const float* coords,
    const float* inverse_transforms, const int64_t* occluder_mask_indices,
    const float* occluder_inverse_transforms, const AugmentationSpatialErasure* erasure,
    float* output, int64_t mask_count, int64_t coord_batches, int64_t words_per_mask,
    int64_t height, int64_t width, int64_t point_count, int64_t transform_stride) {
  const MaskSampleSlot slot = resolve_mask_sample_slot(mask_count, coord_batches, point_count);
  if (!slot.active) {
    return;
  }
  const int64_t mask_index = mask_indices[slot.mask_slot];
  const float* transform = inverse_transforms + mask_index * transform_stride;
  const float output_x = coords[slot.coord_offset];
  const float output_y = coords[slot.coord_offset + 1];
  if (erasure != nullptr &&
      augment_math::erases_sample(erasure[mask_index], output_x, output_y, width, height)) {
    output[slot.index] = 0.0F;
    return;
  }
  const auto [coord_x, coord_y] = affine_point(transform, output_x, output_y);
  if (coord_x < 0.0F || coord_x > 1.0F || coord_y < 0.0F || coord_y > 1.0F) {
    output[slot.index] = 0.0F;
    return;
  }
  const int64_t x = nearest_grid_sample_index(coord_x, width);
  const int64_t y = nearest_grid_sample_index(coord_y, height);
  const int64_t pixel_index = y * width + x;
  const int64_t word_index = pixel_index / 64;
  const int64_t bit_index = pixel_index % 64;
  const auto* words =
      reinterpret_cast<const unsigned long long*>(packed_bits + mask_index * words_per_mask);
  if (((words[word_index] >> bit_index) & 1ULL) == 0ULL) {
    output[slot.index] = 0.0F;
    return;
  }
  if (occluder_mask_indices != nullptr && occluder_inverse_transforms != nullptr) {
    const int64_t occluder_index = occluder_mask_indices[mask_index];
    if (occluder_index >= 0) {
      const float* occluder_transform = occluder_inverse_transforms + mask_index * transform_stride;
      const auto [occluder_x, occluder_y] = affine_point(occluder_transform, output_x, output_y);
      if (occluder_x >= 0.0F && occluder_x <= 1.0F && occluder_y >= 0.0F && occluder_y <= 1.0F) {
        const int64_t occluder_pixel = nearest_grid_sample_index(occluder_y, height) * width +
                                       nearest_grid_sample_index(occluder_x, width);
        const auto* occluder_words = reinterpret_cast<const unsigned long long*>(
            packed_bits + occluder_index * words_per_mask);
        if (((occluder_words[occluder_pixel >> 6] >> (occluder_pixel & 63)) & 1ULL) != 0ULL) {
          output[slot.index] = 0.0F;
          return;
        }
      }
    }
  }
  output[slot.index] = 1.0F;
}
}  // namespace

void launch_matcher_point_sample_cuda(
    const training_mask_ops_launch::MatcherPointSampleLaunch& launch) {
  const auto shape = training_mask_ops_launch::make_linear_point_sample_shape(
      frameworks::gpu::launch::linear_item_count(launch.batch_size, launch.channels),
      launch.coord_batches, launch.point_count);
  matcher_point_sample_kernel<<<linear_blocks_for(shape.total, kCudaThreads), kCudaThreads, 0,
                                launch.stream>>>(
      launch.input, launch.coords, launch.output, launch.batch_size, launch.coord_batches,
      launch.channels, launch.height, launch.width, launch.point_count, launch.nearest);
  C10_CUDA_CHECK(cudaGetLastError());
}

void launch_sample_packed_masks_cuda(
    const training_mask_ops_launch::PackedMaskSampleLaunch& launch) {
  const auto shape = training_mask_ops_launch::make_linear_point_sample_shape(
      launch.mask_count, launch.coord_batches, launch.point_count);
  const auto blocks = linear_blocks_for(shape.total, kCudaThreads);
  if (launch.inverse_transforms != nullptr) {
    sample_transformed_packed_masks_kernel<<<blocks, kCudaThreads, 0, launch.stream>>>(
        launch.packed_bits, launch.mask_indices, launch.coords, launch.inverse_transforms,
        launch.occluder_mask_indices, launch.occluder_inverse_transforms, launch.erasure,
        launch.output, launch.mask_count, launch.coord_batches, launch.words_per_mask,
        launch.height, launch.width, launch.point_count, launch.transform_stride);
  } else {
    sample_packed_masks_kernel<<<blocks, kCudaThreads, 0, launch.stream>>>(
        launch.packed_bits, launch.mask_indices, launch.coords, launch.output, launch.mask_count,
        launch.coord_batches, launch.words_per_mask, launch.height, launch.width,
        launch.point_count);
  }
  C10_CUDA_CHECK(cudaGetLastError());
}
}  // namespace mmltk::backend::models::rfdetr
