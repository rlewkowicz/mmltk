#pragma once
#include <array>
#include <cstddef>
#include <meta>
#include <type_traits>
#include <utility>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "frameworks/reflection/field_policy.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::models::rfdetr {
/// Defines the chance and strength interval for one augmentation family.
struct AugmentationGroupConfig {
  /// Compare activation probability and both strength endpoints.
  bool operator==(const AugmentationGroupConfig&) const = default;
  /// Chance of applying this family, from zero to one.
  MMLTK_UNIT_FLOAT MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::UnitInterval) float probability = 0.0F;
  /// Lowest normalized strength, at most the upper endpoint.
  MMLTK_UNIT_FLOAT MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::UnitInterval) float min_strength = 0.0F;
  /// Highest normalized strength, at least the lower endpoint.
  MMLTK_UNIT_FLOAT MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::UnitInterval) float max_strength = 0.0F;
};

/// Apply each default family with probability 0.25 and strength from 0.0375 to 0.375.
inline constexpr AugmentationGroupConfig kDefaultAugmentationGroup{0.25F, 0.0375F, 0.375F};

/// Configures GPU image transformations and copy-paste sampling.
struct GpuAugmentationConfig {
  /// Compare all transform groups, switches and copy-paste probability.
  bool operator==(const GpuAugmentationConfig&) const = default;
  /// Permit randomized training transformations when set.
  bool enabled = false;
  /// Use perceptual filtering when reducing image dimensions.
  bool perceptual_downscale = false;
  /// Sampling policy for spatial changes to images and annotations.
  AugmentationGroupConfig geometry = kDefaultAugmentationGroup;
  /// Strength and probability of resize augmentation.
  AugmentationGroupConfig resize = kDefaultAugmentationGroup;
  /// Distribution of color changes applied to training images.
  AugmentationGroupConfig color = kDefaultAugmentationGroup;
  /// Sampling policy for synthetic image noise.
  AugmentationGroupConfig noise = kDefaultAugmentationGroup;
  /// Frequency and severity of blur transformations.
  AugmentationGroupConfig blur = kDefaultAugmentationGroup;
  // CLEANUP-IGNORE: Occlusion remains a named generated field rather than an opaque indexed augmentation entry.
  /// Controls how often and how strongly image content is obscured.
  AugmentationGroupConfig occlusion = kDefaultAugmentationGroup;
  /// Probability of copy-paste augmentation when enabled, defaulting to 0.8.
  MMLTK_UNIT_FLOAT MMLTK_PRESENTATION(
      mmltk::frameworks::reflection::PresentationKind::UnitInterval) float copy_paste_probability =
      0.80F;

  /// Require both the master switch and a positive copy-paste probability.
  [[nodiscard]] constexpr bool copy_paste_enabled() const noexcept {
    return enabled && copy_paste_probability > 0.0F;
  }
};
// CLEANUP-IGNORE: Reflection registration and policy audits are declarative inventories of different canonical types.
MMLTK_REFLECT_FIELDS(AugmentationGroupConfig)
// CLEANUP-IGNORE: Reflection inventory entries intentionally share one declarative spelling per canonical type.
MMLTK_REFLECT_FIELDS(GpuAugmentationConfig)
static_assert(
    mmltk::frameworks::reflection::reflected_policies_are_valid<AugmentationGroupConfig>());
static_assert(mmltk::frameworks::reflection::reflected_policies_are_valid<GpuAugmentationConfig>());
static_assert(
    mmltk::frameworks::reflection::reflected_defaults_are_valid<AugmentationGroupConfig>());
static_assert(mmltk::frameworks::reflection::reflected_defaults_are_valid<GpuAugmentationConfig>());
/// Reflected group members visited when checking strength intervals. Preserve declaration order
/// independently of ungrouped switches and copy-paste settings.
inline constexpr auto kGpuAugmentationGroups = [] consteval {
  /// Pointer to an augmentation family within the complete GPU configuration.
  using Group = AugmentationGroupConfig GpuAugmentationConfig::*;
  std::vector<Group> groups;
  frameworks::reflection::visit_materialized_members<GpuAugmentationConfig>(
      [&]<class Field>(const auto&) {
        if constexpr (std::is_same_v<std::remove_cv_t<decltype(Field::pointer)>, Group>)
          groups.push_back(Field::pointer);
      });
  return std::define_static_array(groups);
}();

/// Accept equal strength bounds and reject a reversed interval.
[[nodiscard]] constexpr bool augmentation_group_relationship_valid(
    const AugmentationGroupConfig& group) noexcept {
  return group.min_strength <= group.max_strength;
}

/// Check endpoint ordering across every reflected augmentation family.
[[nodiscard]] constexpr bool gpu_augmentation_relationships_valid(
    const GpuAugmentationConfig& config) noexcept {
  return [&]<std::size_t... I>(std::index_sequence<I...>) {
    return (augmentation_group_relationship_valid(config.*kGpuAugmentationGroups[I]) && ...);
  }(std::make_index_sequence<kGpuAugmentationGroups.size()>{});
}

/// Require valid scalar ranges and ordered strength intervals throughout.
[[nodiscard]] constexpr bool gpu_augmentation_config_valid(
    const GpuAugmentationConfig& config) noexcept {
  return !mmltk::frameworks::reflection::validate_reflected_fields(config).has_value() &&
         gpu_augmentation_relationships_valid(config);
}
}  // namespace mmltk::backend::models::rfdetr
