#pragma once
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include <optional>
#include <memory>
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
namespace mmltk::controller {
struct AdmittedModelArtifact final {
 backend::models::rfdetr::ModelArtifactRequest request;
 backend::models::rfdetr::ArtifactEvidence installed{};
 // Source identity for the preparation cache key. Installed evidence retains every source.
 std::shared_ptr<const backend::models::rfdetr::ClassArtifactAdmission> original{};
 std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment{};
};
}  // namespace mmltk::controller
