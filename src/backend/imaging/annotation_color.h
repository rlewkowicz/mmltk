#pragma once
#include <type_traits>
#include <compare>
#ifndef __CUDACC__
#include "frameworks/reflection/reflected_declarations.h"
#endif
/// Share pixel geometry, color selection and image processing contracts.
namespace mmltk::backend::imaging {
/// Persistent HSV channels in the order expected by annotation edits.
struct AnnotationColor final {
  /// Hue angle from zero through 360 degrees.
  float hue = 0.0F;
  /// Saturation fraction from zero through one.
  float saturation = 0.0F;
  /// Brightness fraction from zero through one.
  float value = 0.0F;
  /// Supply finite channel limits for validation by the ordered edit owner after decoding.
  template <float AnnotationColor::* Channel>
  [[nodiscard]] static consteval auto authoring_bounds();
  /// Require every component to satisfy its inclusive authoring bounds.
  [[nodiscard]] inline bool valid() const noexcept;
  /// Order colors lexicographically by hue, saturation and brightness.
  auto operator<=>(const AnnotationColor&) const = default;
};

static_assert(sizeof(AnnotationColor) == 3 * sizeof(float) &&
              std::is_standard_layout_v<AnnotationColor> &&
              std::is_trivially_copyable_v<AnnotationColor>);

/// Asymmetric distances from a swatch, using circular hue except for achromatic colors.
struct AssistColorSelection final {
  /// Activate color matching in the assist recipe.
  bool enabled = false;
  /// Reference color for measuring signed component differences. Use signed circular degrees for
  /// hue and compare only saturation and value when either color is achromatic.
  AnnotationColor swatch{};
  /// Negative distances defining the fully selected range.
  AnnotationColor core_minus{};
  /// Positive distances defining the fully selected range.
  AnnotationColor core_plus{};
  /// Negative limits of the transition beyond the core.
  AnnotationColor outer_minus{};
  /// Positive limits of the transition beyond the core.
  AnnotationColor outer_plus{};
  /// Require valid channels and each core distance within its corresponding outer distance, even
  /// when disabled.
  [[nodiscard]] inline bool valid() const noexcept;
  /// Compare activation, reference color and all four tolerances.
  bool operator==(const AssistColorSelection&) const = default;
};

static_assert(std::is_standard_layout_v<AssistColorSelection> &&
              std::is_trivially_copyable_v<AssistColorSelection>);
#ifndef __CUDACC__
template <float AnnotationColor::* Channel>
consteval auto AnnotationColor::authoring_bounds() {
  return frameworks::reflection::FieldConstraint{
    .finite = true,
    .has_minimum = true,
    .has_maximum = true,
    .minimum = 0,
    .maximum = Channel == &AnnotationColor::hue ? 360.0L : 1.0L};
}
MMLTK_REFLECT_FIELDS(AnnotationColor)

inline bool AnnotationColor::valid() const noexcept {
  bool valid = true;
  frameworks::reflection::visit_materialized_members<AnnotationColor>(
      [&]<class Channel>(const auto&) {
        valid = valid && frameworks::reflection::satisfies(this->*Channel::pointer,
                                                           authoring_bounds<Channel::pointer>());
      });
  return valid;
}
MMLTK_REFLECT_FIELDS(AssistColorSelection)

inline bool AssistColorSelection::valid() const noexcept {
  const auto ordered = [](const AnnotationColor& core, const AnnotationColor& outer) {
    bool result = core.valid() && outer.valid();
    frameworks::reflection::visit_materialized_members<AnnotationColor>(
        [&]<class Channel>(const auto&) {
          result = result && core.*Channel::pointer <= outer.*Channel::pointer;
        });
    return result;
  };
  return swatch.valid() && ordered(core_minus, outer_minus) && ordered(core_plus, outer_plus);
}
#endif
}  // namespace mmltk::backend::imaging
