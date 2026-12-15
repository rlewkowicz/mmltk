#pragma once
#include "src/backend/models/rfdetr/augmentation/detail/compiled_annotation_cuda.h"
namespace mmltk::backend::models::rfdetr {
struct TargetDestination final {
 float *boxes{},*area{},*joints{},*inverse{},*occlusion{};
 std::int64_t *labels{},*joint_counts{},*masks{},*occluder{};
 AugmentationSpatialErasure* erasures{};
};
[[nodiscard]] cudaError_t project_compiled_target(TargetProjection,TargetDestination,cudaStream_t) noexcept;
}  // namespace mmltk::backend::models::rfdetr
