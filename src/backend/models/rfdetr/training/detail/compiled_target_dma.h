#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
#include "src/backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "src/backend/models/rfdetr/augmentation/gpu_augment_types.h"
namespace mmltk::backend::models::rfdetr {
struct TargetProjectionScratch final {
 static constexpr unsigned capacity = 256;
 compiled_annotation::SupportBounds blocks[capacity];
};
struct TargetDestination final {
 float *boxes{}, *area{}, *joints{}, *inverse{}, *occlusion{};
 std::int64_t *labels{}, *joint_counts{}, *masks{}, *occluder{};
 AugmentationSpatialErasure* erasures{};
 TargetProjectionScratch* scratch{};
};
[[nodiscard]] cudaError_t project_compiled_target(TargetProjection, TargetDestination, cudaStream_t) noexcept;
}  // namespace mmltk::backend::models::rfdetr
