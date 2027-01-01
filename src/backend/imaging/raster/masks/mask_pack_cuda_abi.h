#pragma once
#include <cuda_runtime.h>
#include <cstdint>

namespace mmltk::backend::imaging::raster::detail {
namespace assist {
struct Candidate;
struct Canvas;
}  // namespace assist

/// Store one nonempty group of up to 32 projected mask pixels.
struct MaskWord {
  /// Flattened canvas position of the group’s first bit.
  unsigned offset;
  /// Bit mask with the earliest pixel in the low bit.
  unsigned bits;
};

/// Append occupied words into caller storage using a cleared counter. Reject canvases exceeding
/// 32-bit indexing.
[[nodiscard]] cudaError_t pack_occupied_mask_words(assist::Candidate, unsigned source_width,
                                                   unsigned source_height, assist::Canvas,
                                                   unsigned* count, MaskWord*,
                                                   cudaStream_t) noexcept;

/// Describe consecutive source masks and their individually byte-rounded destinations.
struct PackBoolMasksLaunch {
  /// Device Boolean samples contiguous within and between masks.
  const bool* masks = nullptr;
  /// Writable device bytes grouped by mask.
  std::uint8_t* packed_masks = nullptr;
  /// Number of planes to encode.
  std::int64_t mask_count = 0;
  /// Number of Boolean samples in each input plane.
  std::int64_t pixels_per_mask = 0;
  /// Output stride equal to the pixel count divided by eight rounded up.
  std::int64_t bytes_per_mask = 0;
  /// Stream ordering the packing pass before output consumption.
  cudaStream_t stream = nullptr;
};

/// Queue one thread per packed byte for validated geometry and return the launch result.
[[nodiscard]] cudaError_t launch_pack_bool_masks_cuda(const PackBoolMasksLaunch& launch) noexcept;
}  // namespace mmltk::backend::imaging::raster::detail
