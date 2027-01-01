#pragma once
#include "frameworks/gpu/image/image_types.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <optional>

/// Scale and sharpen a clean device image through the immediate NVIDIA Image Scaling fallback.
namespace mmltk::backend::imaging::upscale::image_upscaler_nis {
// CLEANUP-IGNORE: Configuration is the vendor-defined NIS ABI; a shared base with Explore's render plan would
// conflate independent crop, output, and execution contracts.
/// Specify the NIS source, crop and output geometry independently of presentation layout.
struct Configuration final {
  // CLEANUP-IGNORE: This NIS vendor ABI preserves independently versioned source and crop geometry.
  /// Full input image width in pixels before cropping.
  std::uint32_t source_width = 0U;
  /// Full input image height in pixels before cropping.
  std::uint32_t source_height = 0U;
  /// Zero-based column of the crop's left edge within the source.
  std::uint32_t crop_x = 0U;
  /// Zero-based row of the crop's top edge within the source.
  std::uint32_t crop_y = 0U;
  /// Positive input column count that must fit from the crop origin.
  std::uint32_t crop_width = 0U;
  /// Positive input row count that must fit from the crop origin.
  std::uint32_t crop_height = 0U;
  /// Positive pixel width used by both intermediate and final images.
  std::uint32_t output_width = 0U;
  /// Positive row count after the vertical scaling pass.
  std::uint32_t output_height = 0U;
  /// Clean plane descriptor supplying channel layout for source reads.
  frameworks::gpu::ImagePlaneDescriptor input{};

  /// Check whether the source dimensions and proposed byte pitch form a valid clean plane.
  [[nodiscard]] bool accepts(std::size_t pitch) const noexcept {
    auto descriptor = input;
    descriptor.width = source_width;
    descriptor.height = source_height;
    descriptor.pitch_bytes = pitch;
    return descriptor.valid() && descriptor.kind == frameworks::gpu::ImagePlaneKind::Clean;
  }
};

/// Report both intermediate device storage requirements before launching the filter.
struct ScratchRequirements final {
  /// Bytes for half-precision pixels at output width and crop height.
  std::size_t horizontal_bytes = 0U;
  /// Bytes for half-precision pixels at full output resolution.
  std::size_t scaled_bytes = 0U;
};

/// Return no sizes for invalid crops, unrepresentable allocations or unavailable launch geometry.
[[nodiscard]] std::optional<ScratchRequirements> scratch_requirements(
    const Configuration& config) noexcept;
/// Queue horizontal and vertical filtering on a non-null stream, returning validation or CUDA
/// launch status.
[[nodiscard]] cudaError_t launch_scale(const void* source, std::size_t source_pitch,
                                       void* horizontal, void* scaled, const Configuration& config,
                                       cudaStream_t stream) noexcept;
/// Queue directional sharpening into pitched RGBA bytes with source alpha, returning validation or
/// launch errors.
[[nodiscard]] cudaError_t launch_sharpen(const void* source, std::size_t source_pitch,
                                         const void* scaled, std::uint8_t* target,
                                         std::size_t target_pitch, const Configuration& config,
                                         cudaStream_t stream) noexcept;
}  // namespace mmltk::backend::imaging::upscale::image_upscaler_nis
