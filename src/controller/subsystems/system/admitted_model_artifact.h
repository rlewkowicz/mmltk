#pragma once
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include <optional>
#include <stop_token>
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
namespace mmltk::controller {
struct AdmittedModelArtifact final {
 backend::models::rfdetr::ModelArtifactRequest request;
 backend::models::rfdetr::ArtifactEvidence installed{};
 backend::models::rfdetr::ArtifactEvidence original{};
 std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment;
 void RequireNamedSourcesUnchanged(std::stop_token stop) const {
  installed.RequireNamedSourcesUnchanged(stop);
  original.RequireNamedSourcesUnchanged(stop);
 }
};
}  // namespace mmltk::controller
