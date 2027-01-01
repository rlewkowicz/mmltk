#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "chw_image.h"
#include <cuda_runtime.h>
#include <concepts>

namespace mmltk::backend::imaging::raster {
namespace {
/// Write opaque RGBA from clamped planar floats or exact interleaved bytes.
template <class Source>
  requires(std::same_as<Source, float> || std::same_as<Source, std::uint8_t>)
__global__ void convert_rgba(const Source* source, std::uint32_t width, std::uint32_t height,
                             std::uint8_t* destination, std::size_t pitch) {
  unsigned x, y;
  if (!frameworks::gpu::launch::pixel_xy_in_bounds(width, height, x, y))
    return;
  const auto offset = static_cast<std::size_t>(y) * width + x;
  auto* pixel = destination + y * pitch + static_cast<std::size_t>(x) * 4U;
  for (unsigned channel = 0U; channel < 3U; ++channel) {
    if constexpr (std::same_as<Source, float>) {
      const auto plane = static_cast<std::size_t>(width) * height;
      pixel[channel] = static_cast<std::uint8_t>(
          __float2uint_rn(fminf(1.0F, fmaxf(0.0F, source[channel * plane + offset])) * 255.0F));
    } else {
      pixel[channel] = source[offset * 3U + channel];
    }
  }
  pixel[3] = 255U;
}

/// Reject missing buffers, empty dimensions or insufficient pitch before queueing pixel conversion.
template <class Source>
int launch_conversion(const Source* source, std::uint32_t width, std::uint32_t height,
                      std::uint8_t* destination, std::size_t pitch, cudaStream_t stream) noexcept {
  if (!source || !destination || !width || !height || pitch < static_cast<std::size_t>(width) * 4U)
    return cudaErrorInvalidValue;
  const dim3 block{16, 16};
  convert_rgba<<<frameworks::gpu::launch::make_2d_grid(width, height, block), block, 0U, stream>>>(
      source, width, height, destination, pitch);
  return cudaGetLastError();
}
}  // namespace

int chw_float_to_rgba(const float* source, std::uint32_t width, std::uint32_t height,
                      std::uint8_t* destination, std::size_t pitch, cudaStream_t stream) noexcept {
  return launch_conversion(source, width, height, destination, pitch, stream);
}

int rgb8_to_rgba(const std::uint8_t* source, std::uint32_t width, std::uint32_t height,
                 std::uint8_t* destination, std::size_t pitch, cudaStream_t stream) noexcept {
  return launch_conversion(source, width, height, destination, pitch, stream);
}
}  // namespace mmltk::backend::imaging::raster
