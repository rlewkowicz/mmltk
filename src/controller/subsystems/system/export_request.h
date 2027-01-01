#pragma once
#include "backend/models/rfdetr/core/class_artifact.h"
#include <array>
#include <filesystem>
#include "backend/models/rfdetr/contract/workflow_requests.h"

namespace mmltk::controller {
/// Returns a refusal message when neither supported output format is selected and null otherwise.
[[nodiscard]] constexpr const char* export_format_refusal(const auto& selection) noexcept {
  return selection.export_onnx || selection.build_tensorrt ? nullptr
                                                           : "Select ONNX or TensorRT for export";
}

/// Holds one interactive export's admitted inputs and selected public destinations.
struct ExportRunRequest final {
  /// Describes graph tracing or transformation and the selected deployment settings.
  mmltk::backend::models::rfdetr::ExportOnnxRequest onnx{};
  /// Run-specific directory reserved for committed export outputs.
  std::filesystem::path output_directory{};
  /// Selects public ONNX graph publication, enabled by default.
  bool export_onnx = true;
  /// Selects TensorRT engine construction and publication, enabled by default.
  bool build_tensorrt = true;
  /// Optional filesystem location for TensorRT timing data.
  std::filesystem::path timing_cache{};
  /// Retains the source generations checked before artifact publication.
  backend::models::rfdetr::ArtifactEvidence evidence{};

  /// Returns the run's standard ONNX graph path.
  [[nodiscard]] std::filesystem::path onnx_path() const { return output_directory / "model.onnx"; }

  /// Returns graph and engine destinations in order with empty paths for unselected outputs.
  [[nodiscard]] std::array<std::filesystem::path, 2> public_destinations() const {
    return {export_onnx ? onnx_path() : std::filesystem::path{},
            build_tensorrt ? output_directory / "model.engine" : std::filesystem::path{}};
  }
};
}  // namespace mmltk::controller
