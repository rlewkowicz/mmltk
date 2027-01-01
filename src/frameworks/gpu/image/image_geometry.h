#pragma once
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#if !defined(__CUDACC__)
#include "frameworks/reflection/reflection_metadata.h"
#endif
namespace mmltk::frameworks::gpu {
/// A rectangular pixel extent positioned within an image.
struct ImageRegion final {
  /// Horizontal pixel coordinate of the left edge.
  std::uint32_t x = 0U;
  /// Vertical pixel coordinate of the upper edge.
  std::uint32_t y = 0U;
  /// Number of columns covered by the rectangle.
  std::uint32_t width = 0U;
  /// Number of rows covered by the rectangle.
  std::uint32_t height = 0U;

  /// Require positive dimensions and exclusive edges representable in 32 bits.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return width != 0U && height != 0U &&
           static_cast<std::uint64_t>(x) + width <= std::numeric_limits<std::uint32_t>::max() &&
           static_cast<std::uint64_t>(y) + height <= std::numeric_limits<std::uint32_t>::max();
  }

  /// Compare the origin and both pixel extents.
  constexpr bool operator==(const ImageRegion&) const noexcept = default;
};
/// Describe how producer bytes are organized before display conversion.
enum class SourceLayout : std::uint8_t {
  /// Interleave three color channels at each pixel.
  Packed,
  /// Store three color channels in separate planes.
  Planar,
  /// Store luma followed by interleaved half-resolution chroma.
  Nv12,
  /// Arrange scalar numeric elements in pitched rows.
  Numeric,
  /// Treat each source element as one scalar packet byte.
  Packet
};
/// Identify source component order independently of byte representation.
enum class SourceChannels : std::uint8_t {
  /// Read color components in red, green, blue order.
  Rgb,
  /// Read color components in blue, green, red order.
  Bgr,
  /// Interpret luma and chroma components for NV12 storage.
  Yuv,
  /// Interpret one independent value per element.
  Scalar
};
#if !defined(__CUDACC__)
MMLTK_REFLECT_ENUM(SourceChannels)
#endif
/// Specify the numeric encoding of each stored source component.
enum class SourceElement : std::uint8_t {
  /// One unsigned byte per sample.
  U8 = 1,
  /// Two-byte unsigned integer sample.
  U16 = 2,
  /// Four-byte floating-point sample.
  F32 = 4,
  /// Eight-byte floating-point sample.
  F64 = 8,
  /// Four-byte signed integer sample.
  I32 = 12,
  /// Eight-byte signed integer sample.
  I64 = 16
};

/// Describe source dimensions, physical strides and position within the original image.
struct SourceImageLayout final {
  /// Organization of elements across pixels and planes.
  SourceLayout layout{};
  /// Meaning and order of stored components.
  SourceChannels channels{};
  /// Numeric representation, defaulting to unsigned bytes.
  SourceElement element = SourceElement::U8;
  /// Logical elements across a source row.
  std::uint32_t width{};
  /// Number of logical source rows.
  std::uint32_t height{};
  /// Byte stride between successive row starts.
  std::uint32_t row_bytes{};
  /// Byte distance to the next plane or zero for single-plane storage.
  std::uint32_t plane_bytes{};
  /// Horizontal offset of this view in original source coordinates.
  std::uint32_t origin_x{};
  /// Vertical offset of this view in original source coordinates.
  std::uint32_t origin_y{};

  /// Return the stored component size in bytes or zero for an unknown encoding.
  [[nodiscard]] constexpr std::uint32_t element_bytes() const noexcept {
    switch (element) {
      case SourceElement::U8:
        return 1;
      case SourceElement::U16:
        return 2;
      case SourceElement::I32:
      case SourceElement::F32:
        return 4;
      case SourceElement::I64:
      case SourceElement::F64:
        return 8;
    }
    return 0;
  }

  /// Compare the entire storage description including source origin.
  constexpr bool operator==(const SourceImageLayout&) const noexcept = default;
};

/// Describe a bounded source view relative to a producer's original byte allocation.
struct SourceImageView final {
  /// Layout used to interpret the accessible byte range.
  SourceImageLayout shape{};
  /// Byte displacement from the root allocation to this view.
  std::uint32_t offset{};
  /// Accessible bytes remaining from the view's start.
  std::uint32_t bytes{};

  /// Check extent, element alignment, row and plane coverage and format-specific constraints
  /// including even NV12 geometry.
  [[nodiscard]] constexpr bool fits(std::uint32_t extent) const noexcept {
    const auto& s = shape;
    const std::uint64_t element = s.element_bytes();
    if (!element || !s.width || !s.height || !s.row_bytes || s.row_bytes % element ||
        offset % element || offset > extent || bytes > extent - offset ||
        !ImageRegion{s.origin_x, s.origin_y, s.width, s.height}.valid())
      return false;
    const bool rgb = s.channels == SourceChannels::Rgb || s.channels == SourceChannels::Bgr;
    const auto row = element * s.width * (s.layout == SourceLayout::Packed ? 3U : 1U);
    if (row > s.row_bytes)
      return false;
    const auto plane = std::uint64_t{s.height - 1} * s.row_bytes + row;
    if (plane > bytes)
      return false;
    switch (s.layout) {
      case SourceLayout::Packed:
        return rgb && !s.plane_bytes;
      case SourceLayout::Planar:
        return rgb && s.plane_bytes >= plane && s.plane_bytes % element == 0 &&
               2ULL * s.plane_bytes + plane <= bytes;
      case SourceLayout::Nv12:
        return s.channels == SourceChannels::Yuv && element == 1 &&
               !((s.origin_x | s.origin_y | s.width | s.height) & 1U) && s.plane_bytes >= plane &&
               s.plane_bytes + std::uint64_t{s.height / 2 - 1} * s.row_bytes + row <= bytes;
      case SourceLayout::Numeric:
        return s.channels == SourceChannels::Scalar && !s.plane_bytes;
      case SourceLayout::Packet:
        return s.channels == SourceChannels::Scalar && !s.plane_bytes && element == 1;
    }
    return false;
  }

  /// Return the dense U8 RGB or BGR byte count for packed or planar storage, otherwise zero.
  [[nodiscard]] constexpr std::uint32_t dense_bytes(std::uint32_t extent) const noexcept {
    if (!fits(extent) || shape.element != SourceElement::U8)
      return 0;
    const auto plane = std::uint64_t{shape.width} * shape.height;
    if (shape.layout == SourceLayout::Packed && shape.row_bytes == 3ULL * shape.width)
      return static_cast<std::uint32_t>(plane * 3);
    if (shape.layout == SourceLayout::Planar && shape.row_bytes == shape.width &&
        shape.plane_bytes == plane)
      return static_cast<std::uint32_t>(plane * 3);
    return 0;
  }

  /// Measure bytes through the final used component, including gaps, returning zero for invalid
  /// views.
  [[nodiscard]] constexpr std::uint32_t covered_bytes(std::uint32_t extent) const noexcept {
    if (!fits(extent))
      return 0;
    const auto& s = shape;
    const auto channels = s.layout == SourceLayout::Packed ? 3U : 1U;
    const auto rows = s.layout == SourceLayout::Nv12 ? s.height / 2U : s.height;
    const auto planes = s.layout == SourceLayout::Planar ? 2U
                        : s.layout == SourceLayout::Nv12 ? 1U
                                                         : 0U;
    return planes * s.plane_bytes + (rows - 1) * s.row_bytes +
           channels * s.width * s.element_bytes();
  }

  /// Derive a bounded subview with adjusted origin and offsets, rejecting packet, numeric or
  /// incompatible regions.
  [[nodiscard]] constexpr std::optional<SourceImageView> crop(ImageRegion region,
                                                              std::uint32_t extent) const noexcept {
    if (!fits(extent) || !region.valid() || region.x + region.width > shape.width ||
        region.y + region.height > shape.height || shape.layout == SourceLayout::Packet ||
        shape.layout == SourceLayout::Numeric)
      return {};
    const auto horizontal = std::uint64_t{region.x} * shape.element_bytes() *
                            (shape.layout == SourceLayout::Packed ? 3U : 1U);
    const auto delta = horizontal + std::uint64_t{region.y} * shape.row_bytes;
    if (delta >= bytes)
      return {};
    auto child = *this;
    child.offset += static_cast<std::uint32_t>(delta);
    child.bytes -= static_cast<std::uint32_t>(delta);
    child.shape.origin_x += region.x;
    child.shape.origin_y += region.y;
    child.shape.width = region.width;
    child.shape.height = region.height;
    if (shape.layout == SourceLayout::Nv12)
      child.shape.plane_bytes -= (region.y / 2) * shape.row_bytes;
    if (!child.fits(extent))
      return {};
    return child;
  }

  /// Compare the layout, root offset and accessible length.
  constexpr bool operator==(const SourceImageView&) const noexcept = default;
};

/// Represent an exact backing-to-original pixel ratio for one axis.
struct ImageAxisScale final {
  /// Reduced numerator counting backing pixels.
  std::uint32_t backing_pixels = 1U;
  /// Reduced denominator counting original pixels.
  std::uint32_t original_pixels = 1U;

  /// Reduce the supplied dimensions by their common divisor, defaulting to unity if either is zero.
  [[nodiscard]] static constexpr ImageAxisScale From(const std::uint32_t backing,
                                                     const std::uint32_t original) noexcept {
    if (backing == 0U || original == 0U)
      return {};
    const std::uint32_t divisor = std::gcd(backing, original);
    return {
      .backing_pixels = backing / divisor,
      .original_pixels = original / divisor,
    };
  }

  /// Require a positive ratio in lowest terms.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return backing_pixels != 0U && original_pixels != 0U &&
           std::gcd(backing_pixels, original_pixels) == 1U;
  }

  /// Compare numerator and denominator exactly.
  constexpr bool operator==(const ImageAxisScale&) const noexcept = default;
};

/// Relate storage dimensions to a region in original image coordinates.
struct ImageGeometry final {
  /// Pixel columns present in the backing storage.
  std::uint32_t backing_width = 0U;
  /// Pixel rows present in the backing storage.
  std::uint32_t backing_height = 0U;
  /// Original image region represented by the entire backing.
  ImageRegion original_content{};
  /// Exact horizontal ratio of backing pixels to original pixels.
  ImageAxisScale scale_x{};
  /// Exact vertical ratio of backing pixels to original pixels.
  ImageAxisScale scale_y{};

  /// Require nonempty dimensions and reduced ratios mapping both original extents exactly to the
  /// backing.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return backing_width != 0U && backing_height != 0U && original_content.width != 0U &&
           original_content.height != 0U && scale_x.valid() && scale_y.valid() &&
           static_cast<std::uint64_t>(original_content.width) * scale_x.backing_pixels ==
               static_cast<std::uint64_t>(backing_width) * scale_x.original_pixels &&
           static_cast<std::uint64_t>(original_content.height) * scale_y.backing_pixels ==
               static_cast<std::uint64_t>(backing_height) * scale_y.original_pixels;
  }

  /// Compare dimensions, original region and both scale representations.
  constexpr bool operator==(const ImageGeometry&) const noexcept = default;
};
}  // namespace mmltk::frameworks::gpu
