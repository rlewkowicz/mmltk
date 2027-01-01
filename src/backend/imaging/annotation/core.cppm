module;
#include "backend/imaging/color_conversion.h"
#include <algorithm>
#include <cstddef>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>
/// Resolve editable capture geometry into frame masks, entity crops and dataset records.
export module mmltk.backend.imaging.annotation.core;
export import mmltk.backend.imaging.annotation.common;

export namespace mmltk::backend::imaging::annotation {
/// Discriminator shared by editable shapes and persisted scene records.
using AnnotationShapeType = ShapeType;
/// Floating-point pixel position used by editable geometry.
using AnnotationPoint = Point;
/// Constraint coupling the two tangent handles of a knot.
using AnnotationSplineHandleMode = SplineHandleMode;
/// Optional control position for a cubic segment.
using AnnotationSplineHandle = SplineHandle;
/// Curve anchor with incoming and outgoing controls.
using AnnotationSplineKnot = SplineKnot;
/// Rectangular annotation expressed by capture corners.
using AnnotationBoxShape = BoxShape;
/// Contiguous foreground interval indexed in row-major pixels.
using AnnotationDeferredMaskRun = MaskRun;
/// Shared source runs and crop transform awaiting projection.
using AnnotationDeferredMask = DeferredMask;
/// Region carrying dense pixels, local runs or deferred source data.
using AnnotationMaskShape = MaskShape;
/// Ordered curve anchors with optional closing segment.
using AnnotationSplineShape = SplineShape;
/// Editable location of a single landmark.
using AnnotationPointShape = PointShape;
/// Named landmark with a position and visibility state.
using AnnotationSkeletonNode = SkeletonNode;
/// Connection between two indexed landmarks.
using AnnotationSkeletonEdge = SkeletonEdge;
/// Landmarks and their connectivity for one annotated instance.
using AnnotationSkeletonShape = SkeletonShape;
/// Store one concrete geometry per scene object.
using AnnotationShapeVariant = Shape;
/// Associate an editable shape with its class, enabled flag and independent color suppression and
/// exemption ranges.
using AnnotationObject = Object;

/// Collect one enabled object's frame-local bounds, projected geometry and optional mask and RGBA
/// crop for export.
struct AnnotationResolvedObject {
  /// Zero-based position in the original object list, including skipped entries.
  std::size_t object_index = 0;
  /// Index into the current category list.
  std::size_t category_index = 0;
  /// Copy of the category label used for export.
  std::string class_name;
  /// Original geometry kind before rasterization.
  AnnotationShapeType shape_type = AnnotationShapeType::Box;
  /// Frame-local foreground bounds with geometric fallback.
  AnnotationBox bbox{};
  /// Dense frame-sized foreground bytes when rasterization supplies a mask.
  std::vector<std::uint8_t> mask;
  /// Row-major foreground intervals used by dataset compilation.
  std::string mask_rle;
  /// Projected point coordinates retained even without a positive-area box.
  std::vector<AnnotationPoint> points_xy;
  /// Packed crop pixels with binary mask coverage in the alpha channel.
  std::vector<std::uint8_t> crop_rgba;
  /// Crop width in pixels, zero without a crop.
  std::uint32_t crop_width = 0;
  /// Crop height in pixels, zero without a crop.
  std::uint32_t crop_height = 0;
};

/// Require positive dimensions, contained crop and output regions and at least one ordered,
/// nonoverlapping source run within bounds.
[[nodiscard]] bool annotation_deferred_mask_valid(const AnnotationMaskShape& shape) noexcept;
/// Return region pixels from dense data, local runs or projected source runs in that order. Invalid
/// run data yields no value.
[[nodiscard]] std::optional<std::vector<std::uint8_t>> project_annotation_mask_pixels(
    const AnnotationMaskShape& shape);
/// Form a manual label from the object count plus one.
[[nodiscard]] std::string next_annotation_object_id(std::size_t object_count);
/// Return the persisted mode spelling, falling back to the corner spelling.
const char* annotation_spline_handle_mode_name(AnnotationSplineHandleMode mode) noexcept;
/// Decode a persisted handle mode, defaulting unknown names to corner.
AnnotationSplineHandleMode annotation_spline_handle_mode_from_name(std::string_view value);
/// Map the active geometry alternative to its matching scene discriminator.
AnnotationShapeType annotation_shape_type(const AnnotationShapeVariant& shape);
/// Borrow the static scene spelling or return unknown for an invalid discriminator.
const char* annotation_shape_type_name(AnnotationShapeType shape_type);
/// Bound capture geometry including enabled controls or visible landmarks. Empty point sets yield
/// no box.
std::optional<AnnotationBox> annotation_object_bbox(const AnnotationObject& object);
/// Sample each cubic at least once after the first anchor, returning to the start for closed
/// curves.
std::vector<AnnotationPoint> sample_annotation_spline_points(const AnnotationSplineShape& spline,
                                                             int samples_per_segment = 32);

/// Connect two positions in the category’s keypoint list.
struct AnnotationCategorySkeletonEdge {
  /// Index of the first keypoint in the connection.
  std::size_t source_index = 0;
  /// Index of the second keypoint in the connection.
  std::size_t target_index = 0;
};

/// Dataset class with optional ordered landmarks and connectivity.
struct AnnotationCategory {
  /// Start with ID one and no class name or landmarks.
  AnnotationCategory() = default;

  /// Take ownership of the supplied class name and assign its dataset ID.
  AnnotationCategory(int id_in, std::string name_in) : id(id_in), name(std::move(name_in)) {}

  /// Persisted class number within a dense zero-based or one-based range.
  int id = 1;
  /// Class label also used to name entity directories.
  std::string name;
  /// Landmark labels in the order referenced by skeleton edges.
  std::vector<std::string> keypoints;
  /// Pairs of indices describing the expected skeleton.
  std::vector<AnnotationCategorySkeletonEdge> skeleton_edges;
};

/// Dataset identity and ordered class definitions for scene resolution.
struct AnnotationCategories {
  /// Name written to category metadata.
  std::string dataset_name = "annotation-dataset";
  /// Classes indexed by each annotation object.
  std::vector<AnnotationCategory> items;
};

/// Choose the dataset destination and partition for a scene.
struct AnnotationSaveConfig {
  /// Required base directory for images, metadata and manifests.
  std::filesystem::path output_root;
  /// Partition name used for scene directories and entity prefixes.
  std::string split = "train";
};

/// Locate a saved scene and any per-object crops produced alongside it.
struct AnnotationSaveResult {
  /// Path to the complete frame PNG.
  std::filesystem::path scene_image_path;
  /// Path to the corresponding per-object JSON lines.
  std::filesystem::path scene_jsonl_path;
  /// Paths of the generated transparent crops in emission order.
  std::vector<std::filesystem::path> entity_paths;
  /// Numeric scene stem allocated within the split.
  std::uint32_t scene_index = 0;
};

/// Predicted foreground intervals tied to a specific image size.
struct AnnotationEncodedMask {
  /// Expected image width in pixels.
  std::uint32_t width = 0U;
  /// Expected image height in pixels.
  std::uint32_t height = 0U;
  /// Zero-based row-major start and foreground length in pixels.
  std::vector<std::pair<std::uint32_t, std::uint32_t>> runs;
};

/// Clamp a color component to zero through one.
[[nodiscard]] inline float annotation_clamp_unit(const float value) noexcept {
  return std::clamp(value, 0.0f, 1.0f);
}

/// Reduce a finite hue in degrees modulo one full turn.
[[nodiscard]] inline float annotation_wrap_hue(const float hue_degrees) noexcept {
  constexpr float kHueRange = 360.0f;
  float wrapped = std::fmod(hue_degrees, kHueRange);
  if (wrapped < 0.0f) {
    wrapped += kHueRange;
  }
  return wrapped;
}

/// Convert one blue, green, red byte triple into a normalized color sample with hue in degrees.
[[nodiscard]] inline AnnotationHsv annotation_bgr_to_hsv(const std::uint8_t b, const std::uint8_t g,
                                                         const std::uint8_t r) noexcept {
  return rgb_to_hsv<AnnotationHsv>(r, g, b);
}

/// Require a full packed BGR frame and write its converted RGB pixels as PNG, throwing on encoder
/// failure.
void write_annotation_frame_png(const std::filesystem::path& path, const AnnotationFrame& frame);
/// Normalize the sampled center, clear tolerances and end sampling.
void recenter_annotation_range(AnnotationColorRange& range, const AnnotationHsv& center);
/// Return true when any positive tolerance extends the color window.
bool annotation_range_active(const AnnotationColorRange& range);
/// Require strictly increasing corners along both axes.
bool annotation_box_has_area(const AnnotationBox& box);

/// Return the shared pixel rectangle or an empty box for disjoint or touching boundaries.
[[nodiscard]] inline AnnotationBox annotation_intersect_boxes(const AnnotationBox& lhs,
                                                              const AnnotationBox& rhs) noexcept {
  const AnnotationBox overlap{
    std::max(lhs.x1, rhs.x1),
    std::max(lhs.y1, rhs.y1),
    std::min(lhs.x2, rhs.x2),
    std::min(lhs.y2, rhs.y2),
  };
  if (!annotation_box_has_area(overlap)) {
    return {};
  }
  return overlap;
}

/// Clamp both corners to image boundaries and order each axis.
AnnotationBox normalize_annotation_box(AnnotationBox box, std::uint32_t width,
                                       std::uint32_t height);

/// Convert a live or mask region’s origin and extent to integer corners without clipping.
template <typename Coordinate, typename Extent>
[[nodiscard]] constexpr AnnotationBox annotation_box_from_origin_extent(
    const Coordinate x, const Coordinate y, const Extent width, const Extent height) noexcept {
  return AnnotationBox{
    static_cast<int>(x),
    static_cast<int>(y),
    static_cast<int>(x + width),
    static_cast<int>(y + height),
  };
}

/// Return full capture columns or use the view width when unspecified.
std::uint32_t annotation_frame_capture_width(const AnnotationFrame& frame);
/// Return full capture rows or use the view height when unspecified.
std::uint32_t annotation_frame_capture_height(const AnnotationFrame& frame);
/// Bound this view in capture coordinates, clipping to the capture dimensions.
AnnotationBox annotation_frame_view_box(const AnnotationFrame& frame);
/// Clip a capture box to this view and subtract its origin. No overlap yields an empty box.
AnnotationBox annotation_box_to_frame(const AnnotationFrame& frame,
                                      const AnnotationBox& capture_box);
/// Clip a view-local box, add the view origin and bound it to the capture.
AnnotationBox annotation_box_from_frame(const AnnotationFrame& frame,
                                        const AnnotationBox& frame_box);

/// Subtract the view origin while preserving points outside the visible frame.
[[nodiscard]] inline AnnotationPoint annotation_capture_point_to_frame_unclipped(
    const AnnotationFrame& frame, const AnnotationPoint& point) noexcept {
  return AnnotationPoint{
    point.x - static_cast<float>(frame.view_x),
    point.y - static_cast<float>(frame.view_y),
  };
}

/// Add the view offset without restricting the resulting capture coordinates.
[[nodiscard]] inline AnnotationPoint annotation_frame_point_to_capture_unclipped(
    const AnnotationPoint& point, const std::uint32_t view_x, const std::uint32_t view_y) noexcept {
  return AnnotationPoint{
    point.x + static_cast<float>(view_x),
    point.y + static_cast<float>(view_y),
  };
}

/// Copy a crop from packed BGR storage. Throw if the normalized region is empty or extends beyond
/// the view.
AnnotationFrame extract_annotation_frame_region(const AnnotationFrame& frame,
                                                const AnnotationBox& capture_box);
/// Bound nonzero bytes with exclusive upper edges. Return no box for invalid dimensions, size
/// mismatch or empty foreground.
std::optional<AnnotationBox> annotation_bbox_from_mask(const std::vector<std::uint8_t>& mask,
                                                       std::uint32_t width, std::uint32_t height);
/// Expand clipped foreground runs to binary bytes. A dimension mismatch produces an all-zero mask.
std::vector<std::uint8_t> decode_annotation_prediction_mask(const AnnotationEncodedMask& mask,
                                                            std::uint32_t width,
                                                            std::uint32_t height);
/// Expand whitespace-separated runs with a zero-based start and length joined by a colon, skipping
/// malformed tokens.
std::vector<std::uint8_t> decode_annotation_mask_rle(std::string_view encoded_mask,
                                                     std::uint32_t width, std::uint32_t height);
/// Emit maximal nonzero spans in row-major order, joining start and length with a colon and
/// separating spans with spaces.
std::string encode_annotation_mask_rle(const std::vector<std::uint8_t>& mask);
/// Resolve enabled objects in input order, skipping failures and results with neither area nor
/// points.
std::vector<AnnotationResolvedObject> resolve_annotation_objects(
    const AnnotationFrame& frame, const AnnotationCategories& categories,
    const std::vector<AnnotationObject>& objects, bool live_mode);
/// Read and validate the class catalog, returning no classes if categories.json is absent and
/// throwing on malformed metadata.
AnnotationCategories load_annotation_categories(const std::filesystem::path& output_root);
/// Return the existing class index or append a dense ID, throwing for an invalid addition or
/// exhausted catalog.
std::size_t ensure_annotation_category(AnnotationCategories& categories,
                                       const std::string& class_name);
/// Write validated class metadata and split counts under the dataset root.
void write_annotation_categories(const std::filesystem::path& output_root,
                                 const AnnotationCategories& categories);
/// Read scene records and restore capture coordinates, updating supplied categories as classes
/// appear.
std::vector<AnnotationObject> load_annotation_scene_objects(
    const std::filesystem::path& scene_jsonl_path, AnnotationCategories* categories);
/// Load the highest-index matching scene by frame ID and optional source path. No matching manifest
/// entry yields no value.
std::optional<std::vector<AnnotationObject>> load_saved_annotation_scene_for_frame(
    const std::filesystem::path& output_root, const AnnotationFrame& frame,
    AnnotationCategories* categories);
/// Encode caller-owned pixels with the supplied channel count and byte stride. Throw if PNG writing
/// fails.
void write_annotation_png(const std::filesystem::path& path, int width, int height, int channels,
                          const void* pixels, int stride_bytes);
/// Write the scene, crops and manifests for a nonempty root. Invalid resolved indices or write
/// failures can leave partial output.
AnnotationSaveResult save_annotation_scene(const AnnotationSaveConfig& config,
                                           const AnnotationFrame& frame,
                                           AnnotationCategories& categories,
                                           const std::vector<AnnotationObject>& objects,
                                           bool live_mode);
}  // namespace mmltk::backend::imaging::annotation
