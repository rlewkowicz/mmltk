#pragma once
#include "common/types/cuda_qualifiers.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
/// Enqueue the test pattern on the supplied stream with byte pitch. Return launch status without
/// waiting.
cudaError_t cuda_vulkan_fill(void* destination, std::size_t pitch, std::uint32_t width,
                             std::uint32_t height, std::uint32_t value, cudaStream_t stream);

/// Compute the expected pixel from the transfer seed and coordinates for both GPU fill and host
/// comparison.
MMLTK_HOST_DEVICE inline std::uint32_t cuda_vulkan_pixel(std::uint32_t seed, std::uint32_t x,
                                                         std::uint32_t y) {
  return 0xff000000U | ((seed ^ (x * 0x45d9f3bU) ^ (y * 0x119de1f3U)) & 0x00ffffffU);
}
