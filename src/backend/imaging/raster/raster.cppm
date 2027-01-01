module;
#include <cstddef>
#include "mask_logits.h"
#include <cstdint>
#include <span>
#include <vector>
#include "detail/raster_cuda_abi.h"
#include "skeleton_projection.h"
/// Submit device image composition and shape drawing using caller-owned buffers retained through
/// stream completion.
export module mmltk.backend.imaging.raster;

export namespace mmltk::backend::imaging::raster {
/// Describe a pixel pointer, dimensions and byte distance between rows.
template <class Pixel>
using PitchedView = detail::draw_launch::PitchedSurface<Pixel*>;
/// Borrow a writable pitched image.
using MutableBytes = PitchedView<std::uint8_t>;
/// Borrow a pitched source for read-only operations.
using ConstBytes = PitchedView<const std::uint8_t>;
/// Check 25 coordinate pairs and queue their packed RGBA samples into reusable caller-owned device
/// storage. Keep the destination alive across asynchronous launches.
[[nodiscard]] std::int32_t probe_rgba(ConstBytes, std::uint32_t* samples,
                                      std::span<const std::uint32_t, 50> coordinates,
                                      std::uintptr_t stream) noexcept;
/// Resize pitched RGBA with integer nearest sampling or bilinear interpolation on a nonzero stream.
[[nodiscard]] std::int32_t scale_rgba(ConstBytes, MutableBytes, std::uintptr_t stream,
                                      bool bilinear = false) noexcept;
/// Contiguous device byte image without row padding.
using PackedImage = detail::draw_launch::PackedImageU8;
/// Three byte intensities for opaque strokes.
using RgbColor = detail::draw_launch::RgbColorU8;
/// Byte intensities and explicit opacity for overlay writes.
using RgbaColor = detail::draw_launch::RgbaColorU8;
/// Protected output rectangles expressed as origins and sizes.
using ExcludedRects = detail::draw_launch::ExcludedRects;
/// Half-open pixel bounds used for clipping and regional updates.
using IntRect = detail::draw_launch::IntRect;
/// Interleaved device coordinates for ordered vertices.
using PointBuffer = detail::draw_launch::PointBuffer;
/// Indexed device connections referencing vertex positions.
using EdgeBuffer = detail::draw_launch::EdgeBuffer;
/// Parallel geometry, palette and class arrays with an optional device prefix count.
using BoxLabelInputs = detail::draw_launch::BoxLabelInputs;
/// Per-instance mask planes accompanying labeled rectangles.
using MaskBoxLabelInputs = detail::draw_launch::MaskBoxLabelInputs;
/// Rule for combining visible analysis layers.
using OverlayBlend = detail::draw_launch::OverlayBlend;
/// Output-to-source mapping and optional mask replacements.
using MaskProjection = detail::draw_launch::MaskProjection;
/// Shared pixel ownership and mask ordering controls.
using MaskStack = detail::draw_launch::MaskStack;
/// Binary coverage replacing an instance’s original support.
using MaskPatch = detail::draw_launch::MaskPatch;
/// Union of permitted image rectangles, unrestricted when empty.
using RegionClip = detail::draw_launch::RegionClip;

/// Non-owning handle to the CUDA stream used for drawing.
struct NativeStream {
  /// Native pointer represented as a pointer-sized integer.
  std::uintptr_t value = 0U;
  /// Start without a submission stream.
  NativeStream() noexcept = default;

  /// Capture an existing stream address without taking ownership.
  NativeStream(void* native) noexcept : value(reinterpret_cast<std::uintptr_t>(native)) {}

  /// Return true for a nonzero stream address.
  [[nodiscard]] explicit operator bool() const noexcept { return value != 0U; }
};

/// Generate device RGB triples for a batch of labeled instances.
struct CategoryColorWork final {
  /// Borrow one zero-based class number per instance.
  const int* labels = nullptr;
  /// Number of labels, bounded by the signed integer launch range.
  std::size_t count = 0U;
  /// Positive palette size for nonempty work.
  int category_count = 0;
  /// Destination for three bytes per input label.
  std::uint8_t* colors_rgb = nullptr;
  /// Borrow the stream through completion of palette generation.
  NativeStream stream{};
};

/// Apply dense masks, rectangle borders and numeric labels to packed RGB.
struct MaskBoxLabelRgbWork final {
  /// Writable contiguous RGB triples in row-major order.
  PackedImage image{};
  /// Borrow dense foreground planes, boxes, palette bytes and labels.
  MaskBoxLabelInputs instances{};
  /// Mask interpolation fraction from zero through one.
  float mask_alpha = 0.0F;
  /// Positive exterior stroke extent in pixels.
  int box_thickness = 1;
  /// Nonzero submission handle for a nonempty batch.
  NativeStream stream{};
};

/// Render an ordered subset of analysis results onto RGBA pixels.
struct InstanceOverlayRgbaWork final {
  /// Writable pitched overlay with addressable full scanlines.
  MutableBytes overlay{};
  /// Bound the compact box records and supply associated labels and colors.
  BoxLabelInputs instances{};
  /// Optional dense Boolean source planes consumed when logits and replacements are absent.
  const bool* masks = nullptr;
  /// Mask coverage from transparent zero through opaque 255.
  std::uint8_t mask_alpha = 0U;
  /// Outline extent in pixels, zero for no box stroke.
  int box_thickness = 1;
  /// Execution handle for nonempty instance submissions.
  NativeStream stream{};
  /// Show numeric class IDs above the boxes.
  bool labels = true;
  /// Combine the finished instance layer with prior coverage, replacing by default.
  OverlayBlend blend = OverlayBlend::Replace;
  /// Optional scores indexed by original model output position.
  const float* confidences = nullptr;
  /// Accept scores meeting or exceeding this threshold.
  float confidence_threshold = 0.0F;
  /// Alternative half- or single-precision mask planes sampled at source pixel centers.
  MaskLogits mask_logits{};
  /// Optional painting order into compact geometry, incompatible with a device prefix count.
  /// Out-of-range entries are skipped.
  const std::uint32_t* indices{};
  /// Number of ordered entries, zero without indices and at most the instance count.
  int index_count{};
  /// Optional inverse affine mapping and per-instance overrides in source pixel space.
  MaskProjection mask_projection{};
  /// Half-open output rectangle. All zero coordinates select the full image.
  IntRect region{};
  /// Optional shared priorities with a row stride covering the overlay width.
  MaskStack mask_stack{};
  /// Apply a constant foreground tint while retaining per-class box colors.
  bool uniform_mask_color = false;
  /// Foreground tint selected by the uniform override.
  RgbColor mask_color{};
  /// Optional per-instance clip unions evaluated in output coordinates.
  const RegionClip* allowed_regions{};
  /// Map compact geometry to source masks, colors, labels and scores. A device prefix count is
  /// incompatible with remapping.
  const std::uint32_t* source_indices{};
  /// Original plane capacity, at least the instance count when remapping and zero otherwise.
  int source_count{};
};

/// Blend a four-channel foreground onto an equal-sized packed BGR plane.
struct CompositeRgbaOverBgrWork final {
  /// Writable destination with at least three bytes per pixel.
  MutableBytes base_bgr{};
  /// Straight-alpha input matching the base dimensions.
  ConstBytes overlay_rgba{};
  /// Nonzero stream ordering the in-place composition.
  NativeStream stream{};
};

/// Merge equal-sized RGBA surfaces with optional preservation of transparency.
struct CompositeRgbaWork final {
  /// Mutable backdrop receiving the result.
  MutableBytes base_rgba{};
  /// Read-only foreground whose alpha controls the blend.
  ConstBytes overlay_rgba{};
  /// Required stream for the RGBA pass.
  NativeStream stream{};
  /// Use combined source and base alpha when blending translucent pixels.
  bool preserve_alpha = false;
};

/// Update selected destination regions from clean pixels and optional semantic coverage. Clip
/// half-open regions to the image and skip empty coverage.
struct FinalizeRgbaWork final {
  /// Full-size source supplying unchanged image pixels.
  ConstBytes clean{};
  /// Optional equally sized foreground overlay.
  ConstBytes semantic{};
  /// Full-size output writable over every requested region.
  MutableBytes destination{};
  /// Borrow half-open update regions during submission. Empty intersections write nothing.
  std::span<const IntRect> regions{};
  /// Process the entire image regardless of the region list.
  bool full_image = true;
  /// Stream preserving region submission order.
  NativeStream stream{};
};

/// Color nonzero authored foreground pixels in a destination rectangle.
struct MaskRgbaWork final {
  /// Mutable RGBA region matching the dense mask extents.
  MutableBytes overlay{};
  /// One packed foreground byte per output position.
  const std::uint8_t* mask = nullptr;
  /// Straight-alpha replacement for permitted foreground pixels.
  RgbaColor color{};
  /// Required execution stream for this authored layer.
  NativeStream stream{};
  /// Optional priority plane allowing equal-order replacement.
  MaskStack mask_stack{};
  /// Permitted output rectangles with optional subregion offsets.
  RegionClip allowed_regions{};
};

/// Draw row-major foreground intervals directly or project their edges into an overlay.
struct MaskRunsRgbaWork final {
  /// RGBA surface requiring word-aligned address and pitch under geometric projection.
  MutableBytes overlay{};
  /// Borrow consecutive start and length words, using row-local runs when projecting.
  const std::uint32_t* run_pairs = nullptr;
  /// Number of intervals, positive and within the signed integer range.
  std::uint32_t run_count = 0U;
  /// Replacement pixel shared by all covered positions.
  RgbaColor color{};
  /// Required stream for the interval rasterization.
  NativeStream stream{};
  /// Half-open visible destination bounds, unrestricted by default.
  IntRect clip{0, 0, 2147483647, 2147483647};
  /// Finite source pivot in horizontal pixel units.
  float source_x = 0;
  /// Finite source pivot in vertical pixel units.
  float source_y = 0;
  /// Finite projected column corresponding to the source pivot.
  float target_x = 0;
  /// Finite projected row corresponding to the source pivot.
  float target_y = 0;
  /// Nonnegative finite horizontal magnification. A zero scale on either axis suppresses projected
  /// writes.
  float scale_x = 1;
  /// Nonnegative finite vertical magnification.
  float scale_y = 1;
};

/// Stroke an ordered positive-area rectangle within a clipped view.
struct BoxOutlineRgbaWork final {
  /// RGBA destination receiving opaque border pixels.
  MutableBytes overlay{};
  /// Positive-area shape with exclusive right and lower edges.
  IntRect box{};
  /// Byte tint of the box border.
  RgbColor color{};
  /// Border extent from one through 46340 pixels.
  int thickness = 1;
  /// Required stream for the clipped box pass.
  NativeStream stream{};
  /// Limit drawing to the intersection with the destination.
  IntRect clip{0, 0, 2147483647, 2147483647};
  /// Nonempty region lists restrict the stroke to permitted interior edges.
  RegionClip allowed_regions{};
};

/// Mark the four included corner pixels of a selected box.
struct SelectionHandlesRgbaWork final {
  /// Writable RGBA destination for corner squares.
  MutableBytes overlay{};
  /// Positive-area half-open region under selection.
  IntRect box{};
  /// Inclusive square half-size from one through 46340 pixels.
  int handle_radius = 1;
  /// Marker channels including the desired opacity.
  RgbaColor color{};
  /// Required submission stream for corner markers.
  NativeStream stream{};
  /// Restrict squares to the visible part of the surface.
  IntRect clip{0, 0, 2147483647, 2147483647};
};

/// Draw connected line segments through an ordered vertex list.
struct PolylineRgbaWork final {
  /// RGBA surface retaining pixels outside the stroke.
  MutableBytes overlay{};
  /// At least two interleaved device coordinate pairs.
  PointBuffer points{};
  /// Add the segment from the last point to the first.
  bool closed = false;
  /// Opaque color for the entire path.
  RgbColor color{};
  /// Maximum center-to-segment distance from one through 46340 pixels.
  int thickness = 1;
  /// Required stream for the connected path.
  NativeStream stream{};
  /// Visible drawing rectangle in destination pixels.
  IntRect clip{0, 0, 2147483647, 2147483647};
};

/// Place circular landmarks on permitted portions of the surface.
struct PointsRgbaWork final {
  /// Writable destination for landmark markers.
  MutableBytes overlay{};
  /// At least one device coordinate pair.
  PointBuffer points{};
  /// Maximum center distance from one through 46340 pixels.
  int radius = 1;
  /// Landmark tint and opacity.
  RgbaColor color{};
  /// Stream required for reading points and writing the target.
  NativeStream stream{};
  /// Half-open region restricting landmark coverage.
  IntRect clip{0, 0, 2147483647, 2147483647};
  /// Optional protected areas with backing required for nonzero counts.
  ExcludedRects excluded{};
};

/// Connect indexed landmarks with clipped line segments.
struct SkeletonRgbaWork final {
  /// Pitched surface receiving the rendered connections.
  MutableBytes overlay{};
  /// Nonempty device vertex array in destination coordinates.
  PointBuffer points{};
  /// Nonempty endpoint pairs indexing the vertex array.
  EdgeBuffer edges{};
  /// Opaque color used for each valid connection.
  RgbColor color{};
  /// Maximum segment distance from one through 46340 pixels.
  int thickness = 1;
  /// Required stream ordering reads of both geometry arrays.
  NativeStream stream{};
  /// Bounds applied before evaluating joint connections.
  IntRect clip{0, 0, 2147483647, 2147483647};
  /// Optional rectangles where no connection pixels may be written.
  ExcludedRects excluded{};
};

/// Compact a batch of equal-size Boolean masks into bytes.
struct BoolMaskPackWork final {
  /// Borrow consecutive foreground planes until the stream completes.
  const bool* masks = nullptr;
  /// Writable byte array with each plane starting on a byte boundary.
  std::uint8_t* packed_masks = nullptr;
  /// Nonnegative number of input planes, zero for no work.
  std::int64_t mask_count = 0;
  /// Positive sample count shared by every input mask.
  std::int64_t pixels_per_mask = 0;
  /// Exact per-plane byte count rounded up from the bit count.
  std::int64_t bytes_per_mask = 0;
  /// Required stream for nonempty packing work.
  NativeStream stream{};
};

/// Return packed host RGB triples, mapping invalid labels to class zero and using at least one
/// class.
[[nodiscard]] std::vector<std::uint8_t> category_colors(std::span<const int> labels,
                                                        int category_count);
/// Queue palette generation for a positive class count. Empty batches succeed without device work.
[[nodiscard]] std::int32_t build_category_colors_cuda(const CategoryColorWork& work) noexcept;
/// Blend masks in instance order and draw labels and borders. Reject unsafe signed indexing or
/// invalid drawing settings.
[[nodiscard]] std::int32_t raster_mask_boxes_rgb(const MaskBoxLabelRgbWork& work) noexcept;
/// Check dimensions, remapping counts and storage spans before queueing the selected region.
/// Out-of-range device indices are skipped at draw time.
[[nodiscard]] std::int32_t raster_instance_overlay_rgba(
    const InstanceOverlayRgbaWork& work) noexcept;
/// Blend a matching RGBA overlay into pitched BGR, rejecting invalid views or a missing stream.
[[nodiscard]] std::int32_t composite_rgba_over_bgr(const CompositeRgbaOverBgrWork& work) noexcept;
/// Composite matching RGBA planes in place and report invalid dimensions or stream.
[[nodiscard]] std::int32_t composite_rgba(const CompositeRgbaWork& work) noexcept;
/// Clip requested regions, skip empty intersections and stop submission on the first launch error.
[[nodiscard]] std::int32_t finalize_rgba(const FinalizeRgbaWork& work) noexcept;
/// Paint a dense mask respecting ownership priorities and clip unions. Reject insufficient owner
/// stride.
[[nodiscard]] std::int32_t raster_mask_rgba(const MaskRgbaWork& work) noexcept;
/// Validate run count, finite projection and destination alignment before dispatching clipped
/// foreground intervals.
[[nodiscard]] std::int32_t raster_mask_runs_rgba(const MaskRunsRgbaWork& work) noexcept;
/// Draw a positive-area box with bounded stroke thickness or return invalid-value status.
[[nodiscard]] std::int32_t raster_box_outline_rgba(const BoxOutlineRgbaWork& work) noexcept;
/// Queue clipped corner squares for a valid box and positive bounded radius.
[[nodiscard]] std::int32_t raster_selection_handles_rgba(
    const SelectionHandlesRgbaWork& work) noexcept;
/// Stroke two or more device vertices, optionally closing the final segment.
[[nodiscard]] std::int32_t raster_polyline_rgba(const PolylineRgbaWork& work) noexcept;
/// Queue one or more point markers, clipping coverage to the allowed portion of the surface.
[[nodiscard]] std::int32_t raster_points_rgba(const PointsRgbaWork& work) noexcept;
/// Draw valid endpoint pairs while skipping out-of-range indices and excluded pixels.
[[nodiscard]] std::int32_t raster_skeleton_rgba(const SkeletonRgbaWork& work) noexcept;
/// Render optional joints and uncertainty from uploaded projection words, optionally complementing
/// RGB. Stop on the first failed pass.
[[nodiscard]] std::int32_t raster_projected_skeleton(MutableBytes, const std::uint32_t* words,
                                                     const SkeletonProjection&, NativeStream,
                                                     bool joints = true, bool uncertainty = false,
                                                     bool complementary = false,
                                                     ExcludedRects excluded = {}) noexcept;
/// Pack masks low bit first. Reject inconsistent byte strides, overflowing counts and unsupported
/// launch sizes.
[[nodiscard]] std::int32_t pack_bool_masks(const BoolMaskPackWork& work) noexcept;
}  // namespace mmltk::backend::imaging::raster
