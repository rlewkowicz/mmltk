#include "detail/image_normalization.cuh"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "detail/image_upscaler_cuda.h"
#include "upscale_geometry.h"
#include <cuda_runtime.h>
#include <stdexcept>
#include <cstddef>
#include <cstdint>

namespace mmltk::backend::imaging::upscale::image_upscaler_cuda {
namespace {
/// Mirror a signed sample coordinate repeatedly at crop edges without repeating endpoints,
/// returning zero for singleton axes.
__device__ __forceinline__ std::uint32_t reflect_coordinate(const int coordinate,
                                                            const std::uint32_t extent) {
  if (extent <= 1U) {
    return 0U;
  }
  const int period = static_cast<int>((extent - 1U) * 2U);
  int reflected = coordinate % period;
  if (reflected < 0) {
    reflected += period;
  }
  if (reflected >= static_cast<int>(extent)) {
    reflected = period - reflected;
  }
  return static_cast<std::uint32_t>(reflected);
}

/// Fill reflected planar RGB input using fused normalization and restoration with a rounded
/// division to preserve lookup thresholds.
__global__ void prepare_tile_kernel(const frameworks::gpu::ImagePlaneView source,
                                    const std::uint32_t crop_x, const std::uint32_t crop_y,
                                    const std::uint32_t crop_width, const std::uint32_t crop_height,
                                    const Tile tile, const bool shift_lut, const std::uint32_t halo,
                                    float* input) {
  const std::uint32_t index = blockIdx.x * blockDim.x + threadIdx.x;
  if (index >= UpscalerInputTile::plane) {
    return;
  }
  const int content_x = static_cast<int>(tile.origin_x) +
                        static_cast<int>(index % UpscalerInputTile::extent) -
                        static_cast<int>(halo);
  const int content_y = static_cast<int>(tile.origin_y) +
                        static_cast<int>(index / UpscalerInputTile::extent) -
                        static_cast<int>(halo);
  const std::uint32_t source_x =
      min(source.descriptor.width - 1U, crop_x + reflect_coordinate(content_x, crop_width));
  const std::uint32_t source_y =
      min(source.descriptor.height - 1U, crop_y + reflect_coordinate(content_y, crop_height));
  // NOLINTNEXTLINE(performance-no-int-to-ptr): The image ABI carries a CUDA device address.
  const auto* pixels = reinterpret_cast<const void*>(source.data);
#pragma unroll
  for (std::uint32_t channel = 0U; channel < kUpscalerRgbChannels; ++channel) {
    const auto byte =
        static_cast<float>(source.descriptor.channel(pixels, source_x, source_y, channel));
    // Retain NVCC's contracted multiply/subtract from the former normalization
    // kernel, the rounded division, and the restoration FMA. Replacing this
    // round trip with byte RGB changes decisions at LUT thresholds.
    const float normalized =
        __fdiv_rn(__fmaf_rn(byte, 1.0F / 255.0F, -channel_mean(channel)), channel_std(channel));
    const float rgb =
        fminf(1.0F, fmaxf(0.0F, fmaf(normalized, channel_std(channel), channel_mean(channel))));
    input[static_cast<std::size_t>(channel) * UpscalerInputTile::plane + index] =
        shift_lut ? rgb * 255.0F : rgb;
  }
}

/// Discard the enlarged halo, clamp and round the model RGB channels and write opaque RGBA within
/// target bounds.
__global__ void stitch_tile_kernel(const float* output, const Tile tile, const bool shift_lut,
                                   const std::uint32_t halo, std::uint8_t* restored,
                                   const std::size_t restored_pitch,
                                   const std::uint32_t restored_width,
                                   const std::uint32_t restored_height) {
  const auto core_output_width = std::uint64_t{tile.core_width} * kImageUpscalerOutputScale;
  const auto core_output_height = std::uint64_t{tile.core_height} * kImageUpscalerOutputScale;
  const auto core_plane = core_output_width * core_output_height;
  const std::uint64_t index = static_cast<std::uint64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  if (index >= core_plane) {
    return;
  }
  const auto local_x = static_cast<std::uint32_t>(index % core_output_width);
  const auto local_y = static_cast<std::uint32_t>(index / core_output_width);
  const auto destination_x = std::uint64_t{tile.origin_x} * kImageUpscalerOutputScale + local_x;
  const auto destination_y = std::uint64_t{tile.origin_y} * kImageUpscalerOutputScale + local_y;
  if (destination_x >= restored_width || destination_y >= restored_height) {
    return;
  }
  const std::size_t scaled_halo = static_cast<std::size_t>(halo) * kImageUpscalerOutputScale;
  const std::size_t source =
      (static_cast<std::size_t>(local_y) + scaled_halo) * UpscalerOutputTile::extent +
      static_cast<std::size_t>(local_x) + scaled_halo;
  const float scale = shift_lut ? (1.0F / 255.0F) : 1.0F;
  auto* rgba = restored + destination_y * restored_pitch + destination_x * kUpscalerRgbaBytes;
#pragma unroll
  for (std::uint32_t channel = 0U; channel < kUpscalerRgbChannels; ++channel) {
    const float value = fminf(
        1.0F,
        fmaxf(0.0F, output[static_cast<std::size_t>(channel) * UpscalerOutputTile::plane + source] *
                        scale));
    rgba[channel] = static_cast<std::uint8_t>(__float2uint_rn(value * 255.0F));
  }
  rgba[3] = 255U;
}
}  // namespace

void prepare_tile(const frameworks::gpu::ImagePlaneView source, const std::uint32_t crop_x,
                  const std::uint32_t crop_y, const std::uint32_t crop_width,
                  const std::uint32_t crop_height, const Tile tile, const bool shift_lut,
                  const std::uint32_t halo, float* input, const cudaStream_t stream) {
  constexpr std::uint32_t kThreads = 256U;
  if (!source.valid() || source.descriptor.kind != frameworks::gpu::ImagePlaneKind::Clean ||
      !crop_width || !crop_height || crop_x >= source.descriptor.width ||
      crop_width > source.descriptor.width - crop_x || crop_y >= source.descriptor.height ||
      crop_height > source.descriptor.height - crop_y)
    throw std::invalid_argument("invalid Upscale tile input");
  prepare_tile_kernel<<<frameworks::gpu::launch::linear_blocks_for<unsigned>(
                            UpscalerInputTile::plane, kThreads),
                        kThreads, 0U, stream>>>(source, crop_x, crop_y, crop_width, crop_height,
                                                tile, shift_lut, halo, input);
}

void stitch_tile(const float* output, const Tile tile, const bool shift_lut,
                 const std::uint32_t halo, std::uint8_t* restored, const std::size_t restored_pitch,
                 const std::uint32_t restored_width, const std::uint32_t restored_height,
                 const cudaStream_t stream) {
  const auto elements = upscaled_extent(tile.core_width) * upscaled_extent(tile.core_height);
  constexpr std::uint32_t kThreads = 256U;
  stitch_tile_kernel<<<frameworks::gpu::launch::linear_blocks_for<unsigned>(elements, kThreads),
                       kThreads, 0U, stream>>>(output, tile, shift_lut, halo, restored,
                                               restored_pitch, restored_width, restored_height);
}
}  // namespace mmltk::backend::imaging::upscale::image_upscaler_cuda
