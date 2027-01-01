#include <filesystem>
#include <string>
#include "backend/models/rfdetr/core/class_artifact.h"
#include "detail/onnx_tool_main.h"
#include "backend/models/rfdetr/core/model_info.h"
import mmltk.backend.models.rfdetr.model_export;
import mmltk.common.logging.mmltk_logging;
/// Use RF-DETR model inspection from the standalone ONNX utility.
namespace rfdetr = mmltk::backend::models::rfdetr;

namespace {
/// Inspect the supplied model and log its reported characteristics.
void log_model_info(const std::filesystem::path& model_path) {
  const auto info = rfdetr::inspect_onnx_artifact(
                        std::make_shared<const rfdetr::ClassArtifactAdmission>(model_path))
                        .model;
  mmltk::common::logging::info("rfdetr.onnx_info", [&info](auto& logger) {
    logger.info(
        "model[{}]: path={} input={} {} {} outputs={} queries={} "
        "classes={} deployment={} dataset_images=0 dataset_classes=0",
        info.backend, info.model_path, info.input.name, rfdetr::format_shape(info.input.shape),
        info.input.dtype, info.outputs.size(), info.num_queries, info.num_classes,
        info.deployment ? rfdetr::encode_deployment_fact(*info.deployment) : "unknown");
    for (const auto& output : info.outputs) {
      logger.info("  output: {} {} {}", output.name, rfdetr::format_shape(output.shape),
                  output.dtype);
    }
  });
}
}  // namespace

/// Run model inspection with the shared single-file argument and logging policy.
int main(const int argc, char** argv) {
  return mmltk::entrypoints::tools::run_onnx_tool_main(
      argc, argv,
      {
        .usage = "usage: mmltk-rfdetr-onnx-info [--log-level LEVEL] "
                 "[--log-file PATH] [--log-dir PATH] MODEL.onnx",
        .application_name = "mmltk-rfdetr-onnx-info",
        .logger_name = "rfdetr.onnx_info",
        .error_prefix = "mmltk rfdetr onnx info error: ",
      },
      &log_model_info);
}
