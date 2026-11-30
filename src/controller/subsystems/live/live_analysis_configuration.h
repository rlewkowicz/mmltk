#pragma once
#include <functional>
#include <stop_token>
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/controller/subsystems/system/admitted_model_artifact.h"
#include "src/controller/contracts/model_selection_types.h"
namespace mmltk::controller {
struct LiveAnalysisConfiguration final {
 contracts::ModelSettingsProjection selection;
 backend::models::rfdetr::InferenceArtifactKind engine;
 std::function<AdmittedModelArtifact(backend::ml::runtime::BorrowedCommandStream, std::stop_token)> prepare;
};
}
