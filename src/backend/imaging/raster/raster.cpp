module;
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cmath>
#include <limits>
#include <span>
#include <vector>
#include "masks/mask_pack_cuda_abi.h"
#include "class_palette.h"
#include "detail/raster_cuda_abi.h"
#include "skeleton_projection.h"
module mmltk.backend.imaging.raster;

namespace mmltk::backend::imaging::raster {
std::int32_t raster_projected_skeleton(MutableBytes overlay, const std::uint32_t* words,
                                       const SkeletonProjection& span, NativeStream stream,
                                       bool joints, bool uncertainty, bool complementary,
                                       ExcludedRects excluded) noexcept {
  if (!words)
    return cudaErrorInvalidValue;
  auto color = span.color;
  if (complementary)
    for (auto& channel : color)
      channel = 255U - channel;
  const auto clip = [](const SkeletonBounds& b) {
    return IntRect{b.left, b.top, b.right, b.bottom};
  };
  const PointBuffer points{reinterpret_cast<const int*>(words + span.points),
                           static_cast<int>(span.point_count)};
  if (joints && span.point_count) {
    const auto status = raster_points_rgba({overlay,
                                            points,
                                            kSkeletonPointRadius,
                                            {color[0], color[1], color[2], 255U},
                                            stream,
                                            clip(span.joint_bounds),
                                            excluded});
    if (status != cudaSuccess)
      return status;
    if (span.edge_count) {
      const auto edges =
          raster_skeleton_rgba({overlay,
                                points,
                                {words + span.edges, static_cast<int>(span.edge_count)},
                                {color[0], color[1], color[2]},
                                kSkeletonEdgeStroke,
                                stream,
                                clip(span.joint_bounds),
                                excluded});
      if (edges != cudaSuccess)
        return edges;
    }
  }
  if (uncertainty && span.uncertainty_edge_count)
    return raster_skeleton_rgba(
        {overlay,
         {reinterpret_cast<const int*>(words + span.uncertainty_points),
          static_cast<int>(span.uncertainty_point_count)},
         {words + span.uncertainty_edges, static_cast<int>(span.uncertainty_edge_count)},
         {color[0], color[1], color[2]},
         kUncertaintyStroke,
         stream,
         clip(span.uncertainty_bounds),
         excluded});
  return cudaSuccess;
}

std::int32_t probe_rgba(const ConstBytes source, std::uint32_t* samples,
                        const std::span<const std::uint32_t, 50> coordinates,
                        const std::uintptr_t stream) noexcept {
  if (!source.valid(4U) || samples == nullptr)
    return cudaErrorInvalidValue;
  detail::draw_launch::ProbeRgbaLaunch launch{
    .source = source,
    .samples = samples,
    .stream = reinterpret_cast<cudaStream_t>(stream),
  };
  for (std::size_t index = 0U; index < coordinates.size(); ++index) {
    if (coordinates[index] >=
        static_cast<std::uint32_t>(index % 2U == 0U ? source.width : source.height))
      return cudaErrorInvalidValue;
    launch.coordinates[index] = coordinates[index];
  }
  return detail::launch_probe_rgba(launch);
}

namespace {
/// Use shared validated work records at the host-to-device drawing boundary.
namespace launch = detail::draw_launch;

/// Recover the CUDA stream from its borrowed opaque handle.
[[nodiscard]] cudaStream_t as_stream(const NativeStream value) noexcept {
  return reinterpret_cast<cudaStream_t>(value.value);
}

/// Check signed coordinate indexing and require all instance arrays for nonempty input.
[[nodiscard]] bool box_inputs_valid(const BoxLabelInputs& inputs) noexcept {
  return inputs.instance_count >= 0 &&
         inputs.instance_count <= std::numeric_limits<int>::max() / 4 &&
         (inputs.instance_count == 0 ||
          (inputs.boxes != nullptr && inputs.colors != nullptr && inputs.labels != nullptr));
}

/// Require dense mask storage as well as valid box and label inputs.
[[nodiscard]] bool mask_inputs_valid(const MaskBoxLabelInputs& inputs) noexcept {
  return inputs.masks != nullptr &&
         box_inputs_valid({inputs.boxes, inputs.colors, inputs.labels, inputs.instance_count});
}

/// Require positive extents and signed-index capacity for all pixels across instances.
[[nodiscard]] bool indexed_instances_fit(const int instance_count, const int width,
                                         const int height) noexcept {
  if (instance_count <= 0 || width <= 0 || height <= 0 ||
      instance_count > std::numeric_limits<int>::max() / 4) {
    return false;
  }
  const std::int64_t pixels = static_cast<std::int64_t>(width) * height;
  return pixels <= std::numeric_limits<int>::max() &&
         instance_count <= std::numeric_limits<int>::max() / pixels;
}

/// Check RGBA pitch and ensure the final active byte is addressable.
[[nodiscard]] bool overlay_extent_fits(const MutableBytes& overlay) noexcept {
  if (!overlay.valid(4U))
    return false;
  const auto base = reinterpret_cast<std::uintptr_t>(overlay.pixels);
  const auto available = std::numeric_limits<std::uintptr_t>::max() - base + 1U;
  const auto row = static_cast<std::size_t>(overlay.width) * 4U;
  return row <= available &&
         static_cast<std::size_t>(overlay.height - 1) <= (available - row) / overlay.pitch_bytes;
}

/// Check scalar size, plane dimensions and source count against the remaining address range.
[[nodiscard]] bool overlay_mask_fits(const InstanceOverlayRgbaWork& work) noexcept {
  const auto& logits = work.mask_logits;
  if (!logits.values && !work.masks)
    return true;
  const auto width = logits.values ? logits.width
                     : work.mask_projection.inverse_affines
                         ? work.mask_projection.width
                         : static_cast<std::uint32_t>(work.overlay.width);
  const auto height = logits.values ? logits.height
                      : work.mask_projection.inverse_affines
                          ? work.mask_projection.height
                          : static_cast<std::uint32_t>(work.overlay.height);
  if (!width || !height)
    return false;
  const auto scalar = logits.values ? (logits.half ? sizeof(__half) : sizeof(float)) : sizeof(bool);
  const auto base = reinterpret_cast<std::uintptr_t>(logits.values ? logits.values : work.masks);
  const auto available = std::numeric_limits<std::uintptr_t>::max() - base + 1U;
  const auto count = work.source_indices ? work.source_count : work.instances.instance_count;
  return static_cast<std::size_t>(count) <= available / scalar / width / height;
}

/// Accept one through 46340 so the square fits a signed integer.
[[nodiscard]] bool squared_extent_fits(const int value) noexcept {
  constexpr int kMaxSquaredExtent = 46340;
  return value > 0 && value <= kMaxSquaredExtent;
}

/// Require exact agreement in both image dimensions.
[[nodiscard]] bool same_extent(const int left_width, const int left_height, const int right_width,
                               const int right_height) noexcept {
  return left_width == right_width && left_height == right_height;
}

/// Require a nonzero stream and valid four-channel destination.
[[nodiscard]] bool writable_rgba(const MutableBytes& overlay, const NativeStream stream) noexcept {
  return overlay.valid(4U) && static_cast<bool>(stream);
}

/// Check output, positive box area and safely squareable stroke size.
[[nodiscard]] bool drawable_box(const MutableBytes& overlay, const IntRect& box, const int extent,
                                const NativeStream stream) noexcept {
  return writable_rgba(overlay, stream) && box.x2 > box.x1 && box.y2 > box.y1 &&
         squared_extent_fits(extent);
}

/// Require a drawable output, a bounded coordinate pair count and safely squareable marker size.
[[nodiscard]] bool drawable_points(const MutableBytes& overlay, const PointBuffer& points,
                                   const int minimum_count, const int extent,
                                   const NativeStream stream) noexcept {
  return overlay.valid(4U) && points.points_xy != nullptr && points.point_count >= minimum_count &&
         points.point_count <= std::numeric_limits<int>::max() / 2 && squared_extent_fits(extent) &&
         static_cast<bool>(stream);
}
}  // namespace

std::vector<std::uint8_t> category_colors(const std::span<const int> labels,
                                          const int category_count) {
  const int safe_count = color::safe_class_count(category_count);
  std::vector<std::uint8_t> colors(labels.size() * 3U, 0U);
  std::vector<std::uint8_t> palette(static_cast<std::size_t>(safe_count) * 3U);
  for (int label = 0; label < safe_count; ++label)
    color::class_color(label, safe_count, palette[label * 3U], palette[label * 3U + 1U],
                       palette[label * 3U + 2U]);
  for (std::size_t index = 0; index < labels.size(); ++index) {
    const int label = color::normalize_label(labels[index], safe_count);
    for (std::size_t channel = 0U; channel != 3U; ++channel)
      colors[index * 3U + channel] = palette[static_cast<std::size_t>(label) * 3U + channel];
  }
  return colors;
}

std::int32_t scale_rgba(const ConstBytes source, const MutableBytes target,
                        const std::uintptr_t stream, const bool bilinear) noexcept {
  if (!source.valid(4U) || !target.valid(4U) || stream == 0U)
    return cudaErrorInvalidValue;
  return detail::launch_scale_rgba(
      {source, target, reinterpret_cast<cudaStream_t>(stream), bilinear});
}

std::int32_t build_category_colors_cuda(const CategoryColorWork& work) noexcept {
  if (work.count == 0U)
    return cudaSuccess;
  if (work.labels == nullptr || work.colors_rgb == nullptr || work.category_count <= 0 ||
      !work.stream || work.count > static_cast<std::size_t>(std::numeric_limits<int>::max())) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_build_instance_colors_from_zero_based_labels(
      {work.labels, work.count, work.category_count, work.colors_rgb, as_stream(work.stream)});
}

std::int32_t raster_mask_boxes_rgb(const MaskBoxLabelRgbWork& work) noexcept {
  if (work.instances.instance_count == 0)
    return cudaSuccess;
  if (!launch::is_valid(work.image) || !mask_inputs_valid(work.instances) ||
      work.mask_alpha < 0.0F || work.mask_alpha > 1.0F || work.box_thickness <= 0 ||
      !indexed_instances_fit(work.instances.instance_count, work.image.width, work.image.height) ||
      !work.stream) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_draw_masks_boxes(
      {work.image, work.instances, work.mask_alpha, work.box_thickness, as_stream(work.stream)});
}

std::int32_t raster_instance_overlay_rgba(const InstanceOverlayRgbaWork& work) noexcept {
  if (work.mask_stack.owners &&
      work.mask_stack.stride < static_cast<std::size_t>(work.overlay.width))
    return cudaErrorInvalidValue;
  if (work.instances.instance_count == 0)
    return cudaSuccess;
  if (work.blend != OverlayBlend::Replace && work.blend != OverlayBlend::AddRgb &&
      work.blend != OverlayBlend::SourceOver && work.blend != OverlayBlend::MaximumAlpha)
    return cudaErrorInvalidValue;
  if (work.mask_projection.inverse_affines &&
      (!work.mask_projection.width || !work.mask_projection.height))
    return cudaErrorInvalidValue;
  if (work.index_count < 0 || work.index_count > work.instances.instance_count ||
      (work.indices && work.instances.device_instance_count) || (!work.indices && work.index_count))
    return cudaErrorInvalidValue;
  if (work.source_indices ? work.source_count < work.instances.instance_count ||
                                work.source_count > std::numeric_limits<int>::max() / 4 ||
                                work.instances.device_instance_count
                          : work.source_count != 0)
    return cudaErrorInvalidValue;
  if (!overlay_extent_fits(work.overlay) || !box_inputs_valid(work.instances) ||
      work.box_thickness < 0 || !overlay_mask_fits(work) || !work.stream) {
    return cudaErrorInvalidValue;
  }
  const MaskBoxLabelInputs launch_instances{work.masks,
                                            work.instances.boxes,
                                            work.instances.colors,
                                            work.instances.labels,
                                            work.instances.instance_count,
                                            work.instances.device_instance_count};
  auto region = work.region;
  if (region.x1 == 0 && region.y1 == 0 && region.x2 == 0 && region.y2 == 0)
    region = {0, 0, work.overlay.width, work.overlay.height};
  if (region.x1 < 0 || region.y1 < 0 || region.x2 <= region.x1 || region.y2 <= region.y1 ||
      region.x2 > work.overlay.width || region.y2 > work.overlay.height)
    return cudaErrorInvalidValue;
  return detail::launch_draw_analysis_overlay_rgba_pitched({work.overlay,
                                                            launch_instances,
                                                            work.mask_alpha,
                                                            work.box_thickness,
                                                            as_stream(work.stream),
                                                            work.labels,
                                                            work.blend,
                                                            work.confidences,
                                                            work.confidence_threshold,
                                                            work.mask_logits,
                                                            work.indices,
                                                            work.index_count,
                                                            work.mask_projection,
                                                            region,
                                                            work.mask_stack,
                                                            work.uniform_mask_color,
                                                            work.mask_color,
                                                            work.allowed_regions,
                                                            work.source_indices,
                                                            work.source_count});
}

std::int32_t composite_rgba_over_bgr(const CompositeRgbaOverBgrWork& work) noexcept {
  if (!work.base_bgr.valid(3U) || !work.overlay_rgba.valid(4U) ||
      !same_extent(work.base_bgr.width, work.base_bgr.height, work.overlay_rgba.width,
                   work.overlay_rgba.height) ||
      !work.stream) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_composite_rgba_over_bgr_pitched(
      {work.base_bgr, work.overlay_rgba, as_stream(work.stream)});
}

std::int32_t composite_rgba(const CompositeRgbaWork& work) noexcept {
  if (!work.base_rgba.valid(4U) || !work.overlay_rgba.valid(4U) ||
      !same_extent(work.base_rgba.width, work.base_rgba.height, work.overlay_rgba.width,
                   work.overlay_rgba.height) ||
      !work.stream) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_composite_rgba_over_rgba_pitched(
      {work.base_rgba, work.overlay_rgba, as_stream(work.stream), work.preserve_alpha});
}

std::int32_t finalize_rgba(const FinalizeRgbaWork& work) noexcept {
  if (!work.clean.valid(4U) || !work.destination.valid(4U) || !work.stream ||
      !same_extent(work.clean.width, work.clean.height, work.destination.width,
                   work.destination.height) ||
      (work.semantic.pixels &&
       (!work.semantic.valid(4U) || !same_extent(work.clean.width, work.clean.height,
                                                 work.semantic.width, work.semantic.height))))
    return cudaErrorInvalidValue;
  const auto submit = [&](IntRect region) {
    region.x1 = std::clamp(region.x1, 0, work.clean.width);
    region.y1 = std::clamp(region.y1, 0, work.clean.height);
    region.x2 = std::clamp(region.x2, 0, work.clean.width);
    region.y2 = std::clamp(region.y2, 0, work.clean.height);
    if (region.x2 <= region.x1 || region.y2 <= region.y1)
      return cudaSuccess;
    return detail::launch_finalize_rgba(
        {work.clean, work.semantic, work.destination, region, as_stream(work.stream)});
  };
  if (work.full_image)
    return submit({0, 0, work.clean.width, work.clean.height});
  for (const auto region : work.regions) {
    const auto status = submit(region);
    if (status != cudaSuccess)
      return status;
  }
  return cudaSuccess;
}

std::int32_t raster_mask_rgba(const MaskRgbaWork& work) noexcept {
  if (work.mask_stack.owners &&
      work.mask_stack.stride < static_cast<std::size_t>(work.overlay.width))
    return cudaErrorInvalidValue;
  if (!writable_rgba(work.overlay, work.stream) || work.mask == nullptr ||
      !indexed_instances_fit(1, work.overlay.width, work.overlay.height)) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_draw_manual_mask_rgba_pitched({work.overlay, work.mask, work.color,
                                                       as_stream(work.stream), work.mask_stack,
                                                       work.allowed_regions});
}

std::int32_t raster_mask_runs_rgba(const MaskRunsRgbaWork& work) noexcept {
  // CLEANUP-IGNORE: RLE-mask validation and launch semantics are independent from category-color generation.
  if (!writable_rgba(work.overlay, work.stream) || work.run_pairs == nullptr ||
      work.run_count == 0U ||
      work.run_count > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
    return cudaErrorInvalidValue;
  }
  if (!std::isfinite(work.source_x) || !std::isfinite(work.source_y) ||
      !std::isfinite(work.target_x) || !std::isfinite(work.target_y) ||
      !std::isfinite(work.scale_x) || !std::isfinite(work.scale_y) || work.scale_x < 0 ||
      work.scale_y < 0)
    return cudaErrorInvalidValue;
  if ((work.scale_x != 1 || work.scale_y != 1 || work.source_x != work.target_x ||
       work.source_y != work.target_y) &&
      (work.overlay.pitch_bytes % alignof(std::uint32_t) != 0U ||
       reinterpret_cast<std::uintptr_t>(work.overlay.pixels) % alignof(std::uint32_t) != 0U))
    return cudaErrorInvalidValue;
  return detail::launch_draw_manual_mask_runs_rgba_pitched(
      {work.overlay, work.run_pairs, work.run_count, work.color, as_stream(work.stream), work.clip,
       work.source_x, work.source_y, work.target_x, work.target_y, work.scale_x, work.scale_y});
}

std::int32_t raster_box_outline_rgba(const BoxOutlineRgbaWork& work) noexcept {
  if (!drawable_box(work.overlay, work.box, work.thickness, work.stream)) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_draw_box_outline_rgba_pitched({work.overlay, work.box, work.color,
                                                       work.thickness, as_stream(work.stream),
                                                       work.clip, work.allowed_regions});
}

std::int32_t raster_selection_handles_rgba(const SelectionHandlesRgbaWork& work) noexcept {
  if (!drawable_box(work.overlay, work.box, work.handle_radius, work.stream)) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_draw_selection_handles_rgba_pitched(
      {work.overlay, work.box, work.handle_radius, work.color, as_stream(work.stream), work.clip});
}

std::int32_t raster_polyline_rgba(const PolylineRgbaWork& work) noexcept {
  if (!drawable_points(work.overlay, work.points, 2, work.thickness, work.stream)) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_draw_polyline_rgba_pitched({work.overlay, work.points, work.closed,
                                                    work.color, work.thickness,
                                                    as_stream(work.stream), work.clip});
}

std::int32_t raster_points_rgba(const PointsRgbaWork& work) noexcept {
  // CLEANUP-IGNORE: Point and polyline entry points preserve distinct typed work contracts and CUDA launches.
  if (!work.excluded.valid() ||
      !drawable_points(work.overlay, work.points, 1, work.radius, work.stream)) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_draw_points_rgba_pitched({work.overlay, work.points, work.radius,
                                                  work.color, as_stream(work.stream), work.clip,
                                                  work.excluded});
}

std::int32_t raster_skeleton_rgba(const SkeletonRgbaWork& work) noexcept {
  if (!work.excluded.valid() ||
      !drawable_points(work.overlay, work.points, 1, work.thickness, work.stream) ||
      work.edges.edge_indices == nullptr || work.edges.edge_count <= 0 ||
      work.edges.edge_count > std::numeric_limits<int>::max() / 2) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_draw_skeleton_rgba_pitched(
      {work.overlay, work.points, work.edges, work.color, work.thickness, as_stream(work.stream),
       work.clip, work.excluded});
}

std::int32_t pack_bool_masks(const BoolMaskPackWork& work) noexcept {
  if (work.mask_count == 0)
    return cudaSuccess;
  if (work.masks == nullptr || work.packed_masks == nullptr || work.mask_count < 0 ||
      work.pixels_per_mask <= 0 || work.bytes_per_mask <= 0 || !work.stream ||
      work.pixels_per_mask > std::numeric_limits<std::int64_t>::max() - 7 ||
      work.bytes_per_mask != (work.pixels_per_mask + 7) / 8 ||
      work.mask_count > std::numeric_limits<std::int64_t>::max() / work.bytes_per_mask ||
      work.mask_count > std::numeric_limits<std::int64_t>::max() / work.pixels_per_mask ||
      work.mask_count * work.bytes_per_mask >
          static_cast<std::int64_t>(std::numeric_limits<int>::max()) * 256) {
    return cudaErrorInvalidValue;
  }
  return detail::launch_pack_bool_masks_cuda({work.masks, work.packed_masks, work.mask_count,
                                              work.pixels_per_mask, work.bytes_per_mask,
                                              as_stream(work.stream)});
}
}  // namespace mmltk::backend::imaging::raster
