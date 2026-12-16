#pragma once
#ifdef __CUDACC__
#include <cuda_runtime.h>
#include <cmath>
#include "src/backend/data/catalog/keypoint_visibility.h"
#include "src/backend/data/compiled/compiled_format.h"
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/imaging/sampling.h"
#include "src/backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "src/backend/models/rfdetr/augmentation/spatial_erasure.h"
namespace mmltk::backend::models::rfdetr::compiled_annotation {
namespace sampling = imaging::sampling;
using data::PackedInstance;
struct Box {
 float x0, y0, x1, y1;
};
__device__ inline Box box_of(const PackedInstance& label, const TargetProjection& p) {
 const float sx = 1.F / static_cast<float>(p.width), sy = 1.F / static_cast<float>(p.height);
 return {label.bbox_x1 * sx, label.bbox_y1 * sy, label.bbox_x2 * sx, label.bbox_y2 * sy};
}
__device__ inline Box transform(Box input, const float* forward) {
 Box output{1, 1, 0, 0};
 for (unsigned i = 0; i < 4; ++i) {
  const auto q = sampling::affine_point(forward, i & 1 ? input.x1 : input.x0, i & 2 ? input.y1 : input.y0);
  output.x0 = fminf(output.x0, q.x);
  output.x1 = fmaxf(output.x1, q.x);
  output.y0 = fminf(output.y0, q.y);
  output.y1 = fmaxf(output.y1, q.y);
 }
 return {fmaxf(0.F, output.x0), fmaxf(0.F, output.y0), fminf(1.F, output.x1), fminf(1.F, output.y1)};
}
__device__ inline bool contains(const TargetProjection& p, const data::NumericSlice& slice, const PackedInstance& label, const float* inverse, float x, float y, bool use_runs) {
 const auto q = sampling::affine_point(inverse, x, y);
 if (q.x < 0 || q.y < 0 || q.x > 1 || q.y > 1) return false;
 if (use_runs && label.mask_rle_pairs) return slice.contains(label, sampling::support_pixel_index(q.y, p.height) * p.width + sampling::support_pixel_index(q.x, p.width));
 const auto box = box_of(label, p);
 return q.x >= box.x0 && q.x <= box.x1 && q.y >= box.y0 && q.y <= box.y1;
}
__device__ inline bool pasted(const TargetProjection& p, float x, float y) {
 if (!p.has_paste || p.donor) return false;
 const auto label = p.inputs.donor.instance(p.paste_ordinal);
 return (!p.paste_masked || label.mask_rle_pairs) && contains(p, p.inputs.donor, label, p.paste_inverse, x, y, p.paste_masked);
}
template <typename Emit>
__device__ inline void joints(const TargetProjection& p, Emit emit, const PackedInstance& label, const data::PackedJointSpan& range) {
 for (unsigned i = threadIdx.x; i < range.count; i += blockDim.x) {
  const auto point = p.source().point(range, i);
  if (point.visibility == data::catalog::KeypointVisibility::Unannotated) continue;
  unsigned target = i;
  if (p.horizontal_flip && !p.donor && !p.inputs.semantics.flip(label.class_id, range.count, i, target)) continue;
  const float x = point.x / static_cast<float>(p.width), y = point.y / static_cast<float>(p.height);
  if (p.donor && !p.paste_masked) {
   const auto box = box_of(label, p);
   if (x < box.x0 || x > box.x1 || y < box.y0 || y > box.y1) continue;
  }
  const auto q = sampling::affine_point(p.forward, x, y);
  if (!isfinite(q.x) || !isfinite(q.y) || q.x < 0 || q.x > 1 || q.y < 0 || q.y > 1) continue;
  const auto occluded = pasted(p, q.x, q.y) || augment_math::erases_sample(p.erasure, q.x, q.y, p.width, p.height);
  emit(target, q.x * static_cast<float>(p.width), q.y * static_cast<float>(p.height), occluded ? data::catalog::KeypointVisibility::Occluded : point.visibility);
 }
}
template <typename Emit>
__device__ inline void support(const TargetProjection& p, const PackedInstance& label, Emit emit) {
 const auto original = box_of(label, p);
 auto box = transform(original, p.forward);
 const bool masked = (label.flags & data::kAnnotationMask) && (!p.donor || p.paste_masked);
 const bool raster = p.donor || (p.has_paste && (!p.paste_masked || p.inputs.donor.instance(p.paste_ordinal).mask_rle_pairs)) || p.erasure.rectangular || p.erasure.dropout_probability > 0;
 // NOLINTNEXTLINE(bugprone-dynamic-static-initializers): CUDA shared scalars are initialized explicitly by lane zero before the block barrier.
 __shared__ unsigned min_x, min_y, max_x, max_y, area;
 if (!threadIdx.x) {
  min_x = p.width;
  min_y = p.height;
  max_x = max_y = area = 0;
 }
 __syncthreads();
 if (!p.changed) {
  unsigned pixels{};
  for (unsigned i = threadIdx.x; i < label.mask_rle_pairs; i += blockDim.x) pixels += p.source().run(label, i).length;
  if (pixels) atomicAdd(&area, pixels);
 } else if (raster || label.mask_rle_pairs) {
  unsigned x0 = p.width, y0 = p.height, x1 = 0, y1 = 0, pixels{};
  for (unsigned i = threadIdx.x; i < static_cast<unsigned>(p.width * p.height); i += blockDim.x) {
   const auto x = i % p.width, y = i / p.width;
   const auto nx = sampling::normalized_pixel_center(x, p.width), ny = sampling::normalized_pixel_center(y, p.height);
   if (augment_math::erases_pixel(p.erasure, x, y, p.width, p.height) || !contains(p, p.source(), label, p.inverse, nx, ny, !p.donor || p.paste_masked) || pasted(p, nx, ny)) continue;
   ++pixels;
   x0 = min(x0, x);
   y0 = min(y0, y);
   x1 = max(x1, x + 1);
   y1 = max(y1, y + 1);
  }
  if (pixels) {
   atomicAdd(&area, pixels);
   atomicMin(&min_x, x0);
   atomicMin(&min_y, y0);
   atomicMax(&max_x, x1);
   atomicMax(&max_y, y1);
  }
 }
 __syncthreads();
 if (!threadIdx.x) {
  if (raster && area)
   box = {float(min_x) / static_cast<float>(p.width), float(min_y) / static_cast<float>(p.height), float(max_x) / static_cast<float>(p.width), float(max_y) / static_cast<float>(p.height)};
  const auto raw = p.changed ? box : original;
  const auto continuous = fmaxf(0.F, raw.x1 - raw.x0) * fmaxf(0.F, raw.y1 - raw.y0) * static_cast<float>(p.width) * static_cast<float>(p.height);
  emit(box, masked && !label.mask_rle_pairs ? 0.F : raster || label.mask_rle_pairs ? static_cast<float>(area) : continuous);
 }
}
}  // namespace mmltk::backend::models::rfdetr::compiled_annotation
#endif
