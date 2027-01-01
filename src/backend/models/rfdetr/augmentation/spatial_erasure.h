#pragma once
#include "common/types/cuda_qualifiers.h"
#include "common/math/deterministic_sampling.h"
#include <cuda_runtime.h>
#include <cmath>
#include <cstdint>
#include "gpu_augment_types.h"
#include "backend/imaging/sampling.h"

namespace mmltk::backend::models::rfdetr::augment_math {
namespace sampling = mmltk::backend::imaging::sampling;
/// Odd 64-bit step separating successive counters before deterministic mixing.
inline constexpr std::uint64_t kGoldenRatio = 0x9e3779b97f4a7c15ULL;

/// Produces a reproducible 24-bit uniform draw in the half-open unit interval.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ float uniform01(const std::uint64_t key,
                                                                const std::uint64_t counter) {
  return static_cast<float>(
             (mmltk::common::math::deterministic_mix64(key + counter * kGoldenRatio) >> 40U) &
             0xFFFFFFULL) *
         (1.0F / 16777216.0F);
}

/// Tests an integer output pixel against keyed dropout and half-open center bounds shared by
/// images, previews and sparse masks.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ bool erases_pixel(
    const AugmentationSpatialErasure& erasure, const std::int64_t x, const std::int64_t y,
    const std::int64_t width, const std::int64_t height) {
  if (erasure.dropout_probability > 0.0F &&
      uniform01(erasure.key, static_cast<std::uint64_t>(y * width + x) * 32ULL + 0x100DULL) <
          erasure.dropout_probability) {
    return true;
  }
  if (erasure.rectangular == 0U) {
    return false;
  }
  const float center_x = sampling::normalized_pixel_center(x, width);
  const float center_y = sampling::normalized_pixel_center(y, height);
  return center_x >= erasure.x0 && center_x < erasure.x1 && center_y >= erasure.y0 &&
         center_y < erasure.y1;
}

/// Maps a normalized point to its support pixel before applying the same erasure rule as the
/// rendered image.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ bool erases_sample(
    const AugmentationSpatialErasure& erasure, const float x, const float y,
    const std::int64_t width, const std::int64_t height) {
  if (erasure.dropout_probability <= 0.0F && erasure.rectangular == 0U) {
    return false;
  }
  const auto pixel_x = sampling::support_pixel_index(x, width);
  const auto pixel_y = sampling::support_pixel_index(y, height);
  return erases_pixel(erasure, pixel_x, pixel_y, width, height);
}
}  // namespace mmltk::backend::models::rfdetr::augment_math
