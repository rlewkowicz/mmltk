#pragma once
#include <functional>
#include <stop_token>
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/controller/subsystems/system/admitted_model_artifact.h"
#include "src/controller/subsystems/live/live_model_selection.h"
namespace mmltk::controller {
struct LiveAnalysisConfiguration final {
 LiveModelSelection model;
 std::function<AdmittedModelArtifact(backend::ml::runtime::BorrowedCommandStream, std::stop_token)> prepare;
};
}  // namespace mmltk::controller
