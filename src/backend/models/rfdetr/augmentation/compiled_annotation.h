#pragma once
#include <cmath>
#include <stdexcept>
#include <cstdint>
#include "src/backend/data/loading/compiled_slice.h"
#include "src/backend/models/rfdetr/augmentation/gpu_augment_types.h"
namespace mmltk::backend::models::rfdetr {
namespace compiled_annotation {
struct SupportBounds final {
 unsigned min_x, min_y, max_x, max_y, area;
};
}  // namespace compiled_annotation
// Host control names selected ordinals and the already drawn transformations.
// Numeric inputs remain on the reader's verified device ranges.
struct TargetProjection final {
 data::AnnotationSlices inputs{};
 unsigned ordinal{}, paste_ordinal{}, joint_capacity{}, words{};
 int width{}, height{};
 std::int64_t row{}, occluder = -1;
 bool donor{}, changed{}, horizontal_flip{}, has_paste{}, paste_masked{};
 float forward[6]{1, 0, 0, 0, 1, 0}, inverse[6]{1, 0, 0, 0, 1, 0}, paste_inverse[6]{1, 0, 0, 0, 1, 0};
 AugmentationSpatialErasure erasure{};
#ifdef __CUDACC__
 __host__ __device__
#endif
  const data::NumericSlice& source() const noexcept {
  return donor ? inputs.donor : inputs.source;
 }
 [[nodiscard]] bool valid() const noexcept {
  if (width <= 0 || height <= 0 || !inputs.source.valid() || ordinal >= source().instances) return false;
  const auto generation = inputs.source.data.generation;
  if ((has_paste || donor) && (!inputs.donor.valid() || inputs.donor.data.generation != generation || paste_ordinal >= inputs.donor.instances)) return false;
  if (horizontal_flip && inputs.source.joint_count) {
   const auto& table = inputs.semantics;
   if (!table.valid() || table.data.generation != generation || table.data.sample != inputs.source.data.sample) return false;
  }
  return true;
 }
 void use_donor() {
  donor = true;
  ordinal = paste_ordinal;
  for (unsigned i = 0; i < 6; ++i) inverse[i] = paste_inverse[i];
  const float det = inverse[0] * inverse[4] - inverse[1] * inverse[3];
  if (!std::isfinite(det) || det == 0.F) throw std::invalid_argument("singular donor transform");
  forward[0] = inverse[4] / det;
  forward[1] = -inverse[1] / det;
  forward[3] = -inverse[3] / det;
  forward[4] = inverse[0] / det;
  forward[2] = -(forward[0] * inverse[2] + forward[1] * inverse[5]);
  forward[5] = -(forward[3] * inverse[2] + forward[4] * inverse[5]);
 }
};
}  // namespace mmltk::backend::models::rfdetr
