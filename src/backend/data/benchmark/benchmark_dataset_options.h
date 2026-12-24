#pragma once
#include <cstdint>
#include "src/frameworks/reflection/reflection_metadata.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
namespace mmltk::backend::data {
enum class BenchmarkDatasetVariant : std::uint8_t { CocoCustom = 0, Coconut = 1, Coco = 2 };
enum class CoconutValidation : std::uint8_t { Coconut = 0, Stock = 1, CoconutStock = 2 };
MMLTK_REFLECT_ENUM(BenchmarkDatasetVariant)
MMLTK_REFLECT_ENUM(CoconutValidation)
struct BenchmarkDatasetSelection {
 BenchmarkDatasetVariant dataset = BenchmarkDatasetVariant::CocoCustom;
 CoconutValidation validation = CoconutValidation::Coconut;
 bool recover_dropped_masks = false;
 bool coconut_masks = false;
 bool include_unlabeled = false;
 bool include_objects365 = false;
 // Retain hidden choices in settings. Only effective choices enter the compiler.
 [[nodiscard]] constexpr BenchmarkDatasetSelection effective() const noexcept {
  auto value = *this;
  if (dataset == BenchmarkDatasetVariant::Coco) {
   if (validation == CoconutValidation::Coconut) value.validation = CoconutValidation::Stock;
   value.include_unlabeled &= coconut_masks;
   value.recover_dropped_masks &= coconut_masks || value.validation == CoconutValidation::CoconutStock;
  } else {
   value.coconut_masks = value.include_unlabeled = value.include_objects365 = dataset == BenchmarkDatasetVariant::Coconut;
  }
  return value;
 }
 bool operator==(const BenchmarkDatasetSelection&) const = default;
};
MMLTK_REFLECT_FIELDS(BenchmarkDatasetSelection)
[[nodiscard]] constexpr bool valid_benchmark_selection(BenchmarkDatasetSelection selection) noexcept {
 return mmltk::frameworks::reflection::enum_contains(selection.dataset) && mmltk::frameworks::reflection::enum_contains(selection.validation);
}
}  // namespace mmltk::backend::data
