#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numbers>
#include <limits>
#include <span>
#include <stdexcept>
#include <vector>
#include "backend/data/catalog/keypoint_schema.h"

namespace mmltk::backend::imaging::raster {
// A bounded CPU projection, uploaded once with the caller's other geometry.
// Rendering owns rounding, missing-joint filtering and uncertainty geometry;
// producers retain their original confidence/label visibility and covariance.
/// Accumulate conservative half-open coverage around projected joints or uncertainty outlines.
struct SkeletonBounds final {
  /// Minimum covered horizontal edge, initialized above any valid point.
  int left = std::numeric_limits<int>::max();
  /// Minimum covered vertical edge, initialized above any valid point.
  int top = left;
  /// Exclusive horizontal limit, initially below any valid point.
  int right = std::numeric_limits<int>::min();
  /// Exclusive vertical limit, initially below any valid point.
  int bottom = right;

  /// Expand extreme coordinates to cover accumulated float rounding before clipping to the
  /// viewport.
  void PadForFloatRaster() noexcept {
    if (right <= left || bottom <= top)
      return;
    // At extreme projected coordinates CUDA rounds endpoints, segment differences and pixel centers to float.
    // Bound their accumulated roundoff on each axis before intersecting the viewport.
    const auto pad = [](int low, int high) {
      const int magnitude = std::max(std::abs(low), std::abs(high));
      return magnitude >= (1 << 22)
                 ? static_cast<int>(
                       std::ceil(double(magnitude) * 4 * std::numeric_limits<float>::epsilon()))
                 : 0;
    };
    const int dx = pad(left, right), dy = pad(top, bottom);
    left -= dx;
    right += dx;
    top -= dy;
    bottom += dy;
  }

  /// Include pixel centers within the given radius while keeping upper bounds exclusive.
  void Include(int x, int y, int radius) noexcept {
    // Pixel centers are (x + .5, y + .5); right/bottom are exclusive.
    left = std::min(left, x - radius);
    top = std::min(top, y - radius);
    right = std::max(right, x + radius);
    bottom = std::max(bottom, y + radius);
  }
};

/// Radius in pixels used for joint markers.
inline constexpr int kSkeletonPointRadius = 3;
/// Pixel distance threshold for connecting projected joints.
inline constexpr int kSkeletonEdgeStroke = 2;
/// Pixel distance threshold for uncertainty ellipse segments.
inline constexpr int kUncertaintyStroke = 1;

/// Reference one pose within shared geometry words uploaded after CPU projection.
struct SkeletonProjection final {
  /// Word offset of interleaved signed joint coordinates.
  std::size_t points = 0;
  /// Word offset of valid joint connection pairs.
  std::size_t edges = 0;
  /// Word offset of projected ellipse vertices.
  std::size_t uncertainty_points = 0;
  /// Word offset of connections closing individual ellipses.
  std::size_t uncertainty_edges = 0;
  /// Joint slots including placeholders for inactive landmarks.
  std::uint32_t point_count = 0;
  /// Connections with both endpoints active.
  std::uint32_t edge_count = 0;
  /// Total vertices across all projected ellipses.
  std::uint32_t uncertainty_point_count = 0;
  /// Total line segments connecting uncertainty vertices.
  std::uint32_t uncertainty_edge_count = 0;
  /// RGB bytes used for normal or complementary drawing.
  std::array<std::uint8_t, 3> color{};
  /// Caller-supplied score associated with this pose.
  float score = 0;
  /// Distinguish reference poses from predicted geometry.
  bool ground_truth = false;
  /// Conservative drawing bounds for markers and connections.
  SkeletonBounds joint_bounds{};
  /// Conservative drawing bounds for covariance outlines.
  SkeletonBounds uncertainty_bounds{};
};

/// Original joint position and uncertainty before rendering transforms.
struct SkeletonSample final {
  /// Horizontal coordinate in the producer’s space.
  float x = 0;
  /// Vertical coordinate in the producer’s space.
  float y = 0;
  /// Require at least one half when explicit visibility is absent.
  float confidence = 0;
  /// Horizontal variance, cross covariance and vertical variance in that order.
  std::array<float, 3> covariance{};
};

/// Independent axis scaling and translation applied before quantization.
struct SkeletonTransform final {
  /// Horizontal coordinate multiplier used also in covariance scaling.
  float scale_x = 1;
  /// Vertical coordinate multiplier used also in covariance scaling.
  float scale_y = 1;
  /// Horizontal translation in destination pixels after scaling.
  float offset_x = 0;
  /// Vertical translation in destination pixels after scaling.
  float offset_y = 0;
};
/// Choose the tie rule when converting projected coordinates to integers.
enum class SkeletonRounding {
  /// Round halfway positions away from zero.
  AwayFromZero,
  /// Round exact ties to the nearest even coordinate.
  ToEven
};
/// Bound projected storage to the signed-addressable one GiB prediction envelope.
inline constexpr std::size_t kSkeletonProjectionByteCapacity = std::size_t{1U} << 30U;
/// Maximum number of 32-bit words within the projection byte budget.
inline constexpr std::size_t kSkeletonProjectionWordCapacity =
    kSkeletonProjectionByteCapacity / sizeof(std::uint32_t);

/// Append rounded joints, active edges and covariance ellipses. Nonempty visibility overrides
/// confidence and must match the joint count. Invalid edge indices or insufficient projection
/// capacity throw.
template <class SampleAt>
[[nodiscard]] SkeletonProjection append_skeleton_projection(
    std::vector<std::uint32_t>& words,
    const mmltk::backend::data::catalog::ClassKeypointSchema& schema, SampleAt sample,
    std::span<const mmltk::backend::data::catalog::KeypointVisibility> visibility = {},
    SkeletonTransform transform = {}, SkeletonRounding rounding = SkeletonRounding::AwayFromZero) {
  constexpr std::uint32_t ellipse_segments = 16U;
  if (schema.names.size() > mmltk::backend::data::catalog::kKeypointsPerClassCapacity ||
      schema.skeleton.size() > mmltk::backend::data::catalog::kSkeletonEdgeCapacity ||
      (!visibility.empty() && visibility.size() != schema.names.size()))
    throw std::invalid_argument("skeleton projection schema is invalid");
  for (const auto& edge : schema.skeleton)
    if (edge.first >= schema.names.size() || edge.second >= schema.names.size())
      throw std::invalid_argument("skeleton edge exceeds schema");
  const auto required =
      schema.names.size() * (2U + ellipse_segments * 4U) + schema.skeleton.size() * 2U;
  if (words.size() > kSkeletonProjectionWordCapacity ||
      required > kSkeletonProjectionWordCapacity - words.size())
    throw std::length_error("skeleton projection capacity exceeded");
  SkeletonProjection result{.points = words.size(),
                            .point_count = static_cast<std::uint32_t>(schema.names.size())};
  std::array<SkeletonSample, mmltk::backend::data::catalog::kKeypointsPerClassCapacity> points{};
  std::array<bool, mmltk::backend::data::catalog::kKeypointsPerClassCapacity> active{};
  const auto coordinate = [rounding](double value) {
    value = std::clamp(value, -100000000.0, 100000000.0);
    const auto lower = std::floor(value);
    const auto rounded = rounding == SkeletonRounding::ToEven && value - lower == 0.5
                             ? lower + (static_cast<std::int64_t>(lower) % 2 != 0 ? 1.0 : 0.0)
                             : std::round(value);
    return static_cast<std::uint32_t>(static_cast<std::int32_t>(rounded));
  };
  for (std::size_t joint = 0; joint < schema.names.size(); ++joint) {
    auto point = sample(joint);
    point.x = point.x * transform.scale_x + transform.offset_x;
    point.y = point.y * transform.scale_y + transform.offset_y;
    point.covariance[0] *= transform.scale_x * transform.scale_x;
    point.covariance[1] *= transform.scale_x * transform.scale_y;
    point.covariance[2] *= transform.scale_y * transform.scale_y;
    points[joint] = point;
    active[joint] =
        std::isfinite(point.x) && std::isfinite(point.y) &&
        (visibility.empty()
             ? point.confidence >= 0.5F
             : visibility[joint] != mmltk::backend::data::catalog::KeypointVisibility::Unannotated);
    const auto x = coordinate(active[joint] ? point.x : -100000000);
    const auto y = coordinate(active[joint] ? point.y : -100000000);
    words.insert(words.end(), {x, y});
    if (active[joint])
      result.joint_bounds.Include(static_cast<int>(x), static_cast<int>(y),
                                  std::max(kSkeletonPointRadius, kSkeletonEdgeStroke));
  }
  result.edges = words.size();
  for (const auto& edge : schema.skeleton) {
    if (active[edge.first] && active[edge.second]) {
      words.push_back(edge.first);
      words.push_back(edge.second);
      ++result.edge_count;
    }
  }
  result.uncertainty_points = words.size();
  for (std::size_t joint = 0; joint < schema.names.size(); ++joint) {
    const auto& point = points[joint];
    const auto [xx, xy, yy] = point.covariance;
    if (!active[joint] || !std::isfinite(xx) || !std::isfinite(xy) || !std::isfinite(yy) ||
        xx <= 0 || yy <= 0 || xx * double(yy) <= xy * double(xy))
      continue;
    const double a = std::sqrt(xx), b = xy / a, c = std::sqrt(yy - b * b);
    for (std::size_t step = 0; step < ellipse_segments; ++step) {
      const auto angle = 2.0 * std::numbers::pi * static_cast<double>(step) / ellipse_segments;
      const auto x = coordinate(point.x + a * std::cos(angle));
      const auto y = coordinate(point.y + b * std::cos(angle) + c * std::sin(angle));
      words.insert(words.end(), {x, y});
      result.uncertainty_bounds.Include(static_cast<int>(x), static_cast<int>(y),
                                        kUncertaintyStroke);
    }
    result.uncertainty_point_count += ellipse_segments;
  }
  result.uncertainty_edges = words.size();
  for (std::uint32_t point = 0; point < result.uncertainty_point_count; ++point) {
    words.push_back(point);
    words.push_back(point / ellipse_segments * ellipse_segments + (point + 1U) % ellipse_segments);
    ++result.uncertainty_edge_count;
  }
  result.joint_bounds.PadForFloatRaster();
  result.uncertainty_bounds.PadForFloatRaster();
  return result;
}
}  // namespace mmltk::backend::imaging::raster
