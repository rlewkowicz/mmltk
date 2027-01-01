#pragma once
#include "backend/models/contract/capabilities.h"
#include <cstddef>
#include <filesystem>
#include <meta>
#include <span>
#include <string_view>
#include "preset_catalog.h"

namespace mmltk::backend::models::rfdetr {
/// Publishes RF-DETR identity, supported operations and presets to the model registry.
struct RfdetrContractContribution final {
  /// Path-based preset inference returning a borrowed catalog name.
  using ArtifactPresetInference = std::string_view (*)(const std::filesystem::path&);
  /// Stable model family key used for workflow routing.
  std::string_view model_id;
  /// Human-readable family title for model selection.
  std::string_view display_name;
  /// Supported artifact forms, training and live execution modes.
  ModelCapabilities capabilities;
  /// Borrowed catalog of supported RF-DETR configurations.
  std::span<const PresetCatalogEntry> presets;
  /// Callback for identifying a preset from an artifact path.
  ArtifactPresetInference infer_artifact_preset;
};

/// Return the inferred static preset name or an empty view on no match.
[[nodiscard]] std::string_view infer_artifact_preset(const std::filesystem::path& path);
/// Registry contribution supporting weights, ONNX, TensorRT, training and live inference.
inline constexpr RfdetrContractContribution kRfdetrContract{
  .model_id = "rfdetr",
  .display_name = "RF-DETR",
  .capabilities =
      {
        .weights = true,
        .onnx = true,
        .tensorrt = true,
        .training = true,
        .live = true,
      },
  .presets = kPresetCatalog,
  .infer_artifact_preset = &infer_artifact_preset,
};

/// Check the five-member contribution and nonempty identity, title and preset catalog.
[[nodiscard]] consteval bool reflected_contract_shape_is_valid() {
  constexpr auto members = std::define_static_array(std::meta::nonstatic_data_members_of(
      ^^RfdetrContractContribution, std::meta::access_context::current()));
  return members.size() == 5U && !kRfdetrContract.model_id.empty() &&
         !kRfdetrContract.display_name.empty() && !kRfdetrContract.presets.empty();
}

static_assert(reflected_contract_shape_is_valid());
}  // namespace mmltk::backend::models::rfdetr
