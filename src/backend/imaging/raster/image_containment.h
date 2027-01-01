#pragma once
#include <algorithm>
#include <cstdint>

namespace mmltk::backend::imaging::raster {
/// Byte channels used to fill uncovered atlas cells.
struct AtlasPaddingColor final {
  /// Red intensity outside the fitted image.
  std::uint8_t r;
  /// Green intensity outside the fitted image.
  std::uint8_t g;
  /// Blue intensity outside the fitted image.
  std::uint8_t b;
  /// Opacity of the surrounding padding.
  std::uint8_t a;
};

/// Shared opaque background used by thumbnail rendering and reference probes.
inline constexpr AtlasPaddingColor kAtlasPadding{24U, 18U, 35U, 255U};

/// Centered pixel rectangle preserving the source aspect ratio within a cell.
struct ImageContainRect final {
  /// Columns of padding preceding the image.
  std::uint32_t x = 0U;
  /// Rows of padding preceding the image.
  std::uint32_t y = 0U;
  /// Contained horizontal extent in pixels.
  std::uint32_t width = 0U;
  /// Contained vertical extent in pixels.
  std::uint32_t height = 0U;
  /// Compare position and dimensions of the fitted rectangle.
  bool operator==(const ImageContainRect&) const noexcept = default;
};

/// Fit and center an image with integer rounding and a one-pixel minimum. Any zero input extent
/// yields an empty rectangle.
[[nodiscard]] inline ImageContainRect contain_image(std::uint32_t source_width,
                                                    std::uint32_t source_height,
                                                    std::uint32_t cell_width,
                                                    std::uint32_t cell_height) noexcept {
  if (!source_width || !source_height || !cell_width || !cell_height)
    return {};
  auto width = cell_width;
  auto height = cell_height;
  if (static_cast<std::uint64_t>(source_width) * cell_height >
      static_cast<std::uint64_t>(source_height) * cell_width)
    height = std::max(1U, static_cast<std::uint32_t>(static_cast<std::uint64_t>(cell_width) *
                                                     source_height / source_width));
  else
    width = std::max(1U, static_cast<std::uint32_t>(static_cast<std::uint64_t>(cell_height) *
                                                    source_width / source_height));
  return {(cell_width - width) / 2U, (cell_height - height) / 2U, width, height};
}
}  // namespace mmltk::backend::imaging::raster
