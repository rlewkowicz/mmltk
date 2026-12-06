#pragma once
#include <cuda_runtime.h>
#include <cstdint>
namespace mmltk::backend::imaging::raster::detail {
namespace assist {
struct Candidate;
struct Canvas;
}  // namespace assist
struct MaskWord {
 unsigned offset, bits;
};
[[nodiscard]] cudaError_t pack_occupied_mask_words(assist::Candidate, unsigned source_width, unsigned source_height, assist::Canvas, unsigned* count, MaskWord*, cudaStream_t) noexcept;
struct PackBoolMasksLaunch {
 const bool* masks = nullptr;
 std::uint8_t* packed_masks = nullptr;
 std::int64_t mask_count = 0;
 std::int64_t pixels_per_mask = 0;
 std::int64_t bytes_per_mask = 0;
 cudaStream_t stream = nullptr;
};
[[nodiscard]] cudaError_t launch_pack_bool_masks_cuda(const PackBoolMasksLaunch& launch) noexcept;
}  // namespace mmltk::backend::imaging::raster::detail
