#pragma once
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>

namespace mmltk::backend::imaging::raster::detail {
/// Queue semantic blending into a pitched clean image and return CUDA launch status.
int composite_caption_source(std::uint8_t*, std::size_t, const std::uint8_t*, std::size_t, unsigned,
                             unsigned, cudaStream_t);

/// Describe one opaque caption rectangle and its glyph intervals.
struct CaptionCommand final {
  /// Atlas row group containing the class name.
  std::uint32_t name;
  /// Total background width including suffix and margins in pixels.
  std::uint32_t width;
  /// Packed background RGB with red in the low byte.
  std::uint32_t color;
  /// Left destination column before clipping.
  int x;
  /// Top destination row before clipping.
  int y;

  /// Locate one suffix character within the rendered caption.
  struct SuffixGlyph final {
    /// Atlas glyph index following the class catalog.
    std::uint32_t row;
    /// First local column occupied by this glyph.
    std::uint32_t begin;
    /// Exclusive local column at the next pen position.
    std::uint32_t end;
  };

  /// Up to 32 ordered intervals searched during painting.
  SuffixGlyph suffix[32]{};
  /// Number of populated glyph intervals.
  std::uint32_t suffix_count = 0;
  /// Original class background width before suffix expansion.
  std::uint32_t name_width = 0;
};

/// Clear the priority plane and queue ordered claim and shade passes, returning the first CUDA
/// failure.
int paint_captions(std::uint8_t*, std::size_t, unsigned, unsigned, const std::uint8_t*, std::size_t,
                   const CaptionCommand*, unsigned, std::uint32_t*, std::size_t, cudaStream_t);
}  // namespace mmltk::backend::imaging::raster::detail
