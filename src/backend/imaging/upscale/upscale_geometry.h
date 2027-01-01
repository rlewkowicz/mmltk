#pragma once
#include <cstddef>
#include <cstdint>

namespace mmltk::backend::imaging::upscale {
/// Expand each input axis fourfold for every upscaling method.
inline constexpr std::uint32_t kImageUpscalerOutputScale = 4U;
/// Allocate four bytes per packed RGBA output pixel.
inline constexpr std::size_t kUpscalerRgbaBytes = 4U;

/// Compute an enlarged pixel dimension in 64 bits before checking narrower destination limits.
[[nodiscard]] constexpr std::uint64_t upscaled_extent(std::uint32_t extent) noexcept {
  return std::uint64_t{extent} * kImageUpscalerOutputScale;
}
}  // namespace mmltk::backend::imaging::upscale
