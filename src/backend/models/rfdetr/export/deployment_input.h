#pragma once
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/backend/models/rfdetr/contract/model_topology.h"
#include <cstdint>
#include <filesystem>
#include <optional>
namespace mmltk::backend::models::rfdetr {
struct ModelInfo;
struct AdmittedDeploymentInput final {
 ModelTask task;
 std::int64_t graph_batch;  // A dynamic graph retains its -1 batch extent.
 std::int64_t channels, height, width;
 std::optional<DeploymentCalibration> calibration;
};
// Input and executable outputs have already passed rank and extent admission.
void require_deployment_output_batch(const ModelInfo& model, int maximum_batch_size);
[[nodiscard]] AdmittedDeploymentInput admit_deployment_input(ModelInfo& model, const DeploymentBuild& request, const std::filesystem::path& selected_training_split = {});
}  // namespace mmltk::backend::models::rfdetr
