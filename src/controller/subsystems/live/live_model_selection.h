#pragma once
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
}
