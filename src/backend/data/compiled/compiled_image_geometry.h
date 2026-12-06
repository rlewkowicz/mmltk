#pragma once
#include <filesystem>
#include <optional>
#include "src/backend/imaging/resample/image_resize.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/common/io/file_digest.h"

namespace mmltk::backend::data {
struct CompiledImageGeometry final {
 imaging::VisualExtent extent{};
 imaging::resample::ImageResizeMode resize{};
 bool operator==(const CompiledImageGeometry&) const = default;
};

struct CompiledImageGeometryRead final {
 CompiledImageGeometry geometry;
 common::io::FileSnapshot identity;
};

// A missing path has no geometry. All other failures, including a change to
// the opened file or its path during validation, report an error.
[[nodiscard]] std::optional<CompiledImageGeometryRead> read_compiled_image_geometry(const std::filesystem::path& path);
}  // namespace mmltk::backend::data
