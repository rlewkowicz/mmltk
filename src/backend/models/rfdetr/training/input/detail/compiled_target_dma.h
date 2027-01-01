#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
#include "backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"

namespace mmltk::backend::models::rfdetr {
/// Provides a reusable device workspace for one row of a projection stream.
struct TargetProjectionScratch final {
  /// Limits the number of parallel support reductions to 256 per instance.
  static constexpr unsigned capacity = 256;
  /// Stores one partial pixel count and bounding rectangle per participating block.
  compiled_annotation::SupportBounds blocks[capacity];
};

/// Borrows device arrays indexed by the selected output row until projection completes.
struct TargetDestination final {
  /// Receives four normalized center and extent values per instance in x and y order.
  float* boxes{};
  /// Receives projected support in square pixels per instance.
  float* area{};
  /// Receives normalized x, y and visibility triples with a fixed joint capacity per row.
  float* joints{};
  /// Receives six coefficients mapping output coordinates to the source when occlusion metadata is
  /// enabled.
  float* inverse{};
  /// Receives the paste inverse for original rows and identity for donor rows.
  float* occlusion{};
  /// Receives the source class ID for each projected row.
  std::int64_t* labels{};
  /// Receives the number of joints within each row’s capacity.
  std::int64_t* joint_counts{};
  /// Optionally receives source support packed into fixed strides of 64-bit words.
  std::int64_t* masks{};
  /// Receives the occluding row index. Supplying this array also requires writable inverse,
  /// occlusion and erasure arrays.
  std::int64_t* occluder{};
  /// Receives the spatial erasure for each row whenever occlusion indices are requested.
  AugmentationSpatialErasure* erasures{};
  /// Provides required device storage reusable by successive launches on the same stream.
  TargetProjectionScratch* scratch{};
};

/// Enqueues one valid nonnegative target row and returns a CUDA validation or launch status without
/// waiting.
[[nodiscard]] cudaError_t project_compiled_target(TargetProjection, TargetDestination,
                                                  cudaStream_t) noexcept;
}  // namespace mmltk::backend::models::rfdetr
