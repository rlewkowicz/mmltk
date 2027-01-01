#pragma once
#include "controller/subsystems/system/export_request.h"
#include <functional>
#include <stop_token>
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "controller/subsystems/system/compute_runtime.h"

namespace mmltk::controller {
/// Produces ONNX before an optional engine build, staging private graphs and requiring each
/// producer to settle its readers even on error or cancellation.
[[nodiscard]] contracts::ComputeTerminal execute_export_run(
    const ExportRunRequest&, std::stop_token, const ComputeProgressSink&,
    const ComputeArtifactSink&,
    std::function_ref<void(const mmltk::backend::models::rfdetr::ExportOnnxRequest&,
                           const ComputeArtifactSink&)> export_onnx,
    std::function_ref<void(const mmltk::backend::models::rfdetr::BuildEngineRequest&,
                           const ComputeArtifactSink&)> build_engine,
    std::function_ref<void()> admit = [] {});
}  // namespace mmltk::controller
