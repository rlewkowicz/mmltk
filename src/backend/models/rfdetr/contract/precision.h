#pragma once
#include <cstdint>
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::models::rfdetr {
/// Native execution policy for model operations. Deployment graph conversion has its own precision.
enum class ComputePrecision : std::uint8_t {
  /// Run native operations in full precision.
  Float32,
  /// Use half precision for eligible operations and gradient scaling during training.
  Float16,
  /// Use bfloat16 for eligible operations without gradient scaling.
  BFloat16
};
MMLTK_REFLECT_ENUM(ComputePrecision)

/// Check the CUDA compute capability major version. Half requires at least seven,
/// bfloat16 at least eight. Reject unknown precision values.
[[nodiscard]] constexpr bool precision_supported(ComputePrecision precision,
                                                 int compute_major) noexcept {
  switch (precision) {
    case ComputePrecision::Float32:
      return true;
    case ComputePrecision::Float16:
      return compute_major >= 7;
    case ComputePrecision::BFloat16:
      return compute_major >= 8;
  }
  return false;
}
}  // namespace mmltk::backend::models::rfdetr
