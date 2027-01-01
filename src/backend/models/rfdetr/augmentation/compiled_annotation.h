#pragma once
#include "common/types/cuda_qualifiers.h"
#include "detail/affine_inverse.h"
#include <algorithm>
#include <cstdint>
#include "backend/data/loading/compiled_slice.h"
#include "gpu_augment_types.h"

namespace mmltk::backend::models::rfdetr {
/// Shares packed annotation geometry between host preparation and device projection.
namespace compiled_annotation {
/// Writes center coordinates and extents to four consecutive floats in the input units.
MMLTK_HOST_DEVICE inline void write_cxcywh(float* out, float x0, float y0, float x1,
                                           float y1) noexcept {
  out[0] = (x0 + x1) * .5F;
  out[1] = (y0 + y1) * .5F;
  out[2] = x1 - x0;
  out[3] = y1 - y0;
}

/// Accumulates raster coverage and a half-open pixel rectangle across projection threads.
struct SupportBounds final {
  /// Smallest covered column, initialized to the image width for an empty reduction.
  unsigned min_x;
  /// Smallest covered row, initialized to the image height for an empty reduction.
  unsigned min_y;
  /// First column beyond the rightmost covered pixel.
  unsigned max_x;
  /// First row beyond the bottommost covered pixel.
  unsigned max_y;
  /// Number of surviving pixels or total run length for an unchanged mask.
  unsigned area;
};
}  // namespace compiled_annotation

/// Carries host-selected ordinals and transforms while numeric annotations remain in verified
/// reader device ranges.
struct TargetProjection final {
  /// Borrowed source, donor and joint semantics slices required through projection.
  data::AnnotationSlices inputs{};
  /// Instance index in the currently selected numeric slice.
  unsigned ordinal{};
  /// Original donor ordinal for coverage checks and donor projection.
  unsigned paste_ordinal{};
  /// Per-target joint capacity used to bound reads and stride output rows.
  unsigned joint_capacity{};
  /// Packed mask words reserved per output instance.
  unsigned words{};
  /// Compiled image width in pixels for scaling coordinates.
  int width{};
  /// Compiled image height in pixels for scaling coordinates.
  int height{};
  /// Nonnegative destination instance index shared by target arrays.
  std::int64_t row{};
  /// Target row covering the source, or minus one when unoccluded.
  std::int64_t occluder = -1;
  /// Selects donor annotations and suppresses self-occlusion.
  bool donor{};
  /// Enables transformed support sampling in place of summing original mask runs.
  bool changed{};
  /// Requests left-right remapping for source joints.
  bool horizontal_flip{};
  /// Makes the admitted donor available for occlusion tests.
  bool has_paste{};
  /// Restricts paste coverage to foreground mask runs.
  bool paste_masked{};
  /// Row-major affine coefficients mapping normalized instance points to output.
  float forward[kAugmentationTransformSize]{1, 0, 0, 0, 1, 0};
  /// Row-major affine coefficients used to recover original support from an output sample.
  float inverse[kAugmentationTransformSize]{1, 0, 0, 0, 1, 0};
  /// Maps normalized image samples back to the donor for occlusion checks.
  float paste_inverse[kAugmentationTransformSize]{1, 0, 0, 0, 1, 0};
  /// Output-space dropout and rectangular exclusions shared with image rendering.
  AugmentationSpatialErasure erasure{};

  /// Borrows the selected numeric slice from this projection according to donor mode.
  MMLTK_HOST_DEVICE const data::NumericSlice& source() const noexcept {
    return donor ? inputs.donor : inputs.source;
  }

  /// Checks dimensions, slice validity, ordinal bounds, donor generation and any required source
  /// flip table.
  [[nodiscard]] bool valid() const noexcept {
    if (width <= 0 || height <= 0 || !inputs.source.valid() || ordinal >= source().instances)
      return false;
    const auto generation = inputs.source.data.generation;
    if ((has_paste || donor) &&
        (!inputs.donor.valid() || inputs.donor.data.generation != generation ||
         paste_ordinal >= inputs.donor.instances))
      return false;
    if (horizontal_flip && inputs.source.joint_count) {
      const auto& table = inputs.semantics;
      if (!table.valid() || table.data.generation != generation ||
          table.data.sample != inputs.source.data.sample)
        return false;
    }
    return true;
  }

  /// Switches to the paste ordinal and derives donor geometry, throwing on a zero or nonfinite
  /// determinant.
  void use_donor() {
    donor = true;
    ordinal = paste_ordinal;
    std::copy_n(paste_inverse, kAugmentationTransformSize, inverse);
    augment_math::invert_affine(inverse, forward, "singular donor transform");
  }
};
}  // namespace mmltk::backend::models::rfdetr
