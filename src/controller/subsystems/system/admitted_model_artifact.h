#pragma once
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include <optional>
#include <memory>
#include "backend/models/rfdetr/contract/workflow_requests.h"

namespace mmltk::controller {
/// Pairs the selected model request with evidence retained through preparation and execution.
struct AdmittedModelArtifact final {
  /// Identifies the artifact and class layout to supply to inference.
  backend::models::rfdetr::ModelArtifactRequest request;
  /// Keeps the installed artifact and all upstream source admissions alive.
  backend::models::rfdetr::ArtifactEvidence installed{};
  /// Preserves the original source identity used for preparation cache keys.
  std::shared_ptr<const backend::models::rfdetr::ClassArtifactAdmission> original{};
  /// Records optional deployment facts for a prepared inference artifact.
  std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment{};
};
}  // namespace mmltk::controller
