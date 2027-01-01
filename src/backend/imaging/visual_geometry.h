#pragma once
#include <algorithm>
#include <concepts>
#include <array>
#include <cstdint>
#include <limits>
#include <meta>
#include <optional>
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::imaging {
/// Represent image dimensions in pixels after orientation is applied.
struct VisualExtent final {
  /// Horizontal pixel count, zero for an empty width.
  std::uint32_t width = 0U;
  /// Vertical pixel count, zero for an empty height.
  std::uint32_t height = 0U;

  /// Require positive dimensions on both axes.
  [[nodiscard]] constexpr bool valid() const noexcept { return width != 0U && height != 0U; }

  /// Check that a nonempty extent stays within both supplied pixel limits.
  [[nodiscard]] constexpr bool fits_within(VisualExtent limit) const noexcept {
    return valid() && width <= limit.width && height <= limit.height;
  }

  /// Shrink only as needed to preserve the oriented aspect, rounding the derived dimension down to
  /// at least one pixel and returning empty for invalid inputs.
  [[nodiscard]] constexpr VisualExtent scaled_to_fit(VisualExtent limit) const noexcept {
    if (!valid() || !limit.valid())
      return {};
    if (fits_within(limit))
      return *this;
    const auto scaled_width = std::uint64_t{width} * limit.height;
    const auto scaled_height = std::uint64_t{height} * limit.width;
    if (scaled_height <= scaled_width)
      return {limit.width, std::max(1U, static_cast<std::uint32_t>(scaled_height / width))};
    return {std::max(1U, static_cast<std::uint32_t>(scaled_width / height)), limit.height};
  }

  /// Compare both pixel dimensions exactly.
  bool operator==(const VisualExtent&) const = default;
};

/// Locate a rectangular region using integer pixel offsets and spans.
struct VisualRegion final {
  /// Horizontal pixel offset of the region's left edge.
  std::uint32_t x = 0U;
  /// Vertical pixel offset of the region's top edge.
  std::uint32_t y = 0U;
  /// Number of columns covered from the left edge.
  std::uint32_t width = 0U;
  /// Number of rows covered from the top edge.
  std::uint32_t height = 0U;

  /// Require nonzero horizontal and vertical spans.
  [[nodiscard]] constexpr bool valid() const noexcept { return width != 0U && height != 0U; }

  /// Check complete containment of a nonempty rectangle using widened endpoint arithmetic.
  [[nodiscard]] constexpr bool fits_within(VisualExtent extent) const noexcept {
    return valid() && std::uint64_t{x} + width <= extent.width &&
           std::uint64_t{y} + height <= extent.height;
  }

  /// Compare a left, top, right, bottom box against the region edges, allowing equality at each
  /// edge.
  [[nodiscard]] constexpr bool contains(const std::array<float, 4>& box) const noexcept {
    return box[0] >= double(x) && box[1] >= double(y) && box[2] <= double(x) + width &&
           box[3] <= double(y) + height;
  }

  /// Compare both region offsets and both pixel spans.
  bool operator==(const VisualRegion&) const = default;
};
MMLTK_REFLECT_FIELDS(VisualExtent)
MMLTK_REFLECT_FIELDS(VisualRegion)

/// Visit each reflected unsigned pixel field of an extent or region independently of provenance and
/// product policy.
template <class Geometry, class Visitor>
  requires(std::same_as<Geometry, VisualExtent> || std::same_as<Geometry, VisualRegion>)
constexpr void visit_visual_geometry_members(Visitor&& visitor) {
  template for (constexpr auto member :
                std::define_static_array(std::meta::nonstatic_data_members_of(
                    ^^Geometry, std::meta::access_context::unchecked()))) {
    static_assert(std::same_as<typename[:std::meta::type_of(member):], std::uint32_t>);
    visitor.template operator()<member>();
  }
}

/// Scale every pixel field including offsets, returning empty on overflow and all zeros for a zero
/// factor.
template <class Geometry>
  requires(std::same_as<Geometry, VisualExtent> || std::same_as<Geometry, VisualRegion>)
[[nodiscard]] constexpr std::optional<Geometry> checked_visual_scale(const Geometry& source,
                                                                     const std::uint32_t scale) {
  Geometry result{};
  bool valid = true;
  visit_visual_geometry_members<Geometry>([&]<std::meta::info Member>() {
    if (scale != 0U && source.[:Member:] > std::numeric_limits<std::uint32_t>::max() / scale)
      valid = false;
    else
      result.[:Member:] = source.[:Member:] * scale;
  });
  if (!valid)
    return std::nullopt;
  return result;
}
}  // namespace mmltk::backend::imaging
