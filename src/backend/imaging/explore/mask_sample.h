#pragma once
#include "common/types/cuda_qualifiers.h"
#include <cstdint>
#include "detail/explore_render_cuda_abi.h"
#include "backend/imaging/sampling.h"

namespace mmltk::backend::imaging::explore::detail {
/// Map a normalized sample through the inverse affine transform and search valid foreground runs.
/// Missing or out-of-range support returns false.
[[nodiscard]] MMLTK_HOST_DEVICE inline bool sample_annotation_mask(
    const ExploreRenderRlePairAbi* pairs, const ExploreRenderAnnotationDescriptorAbi& annotation,
    const std::uint32_t capacity, const std::uint32_t width, const std::uint32_t height,
    const float x, const float y) noexcept {
  if (!annotation.mask_present || !pairs || width == 0U || height == 0U ||
      annotation.rle_offset > capacity || annotation.rle_count > capacity - annotation.rle_offset ||
      annotation.rle_count == 0U || x < annotation.mask_bounds[0] ||
      x > annotation.mask_bounds[2] || y < annotation.mask_bounds[1] ||
      y > annotation.mask_bounds[3])
    return false;
  /// Share pixel indexing and interval lookup with other imaging kernels.
  namespace sampling = mmltk::backend::imaging::sampling;
  const auto [sx, sy] = sampling::affine_point(annotation.inverse, x, y);
  if (sx < 0.0F || sx > 1.0F || sy < 0.0F || sy > 1.0F)
    return false;
  const auto pixel =
      sampling::support_pixel_index(sy, height) * width + sampling::support_pixel_index(sx, width);
  return sampling::rle_support_contains(pairs + annotation.rle_offset, annotation.rle_count, pixel);
}

/// Use exact mask membership when present, otherwise test half-open box edges.
[[nodiscard]] MMLTK_HOST_DEVICE inline bool sample_annotation_support(
    const ExploreRenderRlePairAbi* pairs, const ExploreRenderAnnotationDescriptorAbi& annotation,
    std::uint32_t capacity, std::uint32_t width, std::uint32_t height, float x, float y) noexcept {
  if (annotation.mask_present)
    return sample_annotation_mask(pairs, annotation, capacity, width, height, x, y);
  return x >= annotation.box_xyxy[0] && x < annotation.box_xyxy[2] && y >= annotation.box_xyxy[1] &&
         y < annotation.box_xyxy[3];
}
}  // namespace mmltk::backend::imaging::explore::detail
