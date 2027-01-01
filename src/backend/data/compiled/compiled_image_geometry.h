#pragma once
#include <filesystem>
#include <optional>
#include "backend/imaging/resample/image_resize.h"
#include "backend/imaging/visual_geometry.h"
#include "common/io/file_digest.h"

namespace mmltk::backend::data {
/// Describes the output dimensions and resize policy used by compiled image data.
struct CompiledImageGeometry final {
  /// Gives the target dimensions in image pixels.
  imaging::VisualExtent extent{};
  /// Selects how source pixels are mapped into the target extent.
  imaging::resample::ImageResizeMode resize{};
  /// Compare both the compiled dimensions and the resize policy.
  bool operator==(const CompiledImageGeometry&) const = default;
};

/// Associates a geometry observation with the generation of the file that supplied it.
struct CompiledImageGeometryRead final {
  /// Captures the validated image extent and mapping policy.
  CompiledImageGeometry geometry;
  /// Retains source identity for detecting subsequent file changes.
  common::io::FileSnapshot identity;
};

/// Return no geometry for a missing path and report all other failures, including replacement
/// during validation.
[[nodiscard]] std::optional<CompiledImageGeometryRead> read_compiled_image_geometry(
    const std::filesystem::path& path);
}  // namespace mmltk::backend::data
