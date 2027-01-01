#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <optional>
#include <string>
#include <string_view>
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::imaging {
/// Geometry discriminator in the same order as the scene variant.
enum class AnnotationShape : std::uint8_t {
  /// Select a rectangular pixel region.
  Box,
  /// Represent foreground with dense or encoded coverage.
  Mask,
  /// Connect anchors with cubic curves.
  Spline,
  /// Mark one position in the image.
  Point,
  /// Connect labeled keypoints into a pose.
  Skeleton
};
/// Define how editing one tangent affects the opposite handle.
enum class AnnotationSplineHandleMode : std::uint8_t {
  /// Allow independent tangent directions.
  Corner,
  /// Keep opposing tangents aligned with independent lengths.
  Smooth,
  /// Keep opposing tangents aligned and equally long.
  Mirrored
};
MMLTK_REFLECT_ENUM(AnnotationShape)
MMLTK_REFLECT_ENUM(AnnotationSplineHandleMode)
/// Derive lowercase persisted names in contiguous enumerator order.
template <class Enum>
inline constexpr auto kAnnotationSceneNames = [] consteval {
  static_assert(frameworks::reflection::enum_values_match_positions<Enum>());
  constexpr auto entries = frameworks::reflection::enum_entries<Enum>();
  std::array<std::string_view, entries.size()> names{};
  for (const auto& entry : entries) {
    std::string name{entry.name};
    for (char& c : name)
      if (c >= 'A' && c <= 'Z')
        c = static_cast<char>(c - 'A' + 'a');
    names[static_cast<std::size_t>(entry.value)] = std::define_static_string(name);
  }
  return names;
}();

/// Look up an exact persisted spelling, returning no value for unknown names.
template <class Enum>
[[nodiscard]] constexpr std::optional<Enum> annotation_scene_value(
    const std::string_view name) noexcept {
  constexpr auto& names = kAnnotationSceneNames<Enum>;
  for (std::size_t index = 0; index < names.size(); ++index)
    if (names[index] == name)
      return static_cast<Enum>(index);
  return std::nullopt;
}
}  // namespace mmltk::backend::imaging
