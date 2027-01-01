#pragma once
#include "frameworks/gpu/image/image_types.h"
// The launcher invocations are the single declaration list for the typed CUDA boundary.
#include <cuda_runtime_api.h>
#include <cstddef>
#include "mask_logits.h"
#include <cstdint>

namespace mmltk::backend::imaging::raster::detail {
/// Define the typed records shared by host launchers and drawing kernels.
namespace draw_launch {
/// Borrow a device rectangle with independent row spacing and pointer mutability.
template <typename PixelPtrT>
struct PitchedSurface {
  /// Address of the first byte in the active region.
  PixelPtrT pixels = nullptr;
  /// Distance in bytes between consecutive scanlines.
  std::size_t pitch_bytes = 0;
  /// Number of active pixels per row.
  int width = 0;
  /// Number of rows in the surface.
  int height = 0;

  /// Check address, positive dimensions and sufficient byte pitch for the channel count.
  [[nodiscard]] bool valid(const std::size_t channels) const noexcept {
    return pixels != nullptr && width > 0 && height > 0 &&
           pitch_bytes >= static_cast<std::size_t>(width) * channels;
  }
};

/// Check address and positive dimensions only. The caller supplies adequate row pitch.
template <typename PixelPtrT>
[[nodiscard]] inline bool is_valid(const PitchedSurface<PixelPtrT>& surface) {
  return surface.pixels != nullptr && surface.width > 0 && surface.height > 0;
}

/// Writable byte-addressed device surface.
using MutableSurfaceU8 = PitchedSurface<std::uint8_t*>;
/// Read-only byte-addressed device input.
using ConstSurfaceU8 = PitchedSurface<const std::uint8_t*>;

/// Scale a described input plane into pitched RGBA output.
struct ScaleRgbaLaunch {
  /// Borrow source pixels and their row pitch until completion.
  ConstSurfaceU8 source;
  /// Writable destination defining the scaled output dimensions.
  MutableSurfaceU8 target;
  /// Execution stream ordering reads and scaled writes.
  cudaStream_t stream = nullptr;
  /// Use pixel-center interpolation when enabled and nearest sampling otherwise.
  bool bilinear = false;
  /// Source format and channel layout used to fetch samples.
  frameworks::gpu::ImagePlaneDescriptor input{};
};

/// Sample a fixed set of RGBA pixels without copying the entire image.
struct ProbeRgbaLaunch {
  /// Read-only pitched surface containing all requested positions.
  ConstSurfaceU8 source;
  /// Device destination for 25 packed 32-bit values.
  std::uint32_t* samples = nullptr;
  /// Twenty-five in-bounds column and row pairs in result order.
  std::uint32_t coordinates[50]{};
  /// Execution stream for sampling and subsequent readback.
  cudaStream_t stream = nullptr;
};

/// Mutable tightly packed image with byte channels.
struct PackedImageU8 {
  /// Device address of the first interleaved pixel.
  std::uint8_t* pixels = nullptr;
  /// Pixels per row with no trailing padding.
  int width = 0;
  /// Number of contiguous image rows.
  int height = 0;
};

/// Require packed storage and positive dimensions.
[[nodiscard]] inline bool is_valid(const PackedImageU8& image) {
  return image.pixels != nullptr && image.width > 0 && image.height > 0;
}

/// Use one pixel when a requested size is nonpositive.
[[nodiscard]] constexpr inline int normalized_positive_size(const int value) noexcept {
  return value > 0 ? value : 1;
}

/// Generate one palette color per zero-based class label.
struct InstanceColorBuildLaunch {
  /// Read one device integer per instance.
  const int* labels = nullptr;
  /// Number of RGB triples to generate.
  std::size_t count = 0;
  /// Palette size used for hue spacing and label bounds.
  int num_classes = 0;
  /// Writable device buffer of three bytes per instance.
  std::uint8_t* colors_rgb = nullptr;
  /// Execution stream ordering palette generation before drawing.
  cudaStream_t stream = nullptr;
};

/// Parallel geometry, color and label arrays for instance rendering.
struct BoxLabelInputs {
  /// Four pixel edges per instance in left, top, right, bottom order.
  const float* boxes = nullptr;
  /// Three RGB bytes per source instance, addressed after any source remapping.
  const std::uint8_t* colors = nullptr;
  /// Class numbers used for numeric captions.
  const int* labels = nullptr;
  /// Bound the geometry arrays and the dense source prefix when no remapping is supplied.
  int instance_count = 0;
  /// Optional stream-ordered device count restricting the populated prefix. The instance count
  /// still bounds storage.
  const std::int64_t* device_instance_count = nullptr;
};

/// Pair optional mask planes with instance box and class data.
struct MaskBoxLabelInputs {
  /// Contiguous Boolean foreground planes in source instance order.
  const bool* masks = nullptr;
  /// Pixel-space corners for each drawable instance.
  const float* boxes = nullptr;
  /// Packed RGB triples indexed by source instance.
  const std::uint8_t* colors = nullptr;
  /// Device class IDs used when drawing captions.
  const int* labels = nullptr;
  /// Maximum number of instances backed by the arrays.
  int instance_count = 0;
  /// Optional compact prefix length read on device within the storage bound.
  const std::int64_t* device_instance_count = nullptr;
};

/// Paint instance masks and outlines onto packed RGB pixels.
struct MaskBoxLabelRgbLaunch {
  /// Writable three-channel image with contiguous scanlines.
  PackedImageU8 image;
  /// Device geometry, labels and optional foreground coverage.
  MaskBoxLabelInputs instances;
  /// Unit interpolation weight used for mask color.
  float mask_alpha = 0.0f;
  /// Requested outline thickness in pixels.
  int box_thickness = 1;
  /// Stream on which the RGB image is updated.
  cudaStream_t stream = nullptr;
};

/// Three unsigned byte intensities for opaque drawing.
struct RgbColorU8 {
  /// Red intensity from zero through 255.
  std::uint8_t r = 0;
  /// Green intensity from zero through 255.
  std::uint8_t g = 0;
  /// Blue intensity from zero through 255.
  std::uint8_t b = 0;
};

/// Straight-alpha byte color written to an overlay.
struct RgbaColorU8 {
  /// Red component before opacity weighting.
  std::uint8_t r = 0;
  /// Green component before opacity weighting.
  std::uint8_t g = 0;
  /// Blue component before opacity weighting.
  std::uint8_t b = 0;
  /// Opacity byte defaulting to fully opaque.
  std::uint8_t a = 255;
};

/// Integer bounds using exclusive upper pixel edges.
struct IntRect {
  /// Left included column.
  int x1 = 0;
  /// Top included row.
  int y1 = 0;
  /// Horizontal edge after the final column.
  int x2 = 0;
  /// Vertical edge after the final row.
  int y2 = 0;
};

/// Borrow device vertices for point and line drawing.
struct PointBuffer {
  /// Interleaved signed column and row coordinates.
  const int* points_xy = nullptr;
  /// Number of coordinate pairs in the buffer.
  int point_count = 0;
};

/// Borrow indexed connections between supplied vertices.
struct EdgeBuffer {
  /// Device endpoint indices stored two per connection.
  const std::uint32_t* edge_indices = nullptr;
  /// Number of endpoint pairs available.
  int edge_count = 0;
};
/// Resolve a completed analysis layer against existing overlay pixels.
enum class OverlayBlend : std::uint8_t {
  /// Write the new layer directly when ownership tracking is absent.
  Replace,
  /// Saturate the RGB sum and retain existing alpha when both pixels are visible. A transparent
  /// pixel passes the other through.
  AddRgb,
  /// Composite new coverage over retained coverage using straight alpha.
  SourceOver,
  /// Keep the more opaque pixel, favoring existing coverage on ties.
  MaximumAlpha
};

/// Supply an instance-specific replacement mask in source coordinates.
struct MaskPatch {
  /// Optional tightly packed binary bytes overriding logits and dense masks.
  const std::uint8_t* pixels{};
  /// First source column represented by the patch.
  std::uint32_t x{};
  /// First source row represented by the patch.
  std::uint32_t y{};
  /// Patch row length in pixels.
  std::uint32_t width{};
  /// Number of packed patch rows.
  std::uint32_t height{};
};

/// Restrict output writes to a union of device rectangles. An empty union allows every pixel.
struct RegionClip {
  /// Device list of permitted output-coordinate bounds.
  const IntRect* rectangles{};
  /// Number of active rectangles, zero for unrestricted coverage.
  std::uint32_t count{};
  /// Horizontal offset mapping local pixels to output columns.
  int origin_x{};
  /// Vertical offset mapping local pixels to output rows.
  int origin_y{};
};

/// Share output pixel priorities across ordered mask launches.
struct MaskStack {
  /// Writable per-pixel ownership plane retained between ordered launches.
  std::uint32_t* owners{};
  /// Owner row stride in pixels, allowing offset subregions.
  std::size_t stride{};
  /// Optional per-instance priorities. Later entries win ties within one pass, while a previously
  /// visible owner keeps ties across analysis passes.
  const std::uint32_t* orders{};
  /// Constant priority assigned to a single authored mask.
  std::uint32_t order{};
};

/// Map displayed pixel centers into the source mask space.
struct MaskProjection {
  /// Four floats per instance giving horizontal and vertical scale followed by translation.
  const float* inverse_affines{};
  /// Source mask canvas width in pixels.
  std::uint32_t width{};
  /// Source mask canvas height in pixels.
  std::uint32_t height{};
  /// Optional binary replacement descriptor per instance in source coordinates.
  const MaskPatch* patches{};
};

/// Draw confidence-filtered boxes, labels and masks into a bounded RGBA region.
struct AnalysisOverlayRgbaPitchedLaunch {
  /// Writable pitched output retaining earlier layers when blending.
  MutableSurfaceU8 overlay;
  /// Instance storage bound and borrowed source arrays.
  MaskBoxLabelInputs instances;
  /// Opacity byte applied to covered mask pixels.
  std::uint8_t mask_alpha = 0;
  /// Nonnegative outline width in pixels, with zero disabling strokes.
  int box_thickness = 1;
  /// Stream ordering input consumption and overlay updates.
  cudaStream_t stream = nullptr;
  /// Enable numeric class labels independently of the outline.
  bool labels = true;
  /// Policy for combining finished coverage with existing pixels.
  OverlayBlend blend = OverlayBlend::Replace;
  /// Optional source-indexed confidence scores for admission.
  const float* confidences = nullptr;
  /// Inclusive score cutoff when a confidence array is supplied.
  float confidence_threshold = 0.0F;
  /// Optional sampled foreground logits taking precedence over dense masks.
  MaskLogits mask_logits{};
  /// Ordered instance positions, or null to consume the dense prefix.
  const std::uint32_t* indices{};
  /// Number of positions in the explicit drawing order.
  int index_count{};
  /// Source transform, extents and optional replacement mask data.
  MaskProjection mask_projection{};
  /// Half-open nonempty output bounds to process within the overlay.
  IntRect region{};
  /// Optional priorities and shared ownership across mask passes.
  MaskStack mask_stack{};
  /// Override all instance mask tints with a single color.
  bool uniform_mask_color = false;
  /// RGB tint used when the uniform override is active.
  RgbColorU8 mask_color{};
  /// Optional per-instance unions restricting permitted output pixels.
  const RegionClip* allowed_regions{};
  /// Map compact geometry to source colors, labels, confidence and mask planes, leaving transforms
  /// and patches indexed by geometry.
  const std::uint32_t* source_indices{};
  /// Upper bound on remapped source indices.
  int source_count{};
};

/// Blend a straight-alpha overlay into a pitched three-channel image.
struct CompositeRgbaOverBgrPitchedLaunch {
  /// Mutable blue-first base pixels updated in place.
  MutableSurfaceU8 base_bgr;
  /// Borrowed RGBA input covering the base image.
  ConstSurfaceU8 overlay_rgba;
  /// Stream carrying the in-place blend.
  cudaStream_t stream = nullptr;
};

/// Combine two pitched RGBA planes in place.
struct CompositeRgbaOverRgbaPitchedLaunch {
  /// Mutable background and destination surface.
  MutableSurfaceU8 base_rgba;
  /// Read-only foreground with straight alpha.
  ConstSurfaceU8 overlay_rgba;
  /// Stream ordering reads of both surfaces before later use.
  cudaStream_t stream = nullptr;
  /// Account for translucent base coverage in the resulting alpha when enabled.
  bool preserve_alpha = false;
};

/// Copy a clean region and optionally blend semantic coverage into a matching target.
struct FinalizeRgbaLaunch {
  /// Required read-only base plane.
  ConstSurfaceU8 clean;
  /// Optional foreground plane matching the full clean dimensions.
  ConstSurfaceU8 semantic;
  /// Writable full-size surface receiving the selected region.
  MutableSurfaceU8 destination;
  /// Positive-area rectangle wholly within the clean image.
  IntRect region;
  /// Stream ordering final destination writes.
  cudaStream_t stream = nullptr;
};

/// Paint nonzero mask bytes into a pitched destination subregion.
struct ManualMaskRgbaPitchedLaunch {
  /// Writable rectangle whose dimensions also define the mask layout.
  MutableSurfaceU8 overlay_region;
  /// Packed device bytes with one value per destination pixel.
  const std::uint8_t* mask = nullptr;
  /// Replacement RGBA bytes for accepted foreground.
  RgbaColorU8 color;
  /// Execution stream shared with ordered mask passes.
  cudaStream_t stream = nullptr;
  /// Skip pixels already claimed at a strictly higher priority.
  MaskStack mask_stack{};
  /// Optional output-coordinate union permitting foreground writes.
  RegionClip allowed_regions{};
};

/// Rasterize encoded intervals directly into a clipped overlay.
struct ManualMaskRunsRgbaPitchedLaunch {
  /// Pitched destination whose width defines flattened run indexing.
  MutableSurfaceU8 overlay_region;
  /// Device start and length pairs. Use single-row intervals for geometric projection.
  const std::uint32_t* run_pairs = nullptr;
  /// Positive number of intervals to dispatch.
  std::uint32_t run_count = 0;
  /// Shared replacement bytes for every covered pixel.
  RgbaColorU8 color;
  /// Stream dispatching one block per run.
  cudaStream_t stream = nullptr;
  /// Half-open bounds restricting projected and direct writes.
  IntRect clip{0, 0, 2147483647, 2147483647};
  /// Horizontal source origin for pixel-edge projection.
  float source_x = 0;
  /// Vertical source origin for pixel-edge projection.
  float source_y = 0;
  /// Destination column corresponding to the source origin.
  float target_x = 0;
  /// Destination row corresponding to the source origin.
  float target_y = 0;
  /// Horizontal output pixels per source pixel.
  float scale_x = 1;
  /// Vertical output pixels per source pixel.
  float scale_y = 1;
};

/// Draw an opaque box perimeter in a clipped editor view.
struct BoxOutlineRgbaPitchedLaunch {
  /// Destination RGBA surface for the perimeter.
  MutableSurfaceU8 overlay;
  /// Rectangle with exclusive right and bottom bounds.
  IntRect box;
  /// RGB stroke written at full opacity.
  RgbColorU8 color;
  /// Stroke width normalized to at least one pixel.
  int thickness = 1;
  /// Stream used for the perimeter pass.
  cudaStream_t stream = nullptr;
  /// Restrict drawing to this rectangle intersected with the surface.
  IntRect clip{0, 0, 2147483647, 2147483647};
  /// Optional permitted regions that also select an interior stroke.
  RegionClip allowed_regions{};
};

/// Mark all four corners of a selected rectangle.
struct SelectionHandlesRgbaPitchedLaunch {
  /// Pitched editor surface receiving the handles.
  MutableSurfaceU8 overlay;
  /// Half-open bounds locating the four corner pixels.
  IntRect box;
  /// Square half-size in pixels, normalized to at least one.
  int handle_radius = 1;
  /// Replacement RGBA bytes for the handles.
  RgbaColorU8 color;
  /// Stream ordering the corner marker pass.
  cudaStream_t stream = nullptr;
  /// Limit handle coverage to the visible editing region.
  IntRect clip{0, 0, 2147483647, 2147483647};
};

/// Stroke an ordered device path in a clipped overlay.
struct PolylineRgbaPitchedLaunch {
  /// Destination receiving opaque line pixels.
  MutableSurfaceU8 overlay;
  /// Borrow at least two ordered vertices through completion.
  PointBuffer points;
  /// Connect the final vertex back to the first.
  bool closed = false;
  /// RGB value for covered stroke pixels.
  RgbColorU8 color;
  /// Effective line width in pixels, at least one.
  int thickness = 1;
  /// Stream carrying the path rasterization.
  cudaStream_t stream = nullptr;
  /// Visible portion of the path’s destination.
  IntRect clip{0, 0, 2147483647, 2147483647};
};

/// Suppress drawing within listed pixel rectangles.
struct ExcludedRects {
  /// Device groups of horizontal origin, vertical origin, width and height.
  const std::uint32_t* xywh = nullptr;
  /// Number of exclusion rectangles.
  std::uint32_t count{};

  /// Require a backing pointer only for nonempty exclusions.
  [[nodiscard]] constexpr bool valid() const noexcept { return !count || xywh; }
};

/// Draw point markers outside excluded regions.
struct PointsRgbaPitchedLaunch {
  /// Pitched destination for point markers.
  MutableSurfaceU8 overlay;
  /// Borrow at least one integer position.
  PointBuffer points;
  /// Marker radius in pixels with a minimum of one.
  int radius = 1;
  /// RGBA bytes stored at each accepted point sample.
  RgbaColorU8 color;
  /// Stream for point coverage updates.
  cudaStream_t stream = nullptr;
  /// Bounds within which markers may paint.
  IntRect clip{0, 0, 2147483647, 2147483647};
  /// Rectangles protected from marker coverage.
  ExcludedRects excluded{};
};

/// Draw indexed landmark connections in a clipped editor view.
struct SkeletonRgbaPitchedLaunch {
  /// Writable surface receiving the skeleton strokes.
  MutableSurfaceU8 overlay;
  /// Device positions addressed by the edge indices.
  PointBuffer points;
  /// Nonempty list of endpoint pairs referencing supplied points.
  EdgeBuffer edges;
  /// Opaque RGB tint for connected segments.
  RgbColorU8 color;
  /// Connection thickness normalized to a positive pixel count.
  int thickness = 1;
  /// Stream ordering reads of vertices and connections.
  cudaStream_t stream = nullptr;
  /// Restrict skeleton writes to the visible rectangle.
  IntRect clip{0, 0, 2147483647, 2147483647};
  /// Protect selected rectangles from skeleton strokes.
  ExcludedRects excluded{};
};
/// Bind kernel wrappers to their declared signatures to prevent accidental overloads.
template <class Signature>
struct Launcher;

/// Recognize a nonthrowing CUDA status function taking one const record reference.
template <class Record>
struct Launcher<cudaError_t(const Record&) noexcept> {
  /// Extract the exact reference type expected by the declared launcher.
  using Parameter = const Record&;
};
}  // namespace draw_launch

/// Declare each typed CUDA entry point from the shared invocation list.
#define MMLTK_RASTER_CUDA_LAUNCHER(name, type) \
  [[nodiscard]] cudaError_t name(const draw_launch::type& launch) noexcept;
/// Queue deterministic per-instance RGB generation from zero-based labels.
MMLTK_RASTER_CUDA_LAUNCHER(launch_build_instance_colors_from_zero_based_labels,
                           InstanceColorBuildLaunch)
/// Check surface pitch and input layout before dispatching nearest or bilinear RGBA conversion.
MMLTK_RASTER_CUDA_LAUNCHER(launch_scale_rgba, ScaleRgbaLaunch)
/// Queue 25 unchecked coordinate reads into packed RGBA words.
MMLTK_RASTER_CUDA_LAUNCHER(launch_probe_rgba, ProbeRgbaLaunch)
/// Blend instance masks and paint boxes and labels onto a packed RGB image.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_masks_boxes, MaskBoxLabelRgbLaunch)
/// Queue a bounded analysis pass, rejecting missing geometry or negative outline thickness.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_analysis_overlay_rgba_pitched,
                           AnalysisOverlayRgbaPitchedLaunch)
/// Composite visible foreground pixels into a pitched BGR base.
MMLTK_RASTER_CUDA_LAUNCHER(launch_composite_rgba_over_bgr_pitched,
                           CompositeRgbaOverBgrPitchedLaunch)
/// Blend foreground into a pitched RGBA base with optional retained transparency.
MMLTK_RASTER_CUDA_LAUNCHER(launch_composite_rgba_over_rgba_pitched,
                           CompositeRgbaOverRgbaPitchedLaunch)
/// Reject mismatched planes or invalid bounds before copying and compositing the selected region.
MMLTK_RASTER_CUDA_LAUNCHER(launch_finalize_rgba, FinalizeRgbaLaunch)
/// Write dense authored foreground subject to clip regions and shared ownership priority.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_manual_mask_rgba_pitched, ManualMaskRgbaPitchedLaunch)
/// Queue one block per encoded interval, rejecting absent or empty run storage.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_manual_mask_runs_rgba_pitched,
                           ManualMaskRunsRgbaPitchedLaunch)
/// Clip and dispatch a rectangle outline. An empty intersection succeeds without drawing.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_box_outline_rgba_pitched, BoxOutlineRgbaPitchedLaunch)
/// Queue four clipped corner handles with a positive effective radius.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_selection_handles_rgba_pitched,
                           SelectionHandlesRgbaPitchedLaunch)
/// Require at least two vertices and queue a clipped path stroke.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_polyline_rgba_pitched, PolylineRgbaPitchedLaunch)
/// Require at least one vertex and queue clipped marker drawing.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_points_rgba_pitched, PointsRgbaPitchedLaunch)
/// Require points and a nonempty connection buffer before drawing clipped skeleton segments.
MMLTK_RASTER_CUDA_LAUNCHER(launch_draw_skeleton_rgba_pitched, SkeletonRgbaPitchedLaunch)
#undef MMLTK_RASTER_CUDA_LAUNCHER
}  // namespace mmltk::backend::imaging::raster::detail
