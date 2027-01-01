#pragma once
#include <cuda_runtime.h>
#include <cstdint>

/// Prepare model colors, run upscaler backends and restore cropped images on the GPU.
namespace mmltk::backend::imaging::upscale {
/// Return the unit-domain normalization mean for an RGB index from zero through two.
__device__ __forceinline__ float channel_mean(const std::uint32_t channel) {
  return channel == 0U ? 0.485F : (channel == 1U ? 0.456F : 0.406F);
}

/// Return the corresponding RGB standard deviation used in normalization and restoration.
__device__ __forceinline__ float channel_std(const std::uint32_t channel) {
  return channel == 0U ? 0.229F : (channel == 1U ? 0.224F : 0.225F);
}
}  // namespace mmltk::backend::imaging::upscale
