#pragma once
#include <cstdint>

/// Share integer mask projection and overlay launch records.
namespace mmltk::backend::imaging::annotation::detail {
// CLEANUP-IGNORE: This fixed CUDA mapping ABI is unrelated to the presentation frame-signal layout.
/// Map a source crop through scaled output coordinates to a capture view.
struct ManualMaskMappingAbi {
  // CLEANUP-IGNORE: The mapping ABI's ordered dimensions are distinct kernel parameters, not a reusable scalar row.
  /// Full row stride of the source mask in pixels.
  std::uint32_t source_width = 0U;
  /// Source rows available for cropping.
  std::uint32_t source_height = 0U;
  /// First source column included in the crop.
  std::uint32_t source_crop_x = 0U;
  /// First source row included in the crop.
  std::uint32_t source_crop_y = 0U;
  /// Positive crop width contained within the source.
  std::uint32_t source_crop_width = 0U;
  /// Positive crop height contained within the source.
  std::uint32_t source_crop_height = 0U;
  /// Scaled canvas width in pixels before selecting a view.
  std::uint32_t output_width = 0U;
  /// Scaled canvas height in pixels before selecting a view.
  std::uint32_t output_height = 0U;
  /// First output column of the capture view.
  std::uint32_t view_x = 0U;
  /// First output row of the capture view.
  std::uint32_t view_y = 0U;

  /// Compare all source, crop, output and view coordinates.
  [[nodiscard]] constexpr bool operator==(const ManualMaskMappingAbi& other) const noexcept {
    return source_width == other.source_width && source_height == other.source_height &&
           source_crop_x == other.source_crop_x && source_crop_y == other.source_crop_y &&
           source_crop_width == other.source_crop_width &&
           source_crop_height == other.source_crop_height && output_width == other.output_width &&
           output_height == other.output_height && view_x == other.view_x && view_y == other.view_y;
  }
};
}  // namespace mmltk::backend::imaging::annotation::detail
