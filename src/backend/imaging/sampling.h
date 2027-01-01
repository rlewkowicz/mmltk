#pragma once
#include "common/types/cuda_qualifiers.h"
#include "common/types/ordered_run.h"
#include <cuda_runtime.h>
#include <cmath>
#include <concepts>
#include <algorithm>
#include <array>
#include <span>
#include <stdexcept>
#include <cstddef>
#include <cstdint>

/// Share coordinate transforms, pixel interpolation and run-length mask queries between host and
/// device code.
namespace mmltk::backend::imaging::sampling {
/// Transform a point with six row-major coefficients of a two-dimensional affine map.
[[nodiscard]] MMLTK_HOST_DEVICE inline float2 affine_point(const float* transform, float x,
                                                           float y) noexcept {
  return {transform[0] * x + transform[1] * y + transform[2],
          transform[3] * x + transform[4] * y + transform[5]};
}

/// Project an edge with separate rounding after each operation to align preview bounds with
/// rasterization.
[[nodiscard]] MMLTK_HOST_DEVICE inline float project_pixel_edge(float value, float source,
                                                                float target,
                                                                float scale) noexcept {
#ifdef __CUDA_ARCH__
  return __fadd_rn(target, __fmul_rn(__fsub_rn(value, source), scale));
#else
  const volatile float delta = value - source;
  const volatile float scaled = delta * scale;
  return target + scaled;
#endif
}

/// Return the normalized coordinate halfway through a pixel of a positive extent.
[[nodiscard]] MMLTK_HOST_DEVICE inline float normalized_pixel_center(std::int64_t pixel,
                                                                     std::int64_t extent) noexcept {
  return (static_cast<float>(pixel) + 0.5F) / static_cast<float>(extent);
}

/// Pair the chosen neighboring indices with the relative interpolation weight along one axis.
template <std::integral Index>
struct BilinearAxis {
  /// Lower sample index selected by the caller's coordinate and clamping rules.
  Index low;
  /// Next sample index capped at the last pixel.
  Index high;
  /// Continuous coordinate minus the chosen lower index, without further clamping.
  float fraction;
};

/// Use the caller's valid lower index and positive extent to derive the upper neighbor and relative
/// fraction.
template <std::integral Index>
[[nodiscard]] MMLTK_HOST_DEVICE constexpr BilinearAxis<Index> bilinear_axis(float coordinate,
                                                                            Index low,
                                                                            Index extent) noexcept {
  const auto high = low < extent - 1 ? low + 1 : extent - 1;
  return {low, static_cast<Index>(high), coordinate - static_cast<float>(low)};
}

/// Closed normalized left, top, right and bottom limits, all zero for empty mask support.
using SupportBounds = std::array<float, 4>;

/// Return zero bounds for no runs. Otherwise bound foreground conservatively, rejecting zero
/// extents, empty runs, overlap and out-of-range positions.
template <typename Run>
[[nodiscard]] SupportBounds rle_support_bounds(std::span<const Run> runs, std::uint32_t width,
                                               std::uint32_t height) {
  if (runs.empty())
    return {};
  if (width == 0 || height == 0)
    throw std::invalid_argument("mask support requires positive dimensions");
  SupportBounds bounds{1, 1, 0, 0};
  const auto image_width = static_cast<float>(width), image_height = static_cast<float>(height);
  std::uint64_t previous_end = 0;
  for (const auto& run : runs) {
    const auto [start, length] = run;
    const auto end = common::types::ordered_run_end(start, length, previous_end,
                                                    static_cast<std::uint64_t>(width) * height);
    if (!end)
      throw std::runtime_error(
          "mask_rle run is empty, overlaps a previous run, or exceeds compiled image bounds");
    previous_end = *end;
    const auto first_y = static_cast<std::uint64_t>(start) / width;
    const auto last_y = (*end - 1) / width;
    bounds[0] = std::min(
        bounds[0], first_y == last_y ? static_cast<float>(start % width) / image_width : 0.0F);
    bounds[2] = std::max(bounds[2], first_y == last_y
                                        ? static_cast<float>((*end - 1) % width + 1) / image_width
                                        : 1.0F);
    bounds[1] = std::min(bounds[1], static_cast<float>(first_y) / image_height);
    bounds[3] = std::max(bounds[3], static_cast<float>(last_y + 1) / image_height);
  }
  return bounds;
}

/// Round a normalized coordinate to the nearest pixel center and clamp to the positive axis extent.
[[nodiscard]] MMLTK_HOST_DEVICE inline std::int64_t support_pixel_index(
    float coordinate, std::int64_t extent) noexcept {
  return static_cast<std::int64_t>(
      fminf(static_cast<float>(extent - 1),
            fmaxf(0.0F, nearbyintf(coordinate * static_cast<float>(extent) - 0.5F))));
}

/// Binary-search ordered disjoint runs for a flattened pixel index, returning false for an empty
/// list.
template <typename Run>
[[nodiscard]] MMLTK_HOST_DEVICE bool rle_support_contains(const Run* runs, std::size_t count,
                                                          std::uint64_t pixel) noexcept {
  std::size_t low = 0, high = count;
  while (low < high) {
    const auto middle = low + (high - low) / 2;
    if (runs[middle].start <= pixel)
      low = middle + 1;
    else
      high = middle;
  }
  return low != 0 && pixel - runs[low - 1].start < runs[low - 1].length;
}
}  // namespace mmltk::backend::imaging::sampling
