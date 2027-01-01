#pragma once
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/contract/model_topology.h"
#include <cstdint>
#include <filesystem>
#include <optional>

namespace mmltk::backend::models::rfdetr {
struct ModelInfo;

/// Records validated model input geometry and the resolved calibration source for deployment.
struct AdmittedDeploymentInput final {
  /// Model task governing output and precision checks.
  ModelTask task;
  /// Input batch extent, preserving minus one for a dynamic graph.
  std::int64_t graph_batch;
  /// Number of planes per input image.
  std::int64_t channels;
  /// Admitted vertical extent in pixels.
  std::int64_t height;
  /// Admitted horizontal extent in pixels.
  std::int64_t width;
  /// Resolved sampling request when deployment needs calibration.
  std::optional<DeploymentCalibration> calibration;
};

/// Validate the input and output ranks and extents before calling. Throws if a fixed output
/// batch differs from a fixed input batch. For a dynamic input, a fixed output requires both
/// its batch and the profile maximum to equal one.
void require_deployment_output_batch(const ModelInfo& model, int maximum_batch_size);
/// Admits fixed spatial NCHW input and the matching batch profile, requiring static FP32 input and
/// a resolved source for calibration.
[[nodiscard]] AdmittedDeploymentInput admit_deployment_input(
    ModelInfo& model, const DeploymentBuild& request,
    const std::filesystem::path& selected_training_split = {});
}  // namespace mmltk::backend::models::rfdetr
