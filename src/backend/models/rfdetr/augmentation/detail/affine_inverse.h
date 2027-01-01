#pragma once
#include <cmath>
#include <span>
#include <stdexcept>
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"

/// Shares deterministic affine and spatial effect calculations across annotation and image paths.
namespace mmltk::backend::models::rfdetr::augment_math {
/// Returns the signed area multiplier of the linear part of a row-major affine transform.
[[nodiscard]] constexpr float affine_determinant(
    std::span<const float, kAugmentationTransformSize> transform) noexcept {
  return transform[0] * transform[4] - transform[1] * transform[3];
}

/// Recovers the geometric mean forward scale from a nonsingular inverse transform.
[[nodiscard]] inline float donor_scale(
    std::span<const float, kAugmentationTransformSize> inverse) noexcept {
  return 1.0F / std::sqrt(std::abs(affine_determinant(inverse)));
}

/// Writes the affine inverse into separate storage and throws the supplied diagnostic for a zero or
/// nonfinite determinant.
inline void invert_affine(std::span<const float, kAugmentationTransformSize> inverse,
                          std::span<float, kAugmentationTransformSize> forward,
                          const char* singular) {
  const float det = affine_determinant(inverse);
  if (!std::isfinite(det) || det == 0.F)
    throw std::invalid_argument(singular);
  forward[0] = inverse[4] / det;
  forward[1] = -inverse[1] / det;
  forward[3] = -inverse[3] / det;
  forward[4] = inverse[0] / det;
  forward[2] = -(forward[0] * inverse[2] + forward[1] * inverse[5]);
  forward[5] = -(forward[3] * inverse[2] + forward[4] * inverse[5]);
}
}  // namespace mmltk::backend::models::rfdetr::augment_math
