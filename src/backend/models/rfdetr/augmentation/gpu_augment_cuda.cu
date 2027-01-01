#include "backend/imaging/sampling.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cuda_bf16.h>
#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <cmath>
#include <cstdint>
#include "gpu_augment_types.h"
#include "gpu_augment_cuda.h"
#include "detail/gpu_augment_cuda_launch.h"
#include "detail/gpu_augment_plan_math.h"
#include "frameworks/gpu/cuda/cuda_error.h"

namespace mmltk::backend::models::rfdetr {
/// Converts failed CUDA launch status into an operation-specific exception.
using mmltk::frameworks::gpu::ensure_cuda_ok;

namespace {
namespace sampling = mmltk::backend::imaging::sampling;
/// Number of CUDA threads per image processing block.
constexpr int kThreads = 256;
/// Shares unit-range clipping with host effect planning.
using augment_math::clamp01;
/// Uses the same keyed counter draws as host augmentation planning.
using augment_math::uniform01;
/// Addresses staged image effects using the planner's float offsets.
using enum augment_math::ParameterIndex;
/// Rounds partially occupied groups or packed mask words up to whole units.
using frameworks::gpu::launch::ceil_div;
/// Sizes a one-dimensional CUDA grid for the requested element count.
using frameworks::gpu::launch::linear_blocks_for;
/// Combines batch and image extents into a linear work count.
using frameworks::gpu::launch::linear_item_count;

/// Sizes the grid for scalar remapping or groups of four adjacent pixels.
unsigned augmentation_blocks(std::int64_t batch_size, int height, int width, bool remap) noexcept {
  const auto work_per_row = remap ? width : ceil_div(width, 4);
  return linear_blocks_for<unsigned>(linear_item_count(batch_size, height, work_per_row), kThreads);
}

/// Identifies the first lane of a four-pixel group within an image or channel plane.
struct PackedThreadCoordinate {
  /// Column of the first lane, always a multiple of four.
  int x = 0;
  /// Zero-based pixel row within the selected plane.
  int y = 0;
  /// Logical image or channel-plane number for this group.
  std::int64_t plane = 0;
};

/// Decodes a linear thread into four adjacent columns and rejects out-of-grid work.
__device__ __forceinline__ bool packed_thread_coordinate(const std::int64_t planes,
                                                         const int height, const int width,
                                                         PackedThreadCoordinate& coordinate) {
  const int groups_per_row = ceil_div(width, 4);
  const std::int64_t group_index = static_cast<std::int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  const std::int64_t total_groups = planes * static_cast<std::int64_t>(height) * groups_per_row;
  if (groups_per_row == 0 || height <= 0 || group_index >= total_groups)
    return false;
  const std::int64_t row_index = group_index / groups_per_row;
  coordinate.x = static_cast<int>(group_index % groups_per_row) * 4;
  coordinate.y = static_cast<int>(row_index % height);
  coordinate.plane = row_index / height;
  return true;
}

/// Exposes one host RGB mean as a device-usable scalar constant.
template <int Channel>
constexpr float kChannelMean = kModelRgbMean[Channel];
/// Exposes one host RGB standard deviation as a device-usable scalar constant.
template <int Channel>
constexpr float kChannelStd = kModelRgbStd[Channel];

/// Selects the model mean for an RGB channel index.
__device__ __forceinline__ float channel_mean(const int channel) {
  if (channel == 0)
    return kChannelMean<0>;
  if (channel == 1)
    return kChannelMean<1>;
  return kChannelMean<2>;
}

/// Selects the model standard deviation for an RGB channel index.
__device__ __forceinline__ float channel_std(const int channel) {
  if (channel == 0)
    return kChannelStd<0>;
  if (channel == 1)
    return kChannelStd<1>;
  return kChannelStd<2>;
}

/// Standardizes a unit-range channel and converts it to the selected output precision.
template <typename Output>
__device__ __forceinline__ Output normalized_output(const float value, const int channel);
/// Produces typed zero for inactive batch rows.
template <typename Output>
__device__ __forceinline__ Output zero_output();

/// Computes a single-precision deviation in model standard-deviation units.
template <>
__device__ __forceinline__ float normalized_output<float>(const float value, const int channel) {
  return (value - channel_mean(channel)) / channel_std(channel);
}

/// Supplies single-precision zero for padded output.
template <>
__device__ __forceinline__ float zero_output<float>() {
  return 0.0F;
}

/// Rounds a standardized channel to IEEE half precision.
template <>
__device__ __forceinline__ __half normalized_output<__half>(const float value, const int channel) {
  return __float2half_rn((value - channel_mean(channel)) / channel_std(channel));
}

/// Supplies half-precision zero for padded output.
template <>
__device__ __forceinline__ __half zero_output<__half>() {
  return __float2half_rn(0.0F);
}

/// Rounds a standardized channel to bfloat16.
template <>
__device__ __forceinline__ __nv_bfloat16 normalized_output<__nv_bfloat16>(const float value,
                                                                          const int channel) {
  return __float2bfloat16_rn((value - channel_mean(channel)) / channel_std(channel));
}

/// Supplies bfloat16 zero for padded output.
template <>
__device__ __forceinline__ __nv_bfloat16 zero_output<__nv_bfloat16>() {
  return __float2bfloat16_rn(0.0F);
}

/// Normalizes active planar RGB groups and writes zero to inactive rows, handling a partial
/// four-lane tail.
template <typename Output>
__global__ void normalize_images_kernel(const float* input, Output* output,
                                        const std::int64_t active_batch_size,
                                        const std::int64_t output_batch_size, const int height,
                                        const int width, data::CompiledSlice slice) {
  PackedThreadCoordinate coordinate;
  if (!packed_thread_coordinate(output_batch_size * 3, height, width, coordinate))
    return;
  const int channel = static_cast<int>(coordinate.plane % 3);
  const std::int64_t image = coordinate.plane / 3;
  const int x = coordinate.x, row = coordinate.y;
  const std::int64_t offset =
      ((image * 3 + channel) * height + row) * static_cast<std::int64_t>(width) + x;
  const bool active = image < active_batch_size;
  float4 values{};
  if (active) {
    if ((width & 3) == 0 && x + 3 < width) {
      values = slice.bytes ? *reinterpret_cast<const float4*>(
                                 slice.at(static_cast<unsigned>(offset * sizeof(float))))
                           : *reinterpret_cast<const float4*>(input + offset);
    } else {
      auto* lanes = reinterpret_cast<float*>(&values);
#pragma unroll
      for (int lane = 0; lane < 4; ++lane) {
        if (x + lane < width) {
          lanes[lane] = slice.bytes ? slice.pixel(static_cast<unsigned>(offset + lane))
                                    : input[offset + lane];
        }
      }
    }
  }
  const auto* input_values = reinterpret_cast<const float*>(&values);
#pragma unroll
  for (int lane = 0; lane < 4; ++lane) {
    if (x + lane >= width) {
      break;
    }
    output[offset + lane] =
        active ? normalized_output<Output>(input_values[lane], channel) : zero_output<Output>();
  }
}

/// Centers the sum of four consecutive deterministic uniform draws around zero.
__device__ __forceinline__ float approximate_gaussian(const std::uint64_t key,
                                                      const std::uint64_t base) {
  return uniform01(key, base) + uniform01(key, base + 1) + uniform01(key, base + 2) +
         uniform01(key, base + 3) - 2.0F;
}

/// Applies color, noise and occlusion in unit RGB before clipping and optional model normalization.
__device__ __forceinline__ void apply_effects(float& red, float& green, float& blue,
                                              const float* values, const std::uint64_t key,
                                              const std::int64_t pixel_index, const int output_x,
                                              const int output_y, const int width, const int height,
                                              const GpuAugmentationOutputDomain output_domain) {
  const float input_red = red;
  const float input_green = green;
  const float input_blue = blue;
  red = values[kColorMatrix + 0] * input_red + values[kColorMatrix + 1] * input_green +
        values[kColorMatrix + 2] * input_blue + values[kColorOffset + 0];
  green = values[kColorMatrix + 3] * input_red + values[kColorMatrix + 4] * input_green +
          values[kColorMatrix + 5] * input_blue + values[kColorOffset + 1];
  blue = values[kColorMatrix + 6] * input_red + values[kColorMatrix + 7] * input_green +
         values[kColorMatrix + 8] * input_blue + values[kColorOffset + 2];
  const int noise_mode = static_cast<int>(values[kNoiseMode]);
  const float noise_strength = values[kNoiseStrength];
  const std::uint64_t pixel_counter = static_cast<std::uint64_t>(pixel_index) * 32ULL + 0x1000ULL;
  if (noise_mode == 1) {
    const float sigma = 0.06F * noise_strength;
    red += sigma * approximate_gaussian(key, pixel_counter + 0);
    green += sigma * approximate_gaussian(key, pixel_counter + 4);
    blue += sigma * approximate_gaussian(key, pixel_counter + 8);
  } else if (noise_mode == 2 && uniform01(key, pixel_counter + 12) < 0.02F * noise_strength) {
    red = 1.0F;
    green = 1.0F;
    blue = 1.0F;
  }
  const int occlusion_mode = static_cast<int>(values[kOcclusionMode]);
  const float occlusion_strength = values[kOcclusionStrength];
  const auto erasure = augment_math::spatial_erasure(values, key);
  const bool erase_pixel = augment_math::erases_pixel(erasure, output_x, output_y, width, height);
  if (erase_pixel) {
    red = channel_mean(0);
    green = channel_mean(1);
    blue = channel_mean(2);
  } else if (occlusion_mode == 1) {
    const int channel = static_cast<int>(values[kOcclusionChannel]);
    if (channel == 0) {
      red = fmaf(occlusion_strength, channel_mean(0) - red, red);
    } else if (channel == 1) {
      green = fmaf(occlusion_strength, channel_mean(1) - green, green);
    } else {
      blue = fmaf(occlusion_strength, channel_mean(2) - blue, blue);
    }
  }
  red = clamp01(red);
  green = clamp01(green);
  blue = clamp01(blue);
  if (output_domain == GpuAugmentationOutputDomain::ModelNormalized) {
    red = (red - channel_mean(0)) / channel_std(0);
    green = (green - channel_mean(1)) / channel_std(1);
    blue = (blue - channel_mean(2)) / channel_std(2);
  }
}

/// Reverses a four-pixel load to support horizontal reflection.
__device__ __forceinline__ float4 reverse_float4(const float4 value) {
  return make_float4(value.w, value.z, value.y, value.x);
}

/// Processes four adjacent pixels per thread with optional axis flips and keyed pointwise effects.
template <bool ExplicitKeys>
__global__ void pointwise_images_kernel(const float* input, float* output, const float* parameters,
                                        const std::uint64_t* image_keys,
                                        const std::int64_t batch_size, const int height,
                                        const int width, const std::uint64_t seed, const int epoch,
                                        const int rank, const std::uint64_t sequence,
                                        const GpuAugmentationOutputDomain output_domain,
                                        const float* const* input_slots, GpuAugmentationPair pair) {
  PackedThreadCoordinate coordinate;
  if (!packed_thread_coordinate(batch_size, height, width, coordinate))
    return;
  const auto image = coordinate.plane + pair.row;
  const auto source_image = input_slots || pair.source.bytes ? 0 : image;
  if (input_slots)
    input = input_slots[image];
  const int output_x = coordinate.x, output_y = coordinate.y;
  const float* values = parameters + image * kGpuAugmentationParameterCount;
  const bool flip_x = values[kFlipX] != 0.0F;
  const bool flip_y = values[kFlipY] != 0.0F;
  const int source_y = flip_y ? height - output_y - 1 : output_y;
  const bool vector_aligned = width % 4 == 0 && output_x + 3 < width;
  float4 channels[3];
  if (vector_aligned) {
    const int source_x = flip_x ? width - output_x - 4 : output_x;
#pragma unroll
    for (int channel = 0; channel < 3; ++channel) {
      const std::int64_t source_offset =
          ((source_image * 3 + channel) * height + source_y) * static_cast<std::int64_t>(width) +
          source_x;
      const float4 loaded = pair.source.bytes
                                ? *reinterpret_cast<const float4*>(
                                      pair.source.at(static_cast<unsigned>(source_offset) * 4))
                                : *reinterpret_cast<const float4*>(input + source_offset);
      channels[channel] = flip_x ? reverse_float4(loaded) : loaded;
    }
  } else {
#pragma unroll
    for (int channel = 0; channel < 3; ++channel) {
      auto* channel_values = reinterpret_cast<float*>(&channels[channel]);
#pragma unroll
      for (int lane = 0; lane < 4; ++lane) {
        const int x = output_x + lane;
        if (x >= width) {
          channel_values[lane] = 0.0F;
          continue;
        }
        const int source_x = flip_x ? width - x - 1 : x;
        const std::int64_t source_offset =
            ((source_image * 3 + channel) * height + source_y) * static_cast<std::int64_t>(width) +
            source_x;
        channel_values[lane] = pair.source.bytes
                                   ? pair.source.pixel(static_cast<unsigned>(source_offset))
                                   : input[source_offset];
      }
    }
  }
  const std::uint64_t key =
      ExplicitKeys ? image_keys[image]
                   : training_augmentation_image_key(seed, epoch, rank, sequence, image);
#pragma unroll
  for (int lane = 0; lane < 4; ++lane) {
    const int x = output_x + lane;
    if (x >= width) {
      continue;
    }
    auto* red_values = reinterpret_cast<float*>(&channels[0]);
    auto* green_values = reinterpret_cast<float*>(&channels[1]);
    auto* blue_values = reinterpret_cast<float*>(&channels[2]);
    const std::int64_t pixel_index = static_cast<std::int64_t>(output_y) * width + x;
    apply_effects(red_values[lane], green_values[lane], blue_values[lane], values, key, pixel_index,
                  x, output_y, width, height, output_domain);
  }
  if (vector_aligned) {
#pragma unroll
    for (int channel = 0; channel < 3; ++channel) {
      const std::int64_t output_offset =
          ((image * 3 + channel) * height + output_y) * static_cast<std::int64_t>(width) + output_x;
      *reinterpret_cast<float4*>(output + output_offset) = channels[channel];
    }
  } else {
#pragma unroll
    for (int channel = 0; channel < 3; ++channel) {
      const auto* channel_values = reinterpret_cast<const float*>(&channels[channel]);
#pragma unroll
      for (int lane = 0; lane < 4; ++lane) {
        const int x = output_x + lane;
        if (x < width) {
          const std::int64_t output_offset =
              ((image * 3 + channel) * height + output_y) * static_cast<std::int64_t>(width) + x;
          output[output_offset] = channel_values[lane];
        }
      }
    }
  }
}

/// Bilinearly samples a planar channel with optional box blending and returns the channel mean
/// outside the image.
__device__ __forceinline__ float remap_channel(const float* input, const std::int64_t plane_offset,
                                               const int height, const int width,
                                               const float source_x, const float source_y,
                                               const float blur_strength, const int channel,
                                               const std::int64_t row_stride,
                                               const data::CompiledSlice& slice) {
  if (source_x < 0.0F || source_x > 1.0F || source_y < 0.0F || source_y > 1.0F) {
    return channel_mean(channel);
  }
  const float pixel_x = fminf(fmaxf(source_x * static_cast<float>(width) - 0.5F, 0.0F),
                              static_cast<float>(width - 1));
  const float pixel_y = fminf(fmaxf(source_y * static_cast<float>(height) - 0.5F, 0.0F),
                              static_cast<float>(height - 1));
  const auto [x0, x1, fraction_x] =
      sampling::bilinear_axis(pixel_x, static_cast<int>(floorf(pixel_x)), width);
  const auto [y0, y1, fraction_y] =
      sampling::bilinear_axis(pixel_y, static_cast<int>(floorf(pixel_y)), height);
  const auto sample = [&](std::int64_t index) {
    return input ? input[index] : slice.pixel(static_cast<unsigned>(index));
  };
  const float value00 = sample(plane_offset + static_cast<std::int64_t>(y0) * row_stride + x0);
  const float value01 = sample(plane_offset + static_cast<std::int64_t>(y0) * row_stride + x1);
  const float value10 = sample(plane_offset + static_cast<std::int64_t>(y1) * row_stride + x0);
  const float value11 = sample(plane_offset + static_cast<std::int64_t>(y1) * row_stride + x1);
  const float top = fmaf(fraction_x, value01 - value00, value00);
  const float bottom = fmaf(fraction_x, value11 - value10, value10);
  const float bilinear = fmaf(fraction_y, bottom - top, top);
  const float box = (value00 + value01 + value10 + value11) * 0.25F;
  return fmaf(blur_strength, box - bilinear, bilinear);
}

/// Looks up a normalized donor point in packed foreground bits, rejecting absent masks and
/// out-of-image points.
__device__ __forceinline__ bool packed_mask_contains(const std::int64_t* packed_masks,
                                                     const std::int64_t words_per_mask,
                                                     const int slot, const int height,
                                                     const int width, const float source_x,
                                                     const float source_y) {
  if (packed_masks == nullptr || source_x < 0.0F || source_x > 1.0F || source_y < 0.0F ||
      source_y > 1.0F) {
    return false;
  }
  const int x =
      static_cast<int>(mmltk::backend::imaging::sampling::support_pixel_index(source_x, width));
  const int y =
      static_cast<int>(mmltk::backend::imaging::sampling::support_pixel_index(source_y, height));
  const std::int64_t pixel = static_cast<std::int64_t>(y) * width + x;
  const auto* words =
      reinterpret_cast<const unsigned long long*>(packed_masks + slot * words_per_mask);
  return ((words[pixel >> 6] >> (pixel & 63)) & 1ULL) != 0ULL;
}

/// Inverse samples source and eligible donor pixels before applying the common output effects.
template <bool ExplicitKeys>
__global__ void remap_images_kernel(
    const float* input, float* output, const float* parameters, const float* copy_paste_parameters,
    const float* donor_images, const std::int64_t* donor_masks, const float* donor_boxes,
    const std::int64_t donor_mask_words, const std::uint64_t* image_keys,
    const std::int64_t batch_size, const int height, const int width, const std::uint64_t seed,
    const int epoch, const int rank, const std::uint64_t sequence,
    const GpuAugmentationOutputDomain output_domain, const float* const* input_slots,
    const float* const* donor_slots, const GpuAugmentationPreparedView* prepared,
    GpuAugmentationPair pair) {
  const std::int64_t index = static_cast<std::int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  const std::int64_t pixels_per_image = static_cast<std::int64_t>(height) * width;
  const std::int64_t total = batch_size * pixels_per_image;
  if (index >= total) {
    return;
  }
  const std::int64_t image = index / pixels_per_image + pair.row;
  const auto source_image = input_slots || pair.source.bytes ? 0 : image;
  if (input_slots)
    input = input_slots[image];
  const std::int64_t pixel_index = index % pixels_per_image;
  const int output_y = static_cast<int>(pixel_index / width);
  const int output_x = static_cast<int>(pixel_index - static_cast<std::int64_t>(output_y) * width);
  const float normalized_x = sampling::normalized_pixel_center(output_x, width);
  const float normalized_y = sampling::normalized_pixel_center(output_y, height);
  const float* values = parameters + image * kGpuAugmentationParameterCount;
  const auto [source_x, source_y] =
      sampling::affine_point(values + kInverse00, normalized_x, normalized_y);
  const float blur_strength = values[kBlurStrength];
  float channels[3];
#pragma unroll
  for (int channel = 0; channel < 3; ++channel) {
    const std::int64_t plane_offset = (source_image * 3 + channel) * pixels_per_image;
    const auto view =
        pair.source.bytes ? pair.views[0]
        : prepared ? prepared[image * 2]
                   : GpuAugmentationPreparedView{input, width, height, width, pixels_per_image};
    channels[channel] = remap_channel(
        view.pixels, prepared || pair.source.bytes ? channel * view.plane_stride : plane_offset,
        view.height, view.width, source_x, source_y, blur_strength, channel, view.row_stride,
        pair.source);
  }
  if (copy_paste_parameters != nullptr &&
      (donor_images != nullptr || donor_slots != nullptr || pair.donor.bytes)) {
    const float* paste = copy_paste_parameters + image * kGpuCopyPasteParameterCount;
    const int donor_slot = static_cast<int>(paste[kPasteDonorSlot]);
    if (donor_slot >= 0) {
      const auto [donor_x, donor_y] =
          sampling::affine_point(paste + kPasteInverse00, normalized_x, normalized_y);
      const int mode = static_cast<int>(paste[kPasteMode]);
      bool paste_pixel = false;
      if (mode == static_cast<int>(GpuCopyPasteMode::Mask)) {
        paste_pixel = packed_mask_contains(donor_masks, donor_mask_words, donor_slot, height, width,
                                           donor_x, donor_y);
      } else if (mode == static_cast<int>(GpuCopyPasteMode::Box) && donor_boxes != nullptr) {
        const float* box = donor_boxes + static_cast<std::size_t>(donor_slot) * 4U;
        paste_pixel =
            donor_x >= box[0] && donor_x <= box[2] && donor_y >= box[1] && donor_y <= box[3];
      }
      if (paste_pixel) {
#pragma unroll
        for (int channel = 0; channel < 3; ++channel) {
          const std::int64_t donor_plane =
              ((donor_slots ? 0 : static_cast<std::int64_t>(donor_slot)) * 3 + channel) *
              pixels_per_image;
          const auto view = pair.donor.bytes ? pair.views[1]
                            : prepared ? prepared[image * 2 + 1]
                                       : GpuAugmentationPreparedView{
                                           donor_slots ? donor_slots[donor_slot] : donor_images,
                                           width, height, width, pixels_per_image};
          channels[channel] = remap_channel(
              view.pixels, prepared || pair.donor.bytes ? channel * view.plane_stride : donor_plane,
              view.height, view.width, donor_x, donor_y, blur_strength, channel, view.row_stride,
              pair.donor);
        }
      }
    }
  }
  const std::uint64_t key =
      ExplicitKeys ? image_keys[image]
                   : training_augmentation_image_key(seed, epoch, rank, sequence, image);
  apply_effects(channels[0], channels[1], channels[2], values, key, pixel_index, output_x, output_y,
                width, height, output_domain);
#pragma unroll
  for (int channel = 0; channel < 3; ++channel) {
    output[(image * 3 + channel) * pixels_per_image + pixel_index] = channels[channel];
  }
}

/// Writes normalized donor edges and packs the selected compiled instance mask.
__global__ void donor_support(data::NumericSlice row, unsigned ordinal, int width, int height,
                              std::int64_t* mask, unsigned words, float* box) {
  const auto label = row.instance(ordinal);
  if (!threadIdx.x) {
    const float sx = 1.F / static_cast<float>(width), sy = 1.F / static_cast<float>(height);
    box[0] = label.bbox_x1 * sx;
    box[1] = label.bbox_y1 * sy;
    box[2] = label.bbox_x2 * sx;
    box[3] = label.bbox_y2 * sy;
  }
  row.pack_mask(label, mask, words);
}

/// Copies matching source rows into donor storage only for nonnegative source ordinals.
__global__ void update_donor_images_kernel(const float* source_images, float* donor_images,
                                           const std::int64_t* source_ordinals,
                                           const std::int64_t batch_size,
                                           const std::int64_t pixels_per_image) {
  const std::int64_t index = static_cast<std::int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  const std::int64_t values_per_image = pixels_per_image * 3;
  const std::int64_t total = batch_size * values_per_image;
  if (index >= total) {
    return;
  }
  const std::int64_t image = index / values_per_image;
  if (source_ordinals[image] >= 0) {
    donor_images[index] = source_images[index];
  }
}

/// Drops alpha and scales interleaved byte colors into three unit-range float planes.
__global__ void rgba8_to_planar_float_kernel(const std::uint8_t* input, float* output,
                                             const std::int64_t image_pixels,
                                             const std::int64_t pixels) {
  const std::int64_t index = static_cast<std::int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  // CLEANUP-IGNORE: Mask-byte addressing and RGBA batch addressing use different storage units and bounds; this quotient/remainder prefix has no shared storage policy.
  if (index >= pixels) {
    return;
  }
  const std::int64_t image = index / image_pixels;
  const std::int64_t pixel = index - image * image_pixels;
  const std::int64_t input_offset = index * 4;
  const std::int64_t output_offset = image * 3 * image_pixels + pixel;
  constexpr float kInverse255 = 1.0F / 255.0F;
  output[output_offset] = static_cast<float>(input[input_offset]) * kInverse255;
  output[output_offset + image_pixels] = static_cast<float>(input[input_offset + 1]) * kInverse255;
  output[output_offset + image_pixels * 2] =
      static_cast<float>(input[input_offset + 2]) * kInverse255;
}

/// Samples compiled planar RGB at half-pixel positions and rounds to packed BGR bytes.
__global__ void resize_bgr(data::CompiledSlice source, std::uint8_t* destination, unsigned width,
                           unsigned height, unsigned sw, unsigned sh) {
  const unsigned i = blockDim.x * blockIdx.x + threadIdx.x;
  if (i >= width * height)
    return;
  const unsigned output_y = i / width;
  const float x = fmaxf(0.F, (static_cast<float>(sw) / static_cast<float>(width)) *
                                     (static_cast<float>(i % width) + .5F) -
                                 .5F);
  const float y = fmaxf(0.F, (static_cast<float>(sh) / static_cast<float>(height)) *
                                     (static_cast<float>(output_y) + .5F) -
                                 .5F);
  const auto [x0, x1, dx] = sampling::bilinear_axis(x, min(static_cast<unsigned>(x), sw - 1), sw);
  const auto [y0, y1, dy] = sampling::bilinear_axis(y, min(static_cast<unsigned>(y), sh - 1), sh);
  for (unsigned channel = 0; channel < 3; ++channel) {
    const auto start = (2 - channel) * sw * sh;
    const auto line = [&](unsigned row) {
      return (1.F - dx) * source.pixel(start + row * sw + x0) +
             dx * source.pixel(start + row * sw + x1);
    };
    const auto value = (1.F - dy) * line(y0) + dy * line(y1);
    destination[i * 3 + channel] =
        static_cast<std::uint8_t>(__float2int_rn(255.F * clamp01(value)));
  }
}
}  // namespace

void resize_compiled_bgr(data::CompiledSlice source, std::uint8_t* output, unsigned width,
                         unsigned height, cudaStream_t stream) {
  if (!width || !height ||
      static_cast<std::uint64_t>(width) * height > frameworks::gpu::kDmaSlotBytes / 3 || !output ||
      !source.row_stride || source.row_stride % sizeof(float) || !source.plane_stride ||
      source.plane_stride % source.row_stride || source.bytes != 3ULL * source.plane_stride)
    throw std::invalid_argument("invalid compiled bilinear BGR conversion");
  resize_bgr<<<linear_blocks_for<unsigned>(std::int64_t{width} * height, kThreads), kThreads, 0,
               stream>>>(source, output, width, height, source.row_stride / sizeof(float),
                         source.plane_stride / source.row_stride);
  ensure_cuda_ok(cudaGetLastError(), "compiled RGB to BGR conversion");
}

cudaError_t prepare_compiled_donor(data::NumericSlice row, unsigned ordinal, int width, int height,
                                   std::int64_t* mask, unsigned words, float* box,
                                   cudaStream_t stream) noexcept {
  if (!mask || !box || ordinal >= row.instances || width <= 0 || height <= 0 ||
      words != ceil_div(std::uint64_t(width) * height, 64U))
    return cudaErrorInvalidValue;
  donor_support<<<1, kThreads, 0, stream>>>(row, ordinal, width, height, mask, words, box);
  return cudaGetLastError();
}

void launch_gpu_rgba8_to_planar_float(const std::uint8_t* input, float* output,
                                      const std::int64_t batch_size, const int height,
                                      const int width, cudaStream_t stream) {
  if (batch_size == 0) {
    return;
  }
  const auto image_pixels = linear_item_count(height, width);
  const auto pixels = linear_item_count(batch_size, image_pixels);
  const auto blocks = linear_blocks_for<unsigned>(pixels, kThreads);
  rgba8_to_planar_float_kernel<<<blocks, kThreads, 0, stream>>>(input, output, image_pixels,
                                                                pixels);
  ensure_cuda_ok(cudaGetLastError(), "RGBA8 augmentation input conversion launch");
}

void launch_gpu_batch_normalization(const float* input, void* output,
                                    const std::int64_t active_batch_size,
                                    const std::int64_t output_batch_size, const int height,
                                    const int width, const GpuPreprocessOutputType output_type,
                                    cudaStream_t stream, data::CompiledSlice slice) {
  if (active_batch_size == 0 || output_batch_size == 0) {
    return;
  }
  const auto groups = linear_item_count(output_batch_size, 3, height, ceil_div(width, 4));
  const auto blocks = linear_blocks_for<unsigned>(groups, kThreads);
  switch (output_type) {
    case GpuPreprocessOutputType::Float32:
      normalize_images_kernel<<<blocks, kThreads, 0, stream>>>(input, static_cast<float*>(output),
                                                               active_batch_size, output_batch_size,
                                                               height, width, slice);
      break;
    case GpuPreprocessOutputType::Float16:
      normalize_images_kernel<<<blocks, kThreads, 0, stream>>>(input, static_cast<__half*>(output),
                                                               active_batch_size, output_batch_size,
                                                               height, width, slice);
      break;
    case GpuPreprocessOutputType::BFloat16:
      normalize_images_kernel<<<blocks, kThreads, 0, stream>>>(
          input, static_cast<__nv_bfloat16*>(output), active_batch_size, output_batch_size, height,
          width, slice);
      break;
  }
  ensure_cuda_ok(cudaGetLastError(), "GPU batch normalization launch");
}

void launch_gpu_augmentation_images(const AugmentationLaunch& a) {
  if (!a.batch_size)
    return;
  const auto blocks = augmentation_blocks(a.batch_size, a.height, a.width, a.remap);
  const auto launch = [&]<bool Explicit>() {
    const auto* keys = Explicit ? a.image_keys : nullptr;
    if (a.remap) {
      remap_images_kernel<Explicit><<<blocks, kThreads, 0, a.stream>>>(
          a.input, a.output, a.parameters, a.copy_paste_parameters, a.donor_images, a.donor_masks,
          a.donor_boxes, a.donor_mask_words, keys, a.batch_size, a.height, a.width, a.seed, a.epoch,
          a.rank, a.sequence, a.output_domain, a.input_slots, a.donor_slots, a.prepared, a.pair);
    } else {
      pointwise_images_kernel<Explicit><<<blocks, kThreads, 0, a.stream>>>(
          a.input, a.output, a.parameters, keys, a.batch_size, a.height, a.width, a.seed, a.epoch,
          a.rank, a.sequence, a.output_domain, a.input_slots, a.pair);
    }
    ensure_cuda_ok(cudaGetLastError(), Explicit ? "explicit GPU augmentation image launch"
                                                : "GPU augmentation image launch");
  };
  if (a.keys == AugmentationKeys::PerImage)
    launch.template operator()<true>();
  else
    launch.template operator()<false>();
}

void update_gpu_augmentation_donor_cache(const float* source_images, float* donor_images,
                                         const std::int64_t* source_ordinals,
                                         const std::int64_t batch_size,
                                         const std::int64_t pixels_per_image, cudaStream_t stream) {
  if (batch_size == 0) {
    return;
  }
  const auto image_values = linear_item_count(batch_size, pixels_per_image, 3);
  update_donor_images_kernel<<<linear_blocks_for<unsigned>(image_values, kThreads), kThreads, 0,
                               stream>>>(source_images, donor_images, source_ordinals, batch_size,
                                         pixels_per_image);
  ensure_cuda_ok(cudaGetLastError(), "GPU augmentation donor image cache launch");
}
}  // namespace mmltk::backend::models::rfdetr
