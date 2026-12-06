#pragma once
#include "catalog/keypoint_schema.h"
#include "mask_run.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/imaging/resample/image_resize.h"
#include <array>
#include <optional>
#include <span>
#include <vector>
namespace mmltk::backend::data {
// The compiler deliberately permits coordinates outside its source canvas.
[[nodiscard]] constexpr double sample_coordinate(double coordinate, std::uint32_t source, std::uint32_t content, std::uint32_t offset) { return coordinate * content / source + offset; }
struct SampleGeometry final {
 imaging::VisualExtent source, target;
 imaging::resample::ImageResizeMode mode;
 imaging::resample::ImageResizeGeometry content;
 SampleGeometry(imaging::VisualExtent, imaging::VisualExtent, imaging::resample::ImageResizeMode);
 [[nodiscard]] std::vector<RLEPair> ProjectMask(std::span<const RLEPair>) const;
 struct Shape {
  std::array<double, 4> box;
  double area;
  std::vector<catalog::KeypointAnnotation> joints;
 };
 // Mask runs here already address the target. Empty-present and absent masks retain distinct area meaning.
 [[nodiscard]] std::optional<Shape> Project(
  std::array<double, 4> source_box, std::optional<std::span<const RLEPair>> mask, std::span<const catalog::KeypointAnnotation> joints, std::size_t schema_size) const;
};
}  // namespace mmltk::backend::data
