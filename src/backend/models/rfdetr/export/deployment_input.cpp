#include "deployment_input.h"
#include "backend/models/rfdetr/core/model_info.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <algorithm>
#include <stdexcept>
#include <utility>

namespace mmltk::backend::models::rfdetr {
void require_deployment_output_batch(const ModelInfo& model, int maximum_batch_size) {
  const auto batch = model.input.shape.front();
  if (batch > 0 && std::ranges::any_of(model.outputs, [&](const TensorInfo& output) {
        return output.shape[0] > 0 && output.shape[0] != batch;
      }))
    throw std::invalid_argument("RF-DETR fixed output batch disagrees with the image input");
  if (batch < 0 && std::ranges::any_of(
                       model.outputs,
                       [&](const TensorInfo& output) {
                         return output.shape[0] > 0 &&
                                (maximum_batch_size != 1 || output.shape[0] != 1);
                       }))
    throw std::invalid_argument(
        "fixed output batch cannot span the imported dynamic input profile");
}

AdmittedDeploymentInput admit_deployment_input(
    ModelInfo& model, const DeploymentBuild& request,
    const std::filesystem::path& selected_training_split) {
  request.validate();
  static_cast<void>(validate_rfdetr_output_layout(model));
  const auto& shape = model.input.shape;
  if (shape.size() != 4 || shape[1] <= 0 || shape[2] <= 0 || shape[3] <= 0 || shape[0] == 0 ||
      shape[0] < -1)
    throw std::invalid_argument(
        "deployment requires an NCHW image input with fixed channels and spatial dimensions");
  if ((shape[0] < 0) != (request.maximum_batch_size > 0))
    throw std::invalid_argument(
        "dynamic batch requires an explicit profile and a dynamic source graph");
  if (shape[0] > 0 && shape[0] != request.batch_size)
    throw std::invalid_argument("fixed graph batch disagrees with deployment request");
  require_deployment_output_batch(model, request.maximum_batch_size);
  auto source = request.calibration;
  if (source) {
    if (shape[0] < 0 || model.input.dtype != "float32")
      throw std::invalid_argument("INT8 calibration requires a fixed-batch FP32 graph input");
    if (source->source == CalibrationSource::TrainingSplit) {
      if (selected_training_split.empty())
        throw std::invalid_argument("no training split selected for deployment calibration");
      constexpr auto path_policy =
          frameworks::reflection::policy_of_member<&DeploymentCalibration::path>();
      if (!frameworks::reflection::field_value_satisfies(selected_training_split, path_policy))
        throw std::invalid_argument(
            "selected training split calibration path exceeds the deployment path byte limit");
      source->source = CalibrationSource::CompiledDataset;
      source->path = selected_training_split;
    }
    if ((source->source == CalibrationSource::ImageDirectory && shape[1] != 1 && shape[1] != 3) ||
        (source->source == CalibrationSource::CompiledDataset && shape[1] != 3))
      throw std::invalid_argument("calibration source cannot supply the graph's channel count");
  }
  return {model.output_contract->task, shape[0], shape[1], shape[2], shape[3], std::move(source)};
}
}  // namespace mmltk::backend::models::rfdetr
