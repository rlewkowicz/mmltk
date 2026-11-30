#pragma once
#include <memory>
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
namespace mmltk::backend::models::rfdetr {
class ClassArtifactAdmission;
}
namespace mmltk::controller {
struct AdmittedModelArtifact final {
 backend::models::rfdetr::ModelArtifactRequest request;
 std::shared_ptr<const backend::models::rfdetr::ClassArtifactAdmission> proof;
 // Conversions keep the original selected bundle valid through activation.
 std::shared_ptr<const backend::models::rfdetr::ClassArtifactAdmission> source_proof{};
};
}  // namespace mmltk::controller
