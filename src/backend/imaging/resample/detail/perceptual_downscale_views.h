// SPDX-License-Identifier: MIT
#pragma once
#include <cstddef>
#include <cstdint>
#include "backend/imaging/resample/image_resize.h"

namespace mmltk::backend::imaging::resample::perceptual {
/// Choose integer filtering for exact ratios including unchanged positive dimensions, leaving copy
/// policy to the caller.
[[nodiscard]] RgbResizePath classify_geometry(std::uint32_t source_width,
                                              std::uint32_t source_height,
                                              std::uint32_t destination_width,
                                              std::uint32_t destination_height) noexcept;

/// Describe active storage copied by an unchanged-size operation.
struct IdentityCopyGeometry {
  /// Bytes per active scan line of one plane, excluding trailing padding.
  std::size_t row_bytes;
  /// One packed plane or three float planes.
  unsigned planes;
};

/// Derive checked row bytes and plane count, rejecting unknown formats and overflow.
IdentityCopyGeometry identity_geometry(const RgbImageLayout& layout);
/// Check positive extents, logical byte spans, strides, alignment and capacity, leaving device
/// admission to the CUDA owner.
std::size_t validate_view(const void* pointer, const RgbImageLayout& layout);

/// Return verified address spans and the copy decision for two compatible views.
struct ValidatedResize {
  /// Bytes through the last active source sample, including intervening gaps.
  std::size_t source_extent;
  /// Bytes through the final active destination sample, including intervening gaps.
  std::size_t destination_extent;
  /// Whether geometry and format permit copying without filtering.
  bool identity;

  /// Test whether an exact copy suffices for the validated operation.
  explicit operator bool() const noexcept { return identity; }
};

/// Reject enlargement, incompatible formats and overlaps except exact identity aliases, allowing
/// explicit RGB8 to planar conversion.
ValidatedResize validate_pair(RgbConstImageView source, RgbMutableImageView destination,
                              bool quantized_planar = false);
}  // namespace mmltk::backend::imaging::resample::perceptual
