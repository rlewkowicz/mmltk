#include "export_run.h"
#include <optional>
#include <stdexcept>
#include "common/io/staging_directory.h"

namespace mmltk::controller {
contracts::ComputeTerminal execute_export_run(
    const ExportRunRequest& request, const std::stop_token stop,
    const ComputeProgressSink& progress, const ComputeArtifactSink& published,
    std::function_ref<void(const mmltk::backend::models::rfdetr::ExportOnnxRequest&,
                           const ComputeArtifactSink&)>
        export_onnx,
    std::function_ref<void(const mmltk::backend::models::rfdetr::BuildEngineRequest&,
                           const ComputeArtifactSink&)>
        build_engine,
    std::function_ref<void()> admit) {
  if (const auto error = export_format_refusal(request))
    throw std::invalid_argument(error);
  if (request.output_directory.empty())
    throw std::invalid_argument("Export output directory is unavailable");
  const auto cancelled = [] {
    return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
  };
  if (stop.stop_requested())
    return cancelled();
  auto onnx = request.onnx;
  onnx.output_path = request.onnx_path();
  std::optional<mmltk::common::io::StagingDirectory> intermediate;
  std::uint64_t sequence = 0U;
  std::uint64_t completed = 0U;
  const std::uint64_t total = request.build_tensorrt ? 2U : 1U;
  const auto stage = [&](const char* status) {
    if (progress)
      progress({.sequence = ++sequence, .completed = completed, .total = total, .status = status});
  };
  const auto produce = [&](bool public_output, const char* missing, const auto& work) {
    bool committed = false;
    const ComputeArtifactSink commit = [&](const auto& path) {
      committed = true;
      if (public_output && published)
        published(path);
    };
    work(commit);
    if (stop.stop_requested())
      return false;
    if (!committed)
      throw std::runtime_error(missing);
    ++completed;
    return true;
  };
  stage("Exporting ONNX");
  if (stop.stop_requested())
    return cancelled();
  admit();
  if (stop.stop_requested())
    return cancelled();
  if (!request.export_onnx) {
    intermediate.emplace(onnx.output_path, ".", ".export-XXXXXX",
                         "create temporary export directory");
    onnx.output_path = intermediate->path() / onnx.output_path.filename();
  }
  if (!produce(request.export_onnx, "ONNX export returned without publishing its artifact",
               [&](const auto& commit) { export_onnx(onnx, commit); }))
    return cancelled();
  if (request.build_tensorrt) {
    mmltk::backend::models::rfdetr::BuildEngineRequest engine{};
    engine.onnx_path = onnx.output_path;
    engine.preset_name = onnx.preset_name;
    engine.resolution = onnx.resolution;
    engine.device_id = onnx.device_id;
    engine.output_path = request.public_destinations()[1];
    engine.as_supplied = true;
    engine.deployment.batch_size = onnx.deployment.batch_size;
    engine.deployment.maximum_batch_size = onnx.deployment.maximum_batch_size;
    engine.timing_cache = request.timing_cache;
    // The exported ONNX owns embedded/automatic class facts. A weights descriptor
    // describes the source weights and must not be applied to the new ONNX identity.
    stage("Building TensorRT engine");
    if (stop.stop_requested())
      return cancelled();
    if (!produce(true, "TensorRT build returned without publishing its artifact",
                 [&](const auto& commit) { build_engine(engine, commit); }))
      return cancelled();
  }
  stage("Export complete");
  return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Succeeded, 0U,
                                          completed, request.output_directory.string());
}
}  // namespace mmltk::controller
