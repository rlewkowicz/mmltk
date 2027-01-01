#pragma once
#include <cstdint>
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::data {
/// Chooses the source composition for benchmark compilation.
enum class BenchmarkDatasetVariant : std::uint8_t {
  /// Combines COCO training images with balanced Objects365 and Open Images samples.
  CocoCustom = 0,
  /// Uses COCONut training masks with unlabeled COCO and Objects365 additions.
  Coconut = 1,
  /// Uses configurable COCO training labels and optional supplemental inputs.
  Coco = 2
};
/// Chooses the validation labels and whether Objects365 validation participates.
enum class CoconutValidation : std::uint8_t {
  /// Combines relabeled COCO validation with Objects365 validation.
  Coconut = 0,
  /// Uses the original COCO validation annotations.
  Stock = 1,
  /// Uses relabeled COCO validation without the Objects365 validation addition.
  CoconutStock = 2
};
MMLTK_REFLECT_ENUM(BenchmarkDatasetVariant)
MMLTK_REFLECT_ENUM(CoconutValidation)

/// Retains requested benchmark settings including options hidden by the current recipe.
struct BenchmarkDatasetSelection {
  /// Determines the active recipe and which options take effect.
  BenchmarkDatasetVariant dataset = BenchmarkDatasetVariant::CocoCustom;
  /// Chooses the validation composition for COCO and COCONut recipes.
  CoconutValidation validation = CoconutValidation::Coconut;
  /// Requests recovery of missing masks from corresponding original annotations where supported.
  bool recover_dropped_masks = false;
  /// Selects COCONut training annotations for COCO images.
  bool coconut_masks = false;
  /// Adds unlabeled COCO images with the COCONut base release when training masks are enabled.
  bool include_unlabeled = false;
  /// Adds Objects365 training data from the large and extra-large COCONut releases.
  bool include_objects365 = false;

  /// Returns effective settings without modifying stored choices, enforcing COCO mask dependencies
  /// and selecting fixed training inputs for the other recipes.
  [[nodiscard]] constexpr BenchmarkDatasetSelection effective() const noexcept {
    auto value = *this;
    if (dataset == BenchmarkDatasetVariant::Coco) {
      if (validation == CoconutValidation::Coconut)
        value.validation = CoconutValidation::Stock;
      value.include_unlabeled &= coconut_masks;
      value.recover_dropped_masks &=
          coconut_masks || value.validation == CoconutValidation::CoconutStock;
    } else {
      value.coconut_masks = value.include_unlabeled = value.include_objects365 =
          dataset == BenchmarkDatasetVariant::Coconut;
    }
    return value;
  }

  /// Compares every stored choice including currently inactive options.
  bool operator==(const BenchmarkDatasetSelection&) const = default;
};
MMLTK_REFLECT_FIELDS(BenchmarkDatasetSelection)

/// Checks that both recipe and validation values belong to their declared enumerations.
[[nodiscard]] constexpr bool valid_benchmark_selection(
    BenchmarkDatasetSelection selection) noexcept {
  return mmltk::frameworks::reflection::enum_contains(selection.dataset) &&
         mmltk::frameworks::reflection::enum_contains(selection.validation);
}
}  // namespace mmltk::backend::data
