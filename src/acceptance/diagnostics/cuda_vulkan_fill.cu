#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include "cuda_vulkan_fill.h"

namespace {
/// Write one deterministic 32-bit pixel per in-bounds thread, preserving row padding.
__global__ void fill_image(void* destination, std::size_t pitch, std::uint32_t width,
                           std::uint32_t height, std::uint32_t value) {
  const auto [x, y] = mmltk::frameworks::gpu::launch::global_pixel();
  if (x < width && y < height) {
    auto* row = reinterpret_cast<std::uint32_t*>(static_cast<char*>(destination) + y * pitch);
    row[x] = cuda_vulkan_pixel(value, x, y);
  }
}
}  // namespace

cudaError_t cuda_vulkan_fill(void* destination, std::size_t pitch, std::uint32_t width,
                             std::uint32_t height, std::uint32_t value, cudaStream_t stream) {
  const dim3 block{16, 16};
  fill_image<<<mmltk::frameworks::gpu::launch::make_2d_grid(width, height, block), block, 0,
               stream>>>(destination, pitch, width, height, value);
  return cudaGetLastError();
}
