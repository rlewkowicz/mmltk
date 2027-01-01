module;
#include "backend/imaging/annotation_shape.h"
#include "backend/data/catalog/keypoint_schema.h"
#include "manual_mask_mapping.h"
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>
/// Share editable capture-space geometry, class assignments and live frame identity.
export module mmltk.backend.imaging.annotation.semantic_scene;

export namespace mmltk::backend::imaging::annotation {
/// Identify live content by session and sequence.
struct ContentIdentity final {
  /// Distinguish capture sessions that reuse sequence numbers.
  std::uint64_t session_nonce = 0U;
  /// Frame position within the originating session.
  std::uint64_t sequence = 0U;

  /// Accept any identity except the all-zero pair.
  [[nodiscard]] bool valid() const noexcept { return session_nonce != 0U || sequence != 0U; }

  /// Require matching session and sequence values.
  [[nodiscard]] bool operator==(const ContentIdentity&) const noexcept = default;
};

/// Color sample used as a suppression or exemption center.
struct Hsv {
  /// Angular position on the color wheel in degrees.
  float hue_degrees = 180.0F;
  /// Chromatic intensity on a zero-to-one scale.
  float saturation = 0.5F;
  /// Brightness on a zero-to-one scale.
  float value = 0.5F;
  /// Compare all three channels exactly.
  bool operator==(const Hsv&) const = default;
};

/// Independent percentage distances on each side of the sampled color.
struct ColorTolerance {
  /// Backward allowance as a percentage of a full turn.
  float hue_minus_pct = 0.0F;
  /// Forward allowance as a percentage of a full turn.
  float hue_plus_pct = 0.0F;
  /// Percentage points allowed below sampled saturation.
  float saturation_minus_pct = 0.0F;
  /// Percentage points allowed above sampled saturation.
  float saturation_plus_pct = 0.0F;
  /// Percentage points allowed below sampled brightness.
  float value_minus_pct = 0.0F;
  /// Percentage points allowed above sampled brightness.
  float value_plus_pct = 0.0F;
  /// Compare all six directional allowances.
  bool operator==(const ColorTolerance&) const = default;
};

/// Sampled color window with interactive picking state.
struct ColorRange {
  /// Reference color from which thresholds extend.
  Hsv center{};
  /// Positive channel allowances activate matching.
  ColorTolerance tolerance{};
  /// Indicate that the next sample can recenter the range.
  bool sampling = false;
  /// Compare center, tolerances and sampling state.
  bool operator==(const ColorRange&) const = default;
};

/// Integer rectangle using half-open pixel bounds.
struct Box {
  /// First included column after normalization.
  int x1 = 0;
  /// First included row after normalization.
  int y1 = 0;
  /// Column immediately beyond the right edge.
  int x2 = 0;
  /// Row immediately beyond the bottom edge.
  int y2 = 0;
  /// Compare raw corners without normalization.
  bool operator==(const Box&) const = default;
};

/// Locate compact foreground data in capture space.
struct MaskRegion {
  /// First capture column represented by local data.
  std::uint32_t capture_x = 0U;
  /// First capture row represented by local data.
  std::uint32_t capture_y = 0U;
  /// Number of consecutive pixels in each local row.
  std::uint32_t width = 0U;
  /// Number of rows in the patch.
  std::uint32_t height = 0U;
  /// Compare capture origin and both extents.
  bool operator==(const MaskRegion&) const = default;
};

/// Tag corresponding to the active scene geometry alternative.
using ShapeType = AnnotationShape;

/// Subpixel location in an annotation coordinate system.
struct Point {
  /// Horizontal distance from the origin in pixels.
  float x = 0.0F;
  /// Vertical distance from the origin in pixels.
  float y = 0.0F;
  /// Compare coordinates without a tolerance.
  bool operator==(const Point&) const = default;
};

/// Rule coupling controls on opposite sides of an anchor.
using SplineHandleMode = AnnotationSplineHandleMode;

/// Optional cubic control point belonging to a knot.
struct SplineHandle {
  /// Absolute control location used when enabled.
  Point position{};
  /// Use the control position instead of the anchor itself.
  bool enabled = false;
  /// Compare stored coordinates even when disabled.
  bool operator==(const SplineHandle&) const = default;
};

/// Anchor and controls shared by neighboring cubic segments.
struct SplineKnot {
  /// Location through which the curve passes.
  Point position{};
  /// Control approaching the anchor from the preceding segment.
  SplineHandle in_handle{};
  /// Control departing toward the next anchor.
  SplineHandle out_handle{};
  /// Editing rule for paired handle movement.
  SplineHandleMode handle_mode = SplineHandleMode::Corner;
  /// Compare the anchor, both handles and their coupling.
  bool operator==(const SplineKnot&) const = default;
};

/// Editable rectangle in capture coordinates.
struct BoxShape {
  /// Half-open corners defining the selected pixels.
  Box box{};
  /// Compare both corners of the rectangle.
  bool operator==(const BoxShape&) const = default;
};

/// Consecutive foreground span in a flattened mask.
struct MaskRun {
  /// Zero-based pixel position in row-major order.
  std::uint32_t offset = 0U;
  /// Number of foreground pixels starting at the offset.
  std::uint32_t length = 0U;
  /// Require identical first pixel and span length.
  bool operator==(const MaskRun&) const = default;
};

/// Keep original foreground intervals with the mapping needed to sample them.
struct DeferredMask : ManualMaskMapping {
  /// Ordered nonoverlapping intervals in the full source plane.
  std::vector<MaskRun> runs;
  /// Compare projection geometry and all source intervals.
  bool operator==(const DeferredMask&) const = default;
};

/// Retain mask geometry, frame provenance and available pixel representations.
struct MaskShape {
  /// Capture bounds used to seed a rectangular fallback when dense data cannot be reused and no
  /// deferred mapping exists.
  Box box{};
  /// Placement and dimensions of the local mask.
  MaskRegion region{};
  /// Optional dense row-major bytes with nonzero foreground.
  std::vector<std::uint8_t> mask;
  /// Source frame number used for live fallback matching, with zero unrestricted.
  std::uint64_t seed_frame_id = 0U;
  /// Compare seed and frame content identities in live mode when both exist, otherwise fall back to
  /// the frame number.
  std::optional<ContentIdentity> seed_live_frame_id;
  /// Shared immutable runs and transform for deferred projection.
  std::shared_ptr<const DeferredMask> deferred;
  /// Foreground intervals indexed relative to the local region.
  std::vector<MaskRun> runs;

  /// Compare geometry, provenance and content, including deferred data by value.
  bool operator==(const MaskShape& other) const {
    const bool deferred_equal = deferred == nullptr || other.deferred == nullptr
                                    ? deferred == other.deferred
                                    : *deferred == *other.deferred;
    return box == other.box && region == other.region && mask == other.mask &&
           seed_frame_id == other.seed_frame_id && seed_live_frame_id == other.seed_live_frame_id &&
           deferred_equal && runs == other.runs;
  }
};

/// Ordered cubic path with optional interior fill.
struct SplineShape {
  /// Connect the last anchor to the first and seed the interior.
  bool closed = false;
  /// Control points in traversal order.
  std::vector<SplineKnot> knots;
  /// Compare closure and every knot in traversal order.
  bool operator==(const SplineShape&) const = default;
};

/// Single landmark selected in the capture.
struct PointShape {
  /// Position of the annotated landmark in pixels.
  Point point{};
  /// Require matching landmark coordinates.
  bool operator==(const PointShape&) const = default;
};

/// Class landmark with an annotation visibility code.
struct SkeletonNode {
  /// Landmark name associated with the category schema.
  std::string key;
  /// Capture-space location retained with the visibility code.
  Point point{};
  /// Distinguish visible, occluded and unannotated landmarks.
  mmltk::backend::data::catalog::KeypointVisibility visibility =
      mmltk::backend::data::catalog::KeypointVisibility::Visible;

  /// Include every annotated landmark, including occluded ones.
  [[nodiscard]] bool visible() const noexcept {
    return visibility != mmltk::backend::data::catalog::KeypointVisibility::Unannotated;
  }

  /// Compare name, coordinates and visibility.
  bool operator==(const SkeletonNode&) const = default;
};

/// Connection expressed as two positions in the node list.
struct SkeletonEdge {
  /// Index of the starting landmark.
  std::size_t source_index = 0U;
  /// Index of the ending landmark.
  std::size_t target_index = 0U;
  /// Compare ordered endpoints.
  bool operator==(const SkeletonEdge&) const = default;
};

/// Pose geometry coupled to its class landmark definition.
struct SkeletonShape {
  /// Ordered landmarks referenced by connections.
  std::vector<SkeletonNode> nodes;
  /// Node pairs drawn when both endpoints are annotated.
  std::vector<SkeletonEdge> edges;
  /// Class-specific names and topology preserved with the pose.
  mmltk::backend::data::catalog::ClassKeypointSchema schema{};
  /// Compare landmarks, connections and class schema.
  bool operator==(const SkeletonShape&) const = default;
};

/// One editable geometry in scene discriminator order.
using Shape = std::variant<BoxShape, MaskShape, SplineShape, PointShape, SkeletonShape>;

/// Classified scene instance with independent color filters.
struct Object {
  /// Label identifying this instance within the document.
  std::string object_id;
  /// Include this object during resolution.
  bool enabled = true;
  /// Zero-based position in the scene’s category order.
  std::size_t category_index = 0U;
  /// Exclude matching pixels from the candidate mask.
  ColorRange sup{};
  /// Retain matching pixels even when suppression also matches.
  ColorRange nosup{};
  /// Capture-space geometry, initially an empty rectangle.
  Shape shape = BoxShape{};
  /// Compare identity, class, enabled state, filters and geometry.
  bool operator==(const Object&) const = default;
};

/// Versioned snapshot of editable instances and their category vocabulary.
struct Scene {
  /// Generation identifying the source annotation document.
  std::uint64_t document_generation = 0U;
  /// Revision tracking interaction changes within the document.
  std::uint64_t interaction_revision = 0U;
  /// Ordered labels addressed by object category indices.
  std::vector<std::string> category_names;
  /// Instances in document order, including disabled entries.
  std::vector<Object> objects;
  /// Compare both revisions, ordered labels and all objects.
  bool operator==(const Scene&) const = default;
};
}  // namespace mmltk::backend::imaging::annotation
