#pragma once

/// Defines model family contracts and their execution implementations.
namespace mmltk::backend::models {
/// Advertises which artifacts and workflows a model family supports.
struct ModelCapabilities final {
  /// Allows native model weight inputs.
  bool weights = false;
  /// Allows ONNX graph inputs.
  bool onnx = false;
  /// Allows TensorRT engine inputs.
  bool tensorrt = false;
  /// Enables the model's training workflow.
  bool training = false;
  /// Enables live analysis with this model.
  bool live = false;
  /// Compares all advertised capabilities.
  constexpr bool operator==(const ModelCapabilities&) const noexcept = default;
};
}  // namespace mmltk::backend::models
