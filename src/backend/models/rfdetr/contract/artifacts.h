#pragma once
#include <filesystem>
#include <string>
#include <optional>
#include "encoder_pretraining.h"
#include "deployment.h"
#include "model_config.h"
#include "backend/models/rfdetr/contract/class_layout.h"

namespace mmltk::backend::models::rfdetr {
/// Collects resolved model inputs, configuration and provenance for training or inference.
struct ResolvedModelArtifacts {
  /// Model family identifier used by the runtime registry.
  std::string model_id{};
  /// Catalog preset selected for this model, when known.
  std::string preset_name{};
  /// Textual kind of the supplied model artifact.
  std::string input_kind{};
  /// Location of the original model input.
  std::filesystem::path input_path{};
  /// Checkpoint path used for native execution or conversion.
  std::filesystem::path weights_path{};
  /// Base directory for derived model artifacts.
  std::filesystem::path artifact_root{};
  /// ONNX graph location when supplied or exported.
  std::filesystem::path onnx_path{};
  /// TensorRT engine location when supplied or built.
  std::filesystem::path tensorrt_path{};
  /// Effective architecture and prediction limits after resolution.
  NativeRfDetrConfig config{};
  /// Interpretation of classifier outputs for the resolved model.
  ModelClassLayout class_layout{};
  /// Source of pretrained encoder tensors when recorded.
  std::optional<EncoderPretrainingProvenance> encoder_pretraining{};
  /// SHA-256 digest identifying the selected artifact bytes.
  std::string artifact_sha256{};
  /// Upper bound on query count during automatic dataset sizing.
  int automatic_num_queries_cap = 0;
  /// Query count in the source before runtime overrides.
  int source_num_queries = 0;
  /// Detection selection count before adapting to the dataset.
  int source_num_select = 0;
  /// Optional build and calibration evidence for the deployed artifact.
  std::optional<DeploymentArtifactFact> deployment{};
};
}  // namespace mmltk::backend::models::rfdetr
