#pragma once
#ifdef __CUDACC__
#include <cuda_runtime.h>
#include <cmath>
#include <type_traits>
#include "backend/data/catalog/keypoint_visibility.h"
#include "backend/data/compiled/compiled_format.h"
#include "backend/data/loading/compiled_slice.h"
#include "backend/imaging/sampling.h"
#include "backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "backend/models/rfdetr/augmentation/spatial_erasure.h"

namespace mmltk::backend::models::rfdetr::compiled_annotation {
/// Uses the imaging sampler's affine and pixel conventions for compiled targets.
namespace sampling = imaging::sampling;
/// Reads category, pixel box and mask metadata directly from compiled instance records.
using data::PackedInstance;

/// Holds normalized axis-aligned edges for device projection.
struct Box {
  /// Horizontal position of the left edge in image widths.
  float x0;
  /// Vertical position of the top edge in image heights.
  float y0;
  /// Horizontal position of the right edge in image widths.
  float x1;
  /// Vertical position of the bottom edge in image heights.
  float y1;
};

/// Normalizes packed pixel edges using the projection dimensions.
__device__ inline Box box_of(const PackedInstance& label, const TargetProjection& p) {
  const float sx = 1.F / static_cast<float>(p.width), sy = 1.F / static_cast<float>(p.height);
  return {label.bbox_x1 * sx, label.bbox_y1 * sy, label.bbox_x2 * sx, label.bbox_y2 * sy};
}

/// Encloses the four transformed corners and clips to the unit image.
__device__ inline Box transform(Box input, const float* forward) {
  Box output{1, 1, 0, 0};
  for (unsigned i = 0; i < 4; ++i) {
    const auto q =
        sampling::affine_point(forward, i & 1 ? input.x1 : input.x0, i & 2 ? input.y1 : input.y0);
    output.x0 = fminf(output.x0, q.x);
    output.x1 = fmaxf(output.x1, q.x);
    output.y0 = fminf(output.y0, q.y);
    output.y1 = fmaxf(output.y1, q.y);
  }
  return {fmaxf(0.F, output.x0), fmaxf(0.F, output.y0), fminf(1.F, output.x1),
          fminf(1.F, output.y1)};
}

/// Checks an inverse-mapped point against available runs when requested, otherwise against the
/// packed box.
__device__ inline bool contains(const TargetProjection& p, const data::NumericSlice& slice,
                                const PackedInstance& label, const float* inverse, float x, float y,
                                bool use_runs) {
  const auto q = sampling::affine_point(inverse, x, y);
  if (q.x < 0 || q.y < 0 || q.x > 1 || q.y > 1)
    return false;
  if (use_runs && label.mask_rle_pairs)
    return slice.contains(label, sampling::support_pixel_index(q.y, p.height) * p.width +
                                     sampling::support_pixel_index(q.x, p.width));
  const auto box = box_of(label, p);
  return q.x >= box.x0 && q.x <= box.x1 && q.y >= box.y0 && q.y <= box.y1;
}

/// Tests whether the supplied donor covers a source sample, excluding empty masked pastes and donor
/// rows.
__device__ inline bool pasted(const TargetProjection& p, const PackedInstance& label, float x,
                              float y) {
  if (!p.has_paste || p.donor)
    return false;
  return (!p.paste_masked || label.mask_rle_pairs) &&
         contains(p, p.inputs.donor, label, p.paste_inverse, x, y, p.paste_masked);
}

/// Loads the admitted donor only for source rows needing an occlusion check.
__device__ inline bool pasted(const TargetProjection& p, float x, float y) {
  if (!p.has_paste || p.donor)
    return false;
  return pasted(p, p.inputs.donor.instance(p.paste_ordinal), x, y);
}

/// Emits retained joints in compiled pixel units with source flip semantics and updated occlusion
/// flags.
template <typename Emit>
__device__ inline void joints(const TargetProjection& p, Emit emit, const PackedInstance& label,
                              const data::PackedJointSpan& range) {
  for (unsigned i = threadIdx.x; i < range.count; i += blockDim.x) {
    const auto point = p.source().point(range, i);
    if (point.visibility == data::catalog::KeypointVisibility::Unannotated)
      continue;
    unsigned target = i;
    if (p.horizontal_flip && !p.donor &&
        !p.inputs.semantics.flip(label.class_id, range.count, i, target))
      continue;
    const float x = point.x / static_cast<float>(p.width),
                y = point.y / static_cast<float>(p.height);
    if (p.donor && !p.paste_masked) {
      const auto box = box_of(label, p);
      if (x < box.x0 || x > box.x1 || y < box.y0 || y > box.y1)
        continue;
    }
    const auto q = sampling::affine_point(p.forward, x, y);
    if (!isfinite(q.x) || !isfinite(q.y) || q.x < 0 || q.x > 1 || q.y < 0 || q.y > 1)
      continue;
    const auto occluded =
        pasted(p, q.x, q.y) || augment_math::erases_sample(p.erasure, q.x, q.y, p.width, p.height);
    emit(target, q.x * static_cast<float>(p.width), q.y * static_cast<float>(p.height),
         occluded ? data::catalog::KeypointVisibility::Occluded : point.visibility);
  }
}

/// Determines whether pasted content or spatial erasure requires pixel-based support bounds.
__device__ inline bool raster_support(const TargetProjection& p, const PackedInstance& paste) {
  return p.donor || (p.has_paste && (!p.paste_masked || paste.mask_rle_pairs)) ||
         p.erasure.rectangular || p.erasure.dropout_probability > 0;
}

/// Reduces area and half-open pixel bounds across a participating CUDA block using shared storage.
__device__ inline SupportBounds reduce_support(const TargetProjection& p, SupportBounds local) {
  static_assert(std::is_trivially_default_constructible_v<SupportBounds>);
  // NOLINTNEXTLINE(bugprone-dynamic-static-initializers): CUDA shared POD storage is initialized by thread zero below, before the block barrier.
  __shared__ SupportBounds result;
  if (!threadIdx.x)
    result = {static_cast<unsigned>(p.width), static_cast<unsigned>(p.height), 0, 0, 0};
  __syncthreads();
  if (local.area) {
    atomicAdd(&result.area, local.area);
    atomicMin(&result.min_x, local.min_x);
    atomicMin(&result.min_y, local.min_y);
    atomicMax(&result.max_x, local.max_x);
    atomicMax(&result.max_y, local.max_y);
  }
  __syncthreads();
  return result;
}

/// Accumulates a strided subset of runs or output pixels and returns the block's combined support.
__device__ inline SupportBounds support_partial(const TargetProjection& p,
                                                const PackedInstance& label, unsigned first,
                                                unsigned stride) {
  SupportBounds local{static_cast<unsigned>(p.width), static_cast<unsigned>(p.height), 0, 0, 0};
  const auto paste =
      p.has_paste && !p.donor ? p.inputs.donor.instance(p.paste_ordinal) : PackedInstance{};
  if (!p.changed) {
    for (unsigned i = first; i < label.mask_rle_pairs; i += stride)
      local.area += p.source().run(label, i).length;
  } else if (raster_support(p, paste) || label.mask_rle_pairs) {
    for (unsigned i = first; i < static_cast<unsigned>(p.width) * static_cast<unsigned>(p.height);
         i += stride) {
      const auto x = i % p.width, y = i / p.width;
      const auto nx = sampling::normalized_pixel_center(x, p.width),
                 ny = sampling::normalized_pixel_center(y, p.height);
      if (augment_math::erases_pixel(p.erasure, x, y, p.width, p.height) ||
          !contains(p, p.source(), label, p.inverse, nx, ny, !p.donor || p.paste_masked) ||
          pasted(p, paste, nx, ny))
        continue;
      ++local.area;
      local.min_x = min(local.min_x, x);
      local.min_y = min(local.min_y, y);
      local.max_x = max(local.max_x, x + 1);
      local.max_y = max(local.max_y, y + 1);
    }
  }
  return reduce_support(p, local);
}

/// Emits normalized box edges and pixel area once per block, preserving continuous boxes under pure
/// geometry.
template <typename Emit>
__device__ inline void emit_support(const TargetProjection& p, const PackedInstance& label,
                                    SupportBounds support, Emit emit) {
  if (!threadIdx.x) {
    const auto original = box_of(label, p);
    auto box = transform(original, p.forward);
    const bool masked = (label.flags & data::kAnnotationMask) && (!p.donor || p.paste_masked);
    const auto paste =
        p.has_paste && !p.donor ? p.inputs.donor.instance(p.paste_ordinal) : PackedInstance{};
    const bool raster = raster_support(p, paste);
    if (raster && support.area)
      box = {float(support.min_x) / static_cast<float>(p.width),
             float(support.min_y) / static_cast<float>(p.height),
             float(support.max_x) / static_cast<float>(p.width),
             float(support.max_y) / static_cast<float>(p.height)};
    const auto raw = p.changed ? box : original;
    const auto continuous = fmaxf(0.F, raw.x1 - raw.x0) * fmaxf(0.F, raw.y1 - raw.y0) *
                            static_cast<float>(p.width) * static_cast<float>(p.height);
    emit(box, masked && !label.mask_rle_pairs  ? 0.F
              : raster || label.mask_rle_pairs ? static_cast<float>(support.area)
                                               : continuous);
  }
}

/// Projects one instance with a single cooperating block and emits the combined support from thread
/// zero.
template <typename Emit>
__device__ inline void support(const TargetProjection& p, const PackedInstance& label, Emit emit) {
  emit_support(p, label, support_partial(p, label, threadIdx.x, blockDim.x), emit);
}
}  // namespace mmltk::backend::models::rfdetr::compiled_annotation
#endif
