#pragma once
#include <cstdint>
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::models::rfdetr {
enum class ComputePrecision : std::uint8_t { Float32, Float16, BFloat16 };
MMLTK_REFLECT_ENUM(ComputePrecision)
[[nodiscard]] constexpr bool precision_supported(ComputePrecision precision, int compute_major) noexcept {
 switch (precision) {
  case ComputePrecision::Float32: return true;
  case ComputePrecision::Float16: return compute_major >= 7;
  case ComputePrecision::BFloat16: return compute_major >= 8;
 }
 return false;
}
}  // namespace mmltk::backend::models::rfdetr
