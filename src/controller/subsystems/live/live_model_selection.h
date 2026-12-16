#pragma once
#include "src/backend/models/rfdetr/contract/deployment.h"
#include <cstdint>
#include "src/backend/media/live/live_dispatch.h"
#include <optional>
#include "src/backend/models/rfdetr/contract/model_topology.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/contracts/model_selection_types.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::controller {
struct LiveModelSelection final {
 contracts::ModelSettingsProjection selection{};
 backend::models::rfdetr::InferenceArtifactKind engine{};
 std::optional<backend::models::rfdetr::DeploymentBuild> deployment;
 bool operator==(const LiveModelSelection&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveModelSelection)
struct LiveReadyModel final {
 LiveModelSelection model{};
 backend::models::rfdetr::ModelTask task{};
 std::uint64_t generation{};
 bool has_masks{}, has_keypoints{};
 std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment;
 std::optional<backend::media::live::LiveDispatch> dispatch{};
};
MMLTK_REFLECT_FIELDS(LiveReadyModel)
}  // namespace mmltk::controller
