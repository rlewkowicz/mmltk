#pragma once
#include "common/types/cuda_qualifiers.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include "manual_mask_mapping_abi.h"

namespace mmltk::backend::imaging::annotation::detail {
/// Map an output pixel center exactly to a crop index using integer arithmetic. Zero output extent
/// yields zero.
[[nodiscard]] MMLTK_HOST_DEVICE inline std::uint32_t project_crop_coordinate(
    const std::uint32_t output_coordinate, const std::uint32_t crop_extent,
    const std::uint32_t output_extent) noexcept {
  if (output_extent == 0U) {
    return 0U;
  }
  const std::uint32_t extent_quotient = crop_extent / output_extent;
  const std::uint32_t extent_remainder = crop_extent % output_extent;
  const std::uint64_t quotient_projection =
      static_cast<std::uint64_t>(output_coordinate) * extent_quotient;
  // The unreduced numerator is bounded by UINT32_MAX squared plus half
  // UINT32_MAX, which is still below UINT64_MAX. Splitting crop_extent into
  // its quotient and remainder preserves that exact center-sampled result.
  const std::uint64_t remainder_projection =
      static_cast<std::uint64_t>(output_coordinate) * extent_remainder + crop_extent / 2U;
  return static_cast<std::uint32_t>(quotient_projection + remainder_projection / output_extent);
}

/// Borrow a writable pitched device rectangle for overlay drawing.
struct MutableRgbaSurfaceAbi final {
  /// Device address of the first RGBA byte.
  std::uint8_t* pixels = nullptr;
  /// Byte stride of at least four times the width.
  std::size_t pitch_bytes = 0U;
  /// Positive number of destination columns.
  int width = 0;
  /// Positive number of destination rows.
  int height = 0;
};

/// Four byte channels written directly over covered pixels.
struct RgbaColorAbi final {
  /// First byte of each painted pixel.
  std::uint8_t red = 0U;
  /// Green intensity written after red.
  std::uint8_t green = 0U;
  /// Blue intensity written before opacity.
  std::uint8_t blue = 0U;
  /// Stored opacity from transparent zero to opaque 255.
  std::uint8_t alpha = 0U;
};

/// Describe an asynchronous projection of sorted mask runs onto a device rectangle.
struct DeferredManualMaskRunsLaunchAbi final {
  /// Integer transform from output centers to source pixels.
  ManualMaskMappingAbi mapping;
  /// Borrowed destination whose uncovered pixels remain unchanged.
  MutableRgbaSurfaceAbi overlay_region;
  /// Device array of ordered disjoint start and length pairs.
  const std::uint32_t* run_pairs = nullptr;
  /// Number of foreground intervals available for binary search.
  std::uint32_t run_count = 0U;
  /// Column offset of the destination relative to the view.
  std::uint32_t region_capture_x = 0U;
  /// Row offset of the destination relative to the view.
  std::uint32_t region_capture_y = 0U;
  /// Replacement channels for every matching pixel.
  RgbaColorAbi color;
  /// Non-null execution stream ordering access to both buffers.
  cudaStream_t stream = nullptr;
};

/// Check pointers, pitch, extents and containment before enqueueing. Return CUDA status without
/// waiting.
[[nodiscard]] cudaError_t launch_deferred_manual_mask_runs_cuda(
    const DeferredManualMaskRunsLaunchAbi& launch) noexcept;
}  // namespace mmltk::backend::imaging::annotation::detail
