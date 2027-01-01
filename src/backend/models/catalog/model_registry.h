#pragma once
#include <filesystem>
#include <span>
#include <string_view>
#include "model_descriptor.h"

namespace mmltk::backend::models::catalog {
// CLEANUP-IGNORE: Registry lookup functions are a projected catalog API, not duplicate model-configuration fields.
/// Returns the process-lifetime view of registered model families.
[[nodiscard]] std::span<const ModelDescriptor> models() noexcept;
/// Returns the matching static descriptor or null for an unknown family key.
[[nodiscard]] const ModelDescriptor* find_model(std::string_view model_id) noexcept;
/// Finds the family owning an exact preset key, or null if absent.
[[nodiscard]] const ModelDescriptor* find_model_for_preset(std::string_view preset_name) noexcept;
/// Returns the sole family recognizing the path, or null for ambiguous or unrecognized artifacts.
[[nodiscard]] const ModelDescriptor* find_model_for_artifact_path(
    const std::filesystem::path& artifact_path);
}  // namespace mmltk::backend::models::catalog
