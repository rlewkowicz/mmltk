#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
#include "src/backend/models/rfdetr/augmentation/compiled_annotation.h"
#include "src/backend/models/rfdetr/augmentation/gpu_augment_types.h"
namespace mmltk::backend::models::rfdetr {
struct TargetDestination final {
 float *boxes{}, *area{}, *joints{}, *inverse{}, *occlusion{};
 std::int64_t *labels{}, *joint_counts{}, *masks{}, *occluder{};
 AugmentationSpatialErasure* erasures{};
};
[[nodiscard]] cudaError_t project_compiled_target(TargetProjection, TargetDestination, cudaStream_t) noexcept;
}  // namespace mmltk::backend::models::rfdetr
