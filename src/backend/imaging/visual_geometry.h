#pragma once
#include <concepts>
#include <array>
#include <cstdint>
#include <limits>
#include <meta>
#include <optional>
#include "src/frameworks/reflection/reflected_field_policy.h"
namespace mmltk::backend::imaging {
struct VisualExtent final {
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 [[nodiscard]] constexpr bool valid() const noexcept { return width != 0U && height != 0U; }
 bool operator==(const VisualExtent&) const = default;
};
struct VisualRegion final {
 std::uint32_t x = 0U;
 std::uint32_t y = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 [[nodiscard]] constexpr bool valid() const noexcept { return width != 0U && height != 0U; }
 [[nodiscard]] constexpr bool fits_within(VisualExtent extent) const noexcept { return valid() && std::uint64_t{x} + width <= extent.width && std::uint64_t{y} + height <= extent.height; }
 [[nodiscard]] constexpr bool contains(const std::array<float, 4>& box) const noexcept {
  return box[0] >= double(x) && box[1] >= double(y) && box[2] <= double(x) + width && box[3] <= double(y) + height;
 }
 bool operator==(const VisualRegion&) const = default;
};
MMLTK_REFLECT_FIELDS(VisualExtent)
MMLTK_REFLECT_FIELDS(VisualRegion)
// Pixel geometry only: provenance, normalized support and product policy stay with their owners.
template <class Geometry, class Visitor>
 requires(std::same_as<Geometry, VisualExtent> || std::same_as<Geometry, VisualRegion>)
constexpr void visit_visual_geometry_members(Visitor&& visitor) {
 template for (constexpr auto member : std::define_static_array(std::meta::nonstatic_data_members_of(^^Geometry, std::meta::access_context::unchecked()))) {
  static_assert(std::same_as<typename[:std::meta::type_of(member):], std::uint32_t>);
  visitor.template operator()<member>();
 }
}
template <class Geometry>
 requires(std::same_as<Geometry, VisualExtent> || std::same_as<Geometry, VisualRegion>)
[[nodiscard]] constexpr std::optional<Geometry> checked_visual_scale(const Geometry& source, const std::uint32_t scale) {
 Geometry result{};
 bool valid = true;
 visit_visual_geometry_members<Geometry>([&]<std::meta::info Member>() {
  if (scale != 0U && source.[:Member:] > std::numeric_limits<std::uint32_t>::max() / scale)
   valid = false;
  else
   result.[:Member:] = source.[:Member:] * scale;
 });
 if (!valid) return std::nullopt;
 return result;
}
}  // namespace mmltk::backend::imaging
