#pragma once
#include <cstdint>
#include <optional>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "frameworks/reflection/reflection_metadata.h"

/// Projects model-owned declarations into a common discovery interface.
namespace mmltk::backend::models::catalog {
/// Identifies the representation supplied to a model workflow.
enum class ModelArtifactInputKind : std::uint8_t {
  /// Native parameters loaded into the model implementation.
  Weights = 0,
  /// Portable computation graph supplied as an ONNX artifact.
  Onnx = 1,
  /// Compiled TensorRT engine for deployment.
  TensorRt = 2,
  /// Explicit selection with no model artifact.
  None = 3,
};
MMLTK_REFLECT_ENUM(ModelArtifactInputKind)

/// Returns the lowercase token for each declared kind, including none, or no value for an invalid
/// discriminator.
[[nodiscard]] constexpr std::optional<std::string_view> artifact_kind_name(
    const ModelArtifactInputKind kind) noexcept {
  switch (kind) {
    case ModelArtifactInputKind::Weights:
      return "weights";
    case ModelArtifactInputKind::Onnx:
      return "onnx";
    case ModelArtifactInputKind::TensorRt:
      return "tensorrt";
    case ModelArtifactInputKind::None:
      return "none";
  }
  return std::nullopt;
}
}  // namespace mmltk::backend::models::catalog
