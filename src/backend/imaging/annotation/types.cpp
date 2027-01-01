module;
#include "backend/imaging/annotation_shape.h"
#include "common/types/ordered_run.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>
#include "detail/manual_mask_mapping_cuda_abi.h"
module mmltk.backend.imaging.annotation.core;

namespace mmltk::backend::imaging::annotation {
namespace {
/// Return integer bounds for the supplied positions or no value for an empty set.
std::optional<AnnotationBox> bbox_from_points(const std::vector<AnnotationPoint>& points) {
  if (points.empty()) {
    return std::nullopt;
  }
  float min_x = points.front().x;
  float min_y = points.front().y;
  float max_x = points.front().x;
  float max_y = points.front().y;
  for (const AnnotationPoint& point : points) {
    min_x = std::min(min_x, point.x);
    min_y = std::min(min_y, point.y);
    max_x = std::max(max_x, point.x);
    max_y = std::max(max_y, point.y);
  }
  return AnnotationBox{
    static_cast<int>(min_x),
    static_cast<int>(min_y),
    static_cast<int>(max_x + 1.0f),
    static_cast<int>(max_y + 1.0f),
  };
}

/// Evaluate a cubic Bézier segment at the supplied parameter.
AnnotationPoint cubic_bezier_point(const AnnotationPoint& p0, const AnnotationPoint& p1,
                                   const AnnotationPoint& p2, const AnnotationPoint& p3,
                                   const float t) {
  const float one_minus_t = 1.0f - t;
  const float a = one_minus_t * one_minus_t * one_minus_t;
  const float b = 3.0f * one_minus_t * one_minus_t * t;
  const float c = 3.0f * one_minus_t * t * t;
  const float d = t * t * t;
  return AnnotationPoint{
    a * p0.x + b * p1.x + c * p2.x + d * p3.x,
    a * p0.y + b * p1.y + c * p2.y + d * p3.y,
  };
}

/// Four positions needed to interpolate between consecutive knots.
struct SplineSegmentControlPoints {
  /// Starting anchor of the segment.
  AnnotationPoint p0;
  /// Outgoing control or the starting anchor.
  AnnotationPoint p1;
  /// Incoming control or the ending anchor.
  AnnotationPoint p2;
  /// Ending anchor of the segment.
  AnnotationPoint p3;
};

/// Resolve the next knot with wraparound, substituting anchors for disabled handles.
SplineSegmentControlPoints spline_segment_control_points(const AnnotationSplineShape& spline,
                                                         const std::size_t segment_index) {
  const AnnotationSplineKnot& start = spline.knots[segment_index];
  const AnnotationSplineKnot& end = spline.knots[(segment_index + 1U) % spline.knots.size()];
  return SplineSegmentControlPoints{
    start.position,
    start.out_handle.enabled ? start.out_handle.position : start.position,
    end.in_handle.enabled ? end.in_handle.position : end.position,
    end.position,
  };
}
}  // namespace

const char* annotation_spline_handle_mode_name(const AnnotationSplineHandleMode mode) noexcept {
  constexpr auto& names = kAnnotationSceneNames<AnnotationSplineHandleMode>;
  const auto index = static_cast<std::size_t>(mode);
  return names[index < names.size() ? index
                                    : static_cast<std::size_t>(AnnotationSplineHandleMode::Corner)]
      .data();
}

AnnotationSplineHandleMode annotation_spline_handle_mode_from_name(const std::string_view value) {
  return annotation_scene_value<AnnotationSplineHandleMode>(value).value_or(
      AnnotationSplineHandleMode::Corner);
}

static_assert(std::variant_size_v<AnnotationShapeVariant> ==
              kAnnotationSceneNames<AnnotationShapeType>.size());
/// Select the geometry variant at the corresponding discriminator index.
template <AnnotationShapeType Type>
using ShapeAlternative =
    std::variant_alternative_t<static_cast<std::size_t>(Type), AnnotationShapeVariant>;
static_assert(std::is_same_v<ShapeAlternative<AnnotationShapeType::Box>, AnnotationBoxShape>);
static_assert(std::is_same_v<ShapeAlternative<AnnotationShapeType::Mask>, AnnotationMaskShape>);
static_assert(std::is_same_v<ShapeAlternative<AnnotationShapeType::Spline>, AnnotationSplineShape>);
static_assert(std::is_same_v<ShapeAlternative<AnnotationShapeType::Point>, AnnotationPointShape>);
static_assert(
    std::is_same_v<ShapeAlternative<AnnotationShapeType::Skeleton>, AnnotationSkeletonShape>);

AnnotationShapeType annotation_shape_type(const AnnotationShapeVariant& shape) {
  return static_cast<AnnotationShapeType>(shape.index());
}

const char* annotation_shape_type_name(const AnnotationShapeType shape_type) {
  constexpr auto& names = kAnnotationSceneNames<AnnotationShapeType>;
  const auto index = static_cast<std::size_t>(shape_type);
  return index < names.size() ? names[index].data() : "unknown";
}

std::optional<AnnotationBox> annotation_object_bbox(const AnnotationObject& object) {
  return std::visit(
      [](const auto& shape) -> std::optional<AnnotationBox> {
        /// Choose the bounding strategy for the visited geometry.
        using T = std::decay_t<decltype(shape)>;
        if constexpr (std::is_same_v<T, AnnotationBoxShape> ||
                      std::is_same_v<T, AnnotationMaskShape>) {
          return shape.box;
        } else if constexpr (std::is_same_v<T, AnnotationPointShape>) {
          return AnnotationBox{
            static_cast<int>(shape.point.x),
            static_cast<int>(shape.point.y),
            static_cast<int>(shape.point.x) + 1,
            static_cast<int>(shape.point.y) + 1,
          };
        } else if constexpr (std::is_same_v<T, AnnotationSplineShape>) {
          std::vector<AnnotationPoint> points;
          points.reserve(shape.knots.size());
          for (const AnnotationSplineKnot& knot : shape.knots) {
            points.push_back(knot.position);
            if (knot.in_handle.enabled) {
              points.push_back(knot.in_handle.position);
            }
            if (knot.out_handle.enabled) {
              points.push_back(knot.out_handle.position);
            }
          }
          return bbox_from_points(points);
        } else {
          std::vector<AnnotationPoint> points;
          points.reserve(shape.nodes.size());
          for (const AnnotationSkeletonNode& node : shape.nodes) {
            if (node.visible()) {
              points.push_back(node.point);
            }
          }
          return bbox_from_points(points);
        }
      },
      object.shape);
}

std::vector<AnnotationPoint> sample_annotation_spline_points(const AnnotationSplineShape& spline,
                                                             int samples_per_segment) {
  std::vector<AnnotationPoint> points;
  if (spline.knots.empty()) {
    return points;
  }
  if (spline.knots.size() == 1U) {
    points.push_back(spline.knots.front().position);
    return points;
  }
  const int segment_samples = std::max(1, samples_per_segment);
  const std::size_t segment_count = spline.closed ? spline.knots.size() : spline.knots.size() - 1U;
  points.reserve(segment_count * static_cast<std::size_t>(segment_samples + 1));
  for (std::size_t segment_index = 0; segment_index < segment_count; ++segment_index) {
    const SplineSegmentControlPoints control = spline_segment_control_points(spline, segment_index);
    if (segment_index == 0U) {
      points.push_back(control.p0);
    }
    for (int sample = 1; sample <= segment_samples; ++sample) {
      const float t = static_cast<float>(sample) / static_cast<float>(segment_samples);
      points.push_back(cubic_bezier_point(control.p0, control.p1, control.p2, control.p3, t));
    }
  }
  return points;
}

bool annotation_deferred_mask_valid(const AnnotationMaskShape& shape) noexcept {
  const std::shared_ptr<const AnnotationDeferredMask>& deferred = shape.deferred;
  if (deferred == nullptr || deferred->source_width == 0U || deferred->source_height == 0U ||
      deferred->source_crop_width == 0U || deferred->source_crop_height == 0U ||
      deferred->output_width == 0U || deferred->output_height == 0U || shape.region.width == 0U ||
      shape.region.height == 0U) {
    return false;
  }
  const auto contained = [](const std::uint64_t origin, const std::uint32_t extent,
                            const std::uint32_t limit) noexcept {
    return origin + extent <= limit;
  };
  if (!contained(deferred->source_crop_x, deferred->source_crop_width, deferred->source_width) ||
      !contained(deferred->source_crop_y, deferred->source_crop_height, deferred->source_height) ||
      !contained(static_cast<std::uint64_t>(deferred->view_x) + shape.region.capture_x,
                 shape.region.width, deferred->output_width) ||
      !contained(static_cast<std::uint64_t>(deferred->view_y) + shape.region.capture_y,
                 shape.region.height, deferred->output_height)) {
    return false;
  }
  if (deferred->runs.empty()) {
    return false;
  }
  const std::uint64_t source_pixels =
      static_cast<std::uint64_t>(deferred->source_width) * deferred->source_height;
  std::uint64_t previous_end = 0U;
  for (const AnnotationDeferredMaskRun& run : deferred->runs) {
    const auto end =
        common::types::ordered_run_end(run.offset, run.length, previous_end, source_pixels);
    if (!end)
      return false;
    previous_end = *end;
  }
  return true;
}

std::optional<std::vector<std::uint8_t>> project_annotation_mask_pixels(
    const AnnotationMaskShape& shape) {
  const std::size_t pixel_count =
      static_cast<std::size_t>(shape.region.width) * shape.region.height;
  if (shape.mask.size() == pixel_count)
    return shape.mask;
  if (!shape.runs.empty()) {
    std::vector<std::uint8_t> pixels(pixel_count, 0U);
    for (const AnnotationDeferredMaskRun& run : shape.runs) {
      if (run.length == 0U || run.offset > pixel_count || run.length > pixel_count - run.offset)
        return std::nullopt;
      std::fill_n(pixels.begin() + run.offset, run.length, 1U);
    }
    return pixels;
  }
  if (!annotation_deferred_mask_valid(shape))
    return std::nullopt;
  const std::shared_ptr<const AnnotationDeferredMask>& deferred = shape.deferred;
  std::vector<std::uint8_t> pixels(pixel_count, 0U);
  std::size_t run_index = 0U;
  for (std::uint32_t y = 0U; y < shape.region.height; ++y) {
    const std::uint32_t output_y = deferred->view_y + shape.region.capture_y + y;
    const std::uint32_t source_y =
        std::min(deferred->source_height - 1U,
                 deferred->source_crop_y +
                     detail::project_crop_coordinate(output_y, deferred->source_crop_height,
                                                     deferred->output_height));
    for (std::uint32_t x = 0U; x < shape.region.width; ++x) {
      const std::uint32_t output_x = deferred->view_x + shape.region.capture_x + x;
      const std::uint32_t source_x =
          std::min(deferred->source_width - 1U,
                   deferred->source_crop_x +
                       detail::project_crop_coordinate(output_x, deferred->source_crop_width,
                                                       deferred->output_width));
      const std::uint64_t flattened =
          static_cast<std::uint64_t>(source_y) * deferred->source_width + source_x;
      while (run_index < deferred->runs.size() &&
             static_cast<std::uint64_t>(deferred->runs[run_index].offset) +
                     deferred->runs[run_index].length <=
                 flattened) {
        ++run_index;
      }
      if (run_index < deferred->runs.size() && deferred->runs[run_index].offset <= flattened) {
        pixels[static_cast<std::size_t>(y) * shape.region.width + x] = 1U;
      }
    }
  }
  return pixels;
}
}  // namespace mmltk::backend::imaging::annotation
