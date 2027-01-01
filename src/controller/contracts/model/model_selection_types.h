#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <cstddef>
#include <string>
#include <optional>
#include "controller/contracts/workflow/workflows.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include "backend/models/catalog/artifacts.h"

namespace mmltk::controller::contracts {
/// Use the backend catalog's artifact formats when forming selection keys.
using mmltk::backend::models::catalog::ModelArtifactInputKind;
/// Origin from which the model should be resolved.
enum class ModelSelectionSource : std::uint8_t {
  /// Resolve a known preset under the application's weights policy.
  Canonical = 0,
  /// Use an artifact supplied by the user.
  Custom = 1,
};
/// Maximum byte length of a model artifact or class layout path.
inline constexpr std::size_t kModelArtifactCapacity = 4096U;

/// Settings that identify the intended model independently of its resolved file and inspection
/// device.
struct ModelSelectionKey final {
  /// Operation for which the model is being selected.
  FeatureId workflow = FeatureId::Train;
  /// Preset resolution or explicit artifact selection.
  ModelSelectionSource source = ModelSelectionSource::Canonical;
  /// Kind of model file expected by the workflow.
  ModelArtifactInputKind input = ModelArtifactInputKind::None;
  /// Nonempty preset identifier within the reflected name budget.
  MMLTK_MAX_NAME_BYTES std::string preset;
  /// Requested model input size in pixels. Zero is invalid.
  std::uint32_t resolution = 0U;
  /// Select fresh training initialization. Requires canonical training weights and no layout
  /// override.
  bool from_scratch = false;
  /// Optional bounded class-layout path without embedded null bytes.
  MMLTK_MAX_BYTES(kModelArtifactCapacity) std::string class_layout_path {};
  /// Check catalog compatibility, preset and resolution, layout path and restrictions on fresh
  /// training.
  [[nodiscard]] bool valid() const noexcept;
  /// Compare every setting contributing to the model selection identity.
  bool operator==(const ModelSelectionKey&) const = default;
};

/// Editable settings projected before admission. The key may still be incomplete.
struct ModelSettingsProjection final {
  /// Draft workflow identity even when no supported input matches.
  ModelSelectionKey key{};
  /// Device requested for inspection when the selected input is device-dependent.
  std::optional<std::int32_t> inspection_device{};
  /// Path copied from the matching input slot, empty for an unsupported input.
  MMLTK_MAX_BYTES(kModelArtifactCapacity) std::string artifact;
  /// Whether the catalog permits this workflow, source and input combination.
  bool compatible = false;
  /// Compare draft key, device, artifact and compatibility.
  bool operator==(const ModelSettingsProjection&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelSelectionKey)
MMLTK_REFLECT_FIELDS(ModelSettingsProjection)
MMLTK_REFLECT_ENUM(ModelSelectionSource)
}  // namespace mmltk::controller::contracts
