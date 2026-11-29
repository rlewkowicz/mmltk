#pragma once
#include <cstdint>
#include "src/frameworks/reflection/reflected_field_policy.h"
namespace mmltk::backend::imaging {
struct VisualExtent final {
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 [[nodiscard]] constexpr bool valid() const noexcept { return width != 0U && height != 0U; }
 bool operator == (const VisualExtent&) const = default;
};
struct VisualRegion final {
 std::uint32_t x = 0U;
 std::uint32_t y = 0U;
 std::uint32_t width = 0U;
 std::uint32_t height = 0U;
 [[nodiscard]] constexpr bool valid() const noexcept { return width != 0U && height != 0U; }
 bool operator == (const VisualRegion&) const = default;
};
MMLTK_REFLECT_FIELDS(VisualExtent)
MMLTK_REFLECT_FIELDS(VisualRegion)
}
