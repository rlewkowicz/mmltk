#pragma once
#include <cstdint>
#include <limits>
#include <numeric>
#include <optional>
#if !defined(__CUDACC__)
#include "src/frameworks/reflection/reflection_metadata.h"
#endif
namespace mmltk::frameworks::gpu {
struct ImageRegion final {
 std::uint32_t x = 0U;
 std::uint32_t y = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 [[nodiscard]] constexpr bool valid() const noexcept {
  return width != 0U && height != 0U && static_cast<std::uint64_t>(x) + width <= std::numeric_limits<std::uint32_t>::max() &&
         static_cast<std::uint64_t>(y) + height <= std::numeric_limits<std::uint32_t>::max();
 }
 constexpr bool operator==(const ImageRegion&) const noexcept = default;
};
// Source storage is independent of the Firefox-owned RGBA display descriptor.
enum class SourceLayout : std::uint8_t { Packed, Planar, Nv12, Numeric, Packet };
enum class SourceChannels : std::uint8_t { Rgb, Bgr, Yuv, Scalar };
#if !defined(__CUDACC__)
MMLTK_REFLECT_ENUM(SourceChannels)
#endif
enum class SourceElement : std::uint8_t { U8 = 1, U16 = 2, F32 = 4, F64 = 8, I32 = 12, I64 = 16 };
struct SourceImageLayout final {
 SourceLayout layout{};
 SourceChannels channels{};
 SourceElement element = SourceElement::U8;
 std::uint32_t width{}, height{}, row_bytes{}, plane_bytes{};
 std::uint32_t origin_x{}, origin_y{};
 [[nodiscard]] constexpr std::uint32_t element_bytes() const noexcept {
  switch (element) {
   case SourceElement::U8: return 1;
   case SourceElement::U16: return 2;
   case SourceElement::I32:
   case SourceElement::F32: return 4;
   case SourceElement::I64:
   case SourceElement::F64: return 8;
  }
  return 0;
 }
 constexpr bool operator==(const SourceImageLayout&) const noexcept = default;
};
struct SourceImageView final {
 SourceImageLayout shape{};
 std::uint32_t offset{};
 std::uint32_t bytes{};
 [[nodiscard]] constexpr bool fits(std::uint32_t extent) const noexcept {
  const auto& s = shape;
  const std::uint64_t element = s.element_bytes();
  if (!element || !s.width || !s.height || !s.row_bytes || s.row_bytes % element || offset % element || offset > extent || bytes > extent - offset ||
      !ImageRegion{s.origin_x, s.origin_y, s.width, s.height}.valid())
   return false;
  const bool rgb = s.channels == SourceChannels::Rgb || s.channels == SourceChannels::Bgr;
  const auto row = element * s.width * (s.layout == SourceLayout::Packed ? 3U : 1U);
  if (row > s.row_bytes) return false;
  const auto plane = std::uint64_t{s.height - 1} * s.row_bytes + row;
  if (plane > bytes) return false;
  switch (s.layout) {
   case SourceLayout::Packed: return rgb && !s.plane_bytes;
   case SourceLayout::Planar: return rgb && s.plane_bytes >= plane && s.plane_bytes % element == 0 && 2ULL * s.plane_bytes + plane <= bytes;
   case SourceLayout::Nv12:
    return s.channels == SourceChannels::Yuv && element == 1 && !((s.origin_x | s.origin_y | s.width | s.height) & 1U) && s.plane_bytes >= plane &&
           s.plane_bytes + std::uint64_t{s.height / 2 - 1} * s.row_bytes + row <= bytes;
   case SourceLayout::Numeric: return s.channels == SourceChannels::Scalar && !s.plane_bytes;
   case SourceLayout::Packet: return s.channels == SourceChannels::Scalar && !s.plane_bytes && element == 1;
  }
  return false;
 }
 // Dense original completion proves every byte in the root. Pitched
 // gaps and a partial final word need explicit producer initialization.
 [[nodiscard]] constexpr std::uint32_t dense_bytes(std::uint32_t extent) const noexcept {
  if (!fits(extent) || shape.element != SourceElement::U8) return 0;
  const auto plane = std::uint64_t{shape.width} * shape.height;
  if (shape.layout == SourceLayout::Packed && shape.row_bytes == 3ULL * shape.width) return static_cast<std::uint32_t>(plane * 3);
  if (shape.layout == SourceLayout::Planar && shape.row_bytes == shape.width && shape.plane_bytes == plane) return static_cast<std::uint32_t>(plane * 3);
  return 0;
 }
 // Minimal span of the validated rows, including inter-row and inter-plane
 // gaps but excluding any unused tail of the original grant.
 [[nodiscard]] constexpr std::uint32_t covered_bytes(std::uint32_t extent) const noexcept {
  if (!fits(extent)) return 0;
  const auto& s = shape;
  const auto channels = s.layout == SourceLayout::Packed ? 3U : 1U;
  const auto rows = s.layout == SourceLayout::Nv12 ? s.height / 2U : s.height;
  const auto planes = s.layout == SourceLayout::Planar ? 2U : s.layout == SourceLayout::Nv12 ? 1U : 0U;
  return planes * s.plane_bytes + (rows - 1) * s.row_bytes + channels * s.width * s.element_bytes();
 }
 [[nodiscard]] constexpr std::optional<SourceImageView> crop(ImageRegion region, std::uint32_t extent) const noexcept {
  if (!fits(extent) || !region.valid() || region.x + region.width > shape.width || region.y + region.height > shape.height || shape.layout == SourceLayout::Packet ||
      shape.layout == SourceLayout::Numeric)
   return {};
  const auto horizontal = std::uint64_t{region.x} * shape.element_bytes() * (shape.layout == SourceLayout::Packed ? 3U : 1U);
  const auto delta = horizontal + std::uint64_t{region.y} * shape.row_bytes;
  if (delta >= bytes) return {};
  auto child = *this;
  child.offset += static_cast<std::uint32_t>(delta);
  child.bytes -= static_cast<std::uint32_t>(delta);
  child.shape.origin_x += region.x;
  child.shape.origin_y += region.y;
  child.shape.width = region.width;
  child.shape.height = region.height;
  if (shape.layout == SourceLayout::Nv12) child.shape.plane_bytes -= (region.y / 2) * shape.row_bytes;
  if (!child.fits(extent)) return {};
  return child;
 }
 constexpr bool operator==(const SourceImageView&) const noexcept = default;
};
struct ImageAxisScale final {
 std::uint32_t backing_pixels = 1U;
 std::uint32_t original_pixels = 1U;
 [[nodiscard]] static constexpr ImageAxisScale From(const std::uint32_t backing, const std::uint32_t original) noexcept {
  if (backing == 0U || original == 0U) return {};
  const std::uint32_t divisor = std::gcd(backing, original);
  return {
   .backing_pixels = backing / divisor,
   .original_pixels = original / divisor,
  };
 }
 [[nodiscard]] constexpr bool valid() const noexcept { return backing_pixels != 0U && original_pixels != 0U && std::gcd(backing_pixels, original_pixels) == 1U; }
 constexpr bool operator==(const ImageAxisScale&) const noexcept = default;
};
struct ImageGeometry final {
 std::uint32_t backing_width = 0U;
 std::uint32_t backing_height = 0U;
 ImageRegion original_content{};
 ImageAxisScale scale_x{};
 ImageAxisScale scale_y{};
 [[nodiscard]] constexpr bool valid() const noexcept {
  return backing_width != 0U && backing_height != 0U && original_content.width != 0U && original_content.height != 0U && scale_x.valid() && scale_y.valid() &&
         static_cast<std::uint64_t>(original_content.width) * scale_x.backing_pixels == static_cast<std::uint64_t>(backing_width) * scale_x.original_pixels &&
         static_cast<std::uint64_t>(original_content.height) * scale_y.backing_pixels == static_cast<std::uint64_t>(backing_height) * scale_y.original_pixels;
 }
 constexpr bool operator==(const ImageGeometry&) const noexcept = default;
};
}  // namespace mmltk::frameworks::gpu
