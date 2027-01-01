#pragma once
#include "catalog/keypoint_schema.h"
#include "mask_run.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/imaging/resample/image_resize.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace mmltk::backend::data {
/// Scale a continuous coordinate from a nonzero source extent into offset content without clipping.
[[nodiscard]] constexpr double sample_coordinate(double coordinate, std::uint32_t source,
                                                 std::uint32_t content, std::uint32_t offset) {
  return coordinate * content / source + offset;
}

/// Apply one resize geometry to boxes, masks and keypoints of a sample.
struct SampleGeometry final {
  /// Give the original pixel canvas from which coordinates are projected.
  imaging::VisualExtent source;
  /// Give the pixel canvas receiving the transformed annotations.
  imaging::VisualExtent target;
  /// Select the aspect and placement rule used for image resizing.
  imaging::resample::ImageResizeMode mode;
  /// Record the actual resized dimensions and placement within the target.
  imaging::resample::ImageResizeGeometry content;
  /// Resolve the common resize geometry, rejecting invalid canvases or dimensions beyond the image
  /// extent limit.
  SampleGeometry(imaging::VisualExtent, imaging::VisualExtent, imaging::resample::ImageResizeMode);
  /// Resample ordered source runs onto the target canvas, rejecting results exceeding 65,535 runs.
  [[nodiscard]] std::vector<RLEPair> ProjectMask(std::span<const RLEPair>) const;

  /// Represent the projected annotation and its output area.
  struct Shape {
    /// Store the target box in left, top, right, bottom order.
    std::array<double, 4> box;
    /// Measure foreground pixels for a present mask or rectangle area for an absent mask.
    double area;
    /// Keep projected schema positions, leaving unavailable points unannotated.
    std::vector<catalog::KeypointAnnotation> joints;
  };

  /// Project a source box and joints against an optional target-space mask. Present empty masks
  /// contribute zero area. Return empty if neither a valid box nor mask support remains.
  [[nodiscard]] std::optional<Shape> Project(std::array<double, 4> source_box,
                                             std::optional<std::span<const RLEPair>> mask,
                                             std::span<const catalog::KeypointAnnotation> joints,
                                             std::size_t schema_size) const;
};
}  // namespace mmltk::backend::data
