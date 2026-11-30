#pragma once
#include <cstdint>
#include "src/backend/models/rfdetr/contract/model_topology.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/contracts/model_selection_types.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::controller {
struct LiveModelSelection final {
 contracts::ModelSettingsProjection selection{};
 backend::models::rfdetr::InferenceArtifactKind engine{};
 bool operator==(const LiveModelSelection&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveModelSelection)
struct LiveReadyModel final {
 LiveModelSelection model{};
 backend::models::rfdetr::ModelTask task{};
 std::uint64_t generation{};
 bool has_masks{}, has_keypoints{};
};
MMLTK_REFLECT_FIELDS(LiveReadyModel)
}  // namespace mmltk::controller
