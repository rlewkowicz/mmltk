#pragma once
#include "backend/models/contract/capabilities.h"
#include <cstdint>
#include <filesystem>
#include <span>
#include <string_view>
#include "artifacts.h"

namespace mmltk::backend::models::catalog {
/// Describes one selectable preset using views backed by the model's static contract.
struct ModelPresetDescriptor final {
  /// Links the preset to its owning model family.
  std::string_view model_id;
  /// Globally unique preset key used for lookup.
  std::string_view preset_name;
  /// Human-readable label for this preset.
  std::string_view display_name;
  /// Presentation label for the model's size tier.
  std::string_view size_label;
  /// Canonical task spelling projected from the model contract.
  std::string_view task;
  /// Expected basename for the preset's native weights.
  std::string_view canonical_weight_filename;
  /// Default input resolution in pixels.
  std::uint32_t resolution = 0U;
  /// Compares all identifying, presentation and input properties.
  constexpr bool operator==(const ModelPresetDescriptor&) const noexcept = default;
};

/// Exposes a registered model family, its features and its preset discovery policy.
struct ModelDescriptor final {
  /// Returns the inferred preset name for a path or an empty view when unrecognized.
  using ArtifactPresetInference = std::string_view (*)(const std::filesystem::path&);
  /// Unique key used to resolve the family across workflows.
  std::string_view model_id;
  /// User-facing name of the model family.
  std::string_view display_name;
  /// Advertises supported artifacts and execution modes.
  ModelCapabilities capabilities;
  /// Borrowed sequence of the family's registered presets.
  std::span<const ModelPresetDescriptor> presets;
  /// Model-owned callback used to recognize artifact paths.
  ArtifactPresetInference infer_artifact_preset = nullptr;
};
}  // namespace mmltk::backend::models::catalog
