#include "detail/mask_pack_cuda_abi.h"
#include "detail/image_assist_cuda.h"
namespace mmltk::backend::imaging::raster::detail {
namespace {
constexpr int kCudaThreads = 256;
__global__ void pack_occupied_words(assist::Candidate mask, unsigned source_width, unsigned source_height, assist::Canvas target, unsigned* count, MaskWord* words) {
 const unsigned index = blockIdx.x * blockDim.x + threadIdx.x;
 const unsigned x = index % target.width, y = index / target.width;
 const auto content = target.content;
 bool on = false;
 if (y < target.height && content.contains(x, y)) {
  const auto nearest = [](unsigned i, unsigned from, unsigned to) -> unsigned {
   return from == to ? i : ((2ULL * i + 1) * from) / (2ULL * to);
  };
  const unsigned sx = nearest(x - content.x, source_width, content.width), sy = nearest(y - content.y, source_height, content.height);
  on = mask.mask_contains(sx, sy);
 }
 const unsigned bits = __ballot_sync(0xffffffffU, on);
 if (threadIdx.x % 32 == 0 && bits) words[atomicAdd(count, 1U)] = {index, bits};
}
__global__ void pack_bool_masks_kernel(const bool* masks, std::uint8_t* packed_masks, std::int64_t mask_count, std::int64_t pixels_per_mask, std::int64_t bytes_per_mask) {
 const std::int64_t output_index = static_cast<std::int64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
 const std::int64_t total_bytes = mask_count * bytes_per_mask;
 // CLEANUP-IGNORE: Mask-byte addressing and RGBA batch addressing use different storage units and bounds; this quotient/remainder prefix has no shared storage policy.
 if (output_index >= total_bytes) { return; }
 const std::int64_t mask_index = output_index / bytes_per_mask;
 const std::int64_t byte_index = output_index - mask_index * bytes_per_mask;
 const std::int64_t first_pixel = byte_index * 8;
 const bool* source = masks + mask_index * pixels_per_mask;
 std::uint8_t packed = 0;
#pragma unroll
 for (int bit = 0; bit < 8; ++bit) {
  const std::int64_t pixel_index = first_pixel + bit;
  if (pixel_index < pixels_per_mask && source[pixel_index]) { packed |= static_cast<std::uint8_t>(1U << bit); }
 }
 packed_masks[output_index] = packed;
}
}  // namespace
cudaError_t pack_occupied_mask_words(assist::Candidate mask, unsigned source_width, unsigned source_height, assist::Canvas target,
 unsigned* count, MaskWord* words, cudaStream_t stream) noexcept {
 const auto pixels = std::size_t(target.width) * target.height;
 const auto blocks = static_cast<unsigned>((pixels + kCudaThreads - 1) / kCudaThreads);
 pack_occupied_words<<<blocks, kCudaThreads, 0, stream>>>(mask, source_width, source_height, target, count, words);
 return cudaGetLastError();
}
cudaError_t launch_pack_bool_masks_cuda(const PackBoolMasksLaunch& launch) noexcept {
 const std::int64_t total_bytes = launch.mask_count * launch.bytes_per_mask;
 const int blocks = static_cast<int>((total_bytes + kCudaThreads - 1) / kCudaThreads);
 pack_bool_masks_kernel<<<blocks, kCudaThreads, 0, launch.stream>>>(launch.masks, launch.packed_masks, launch.mask_count, launch.pixels_per_mask, launch.bytes_per_mask);
 return cudaGetLastError();
}
}  // namespace mmltk::backend::imaging::raster::detail
