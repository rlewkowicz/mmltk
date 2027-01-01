#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "annotation_limits.h"
#include "backend/imaging/annotation_color.h"
#include "backend/imaging/annotation_shape.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <optional>
#include <ranges>
#include <string_view>
#include <string>
#include <span>
#include <type_traits>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "workspace.h"
#include "backend/data/catalog/class_catalog.h"

namespace mmltk::controller::contracts {
/// Maximum bytes in a printable annotation object name.
inline constexpr std::size_t kAnnotationNameCapacity = 96U;
/// Maximum objects admitted in a single scene.
inline constexpr std::size_t kAnnotationObjectCapacity = 4096U;
/// Class count limit shared with the dataset catalog.
inline constexpr std::size_t kAnnotationCategoryCapacity =
    mmltk::backend::data::catalog::kClassCatalogCapacity;
/// Upper bound on encoded mask runs per mask and across a document.
inline constexpr std::size_t kAnnotationMaskRunCapacity = 262144U;
/// Maximum number of mask points or spline knots in one object.
inline constexpr std::size_t kAnnotationGeometryCapacity = 8U;
/// Per-object keypoint limit inherited from the class schema.
inline constexpr std::size_t kAnnotationJointCapacity =
    mmltk::backend::data::catalog::kKeypointsPerClassCapacity;
/// Maximum skeletal connections per annotated object.
inline constexpr std::size_t kAnnotationEdgeCapacity =
    mmltk::backend::data::catalog::kSkeletonEdgeCapacity;
/// Combined skeleton node budget across all scene objects.
inline constexpr std::size_t kAnnotationDocumentJointCapacity = 32768U;
/// Combined skeleton connection budget across all scene objects.
inline constexpr std::size_t kAnnotationDocumentEdgeCapacity = 32768U;
/// Shared byte allowance for schema names and object joint keys.
inline constexpr std::size_t kAnnotationDocumentJointNameBytes = 4U * 1024U * 1024U;
/// Maximum serialized annotation snapshot size in bytes.
inline constexpr std::size_t kAnnotationUiStateByteBudget = 8U * 1024U * 1024U;
/// Require nonempty printable ASCII within the fixed object name capacity.
inline constexpr mmltk::frameworks::reflection::FixedText kAnnotationTextPolicy{
  .capacity = kAnnotationNameCapacity,
  .characters = mmltk::frameworks::reflection::FixedTextCharacterPolicy::PrintableAscii,
};
/// Editing mode used to interpret gestures on the current annotation scene.
enum class AnnotationTool : std::uint8_t {
  /// Pick an existing object or move an editable handle.
  Select,
  /// Draw or replace a rectangular extent.
  Box,
  /// Add pixels to the mask along a brush stroke.
  MaskPaint,
  /// Remove mask pixels under the brush.
  MaskErase,
  /// Fill a mask region at the chosen image point.
  MaskFill,
  /// Place and edit knots defining a curved outline.
  Spline,
  /// Place a single image landmark.
  Point,
  /// Place or edit joints of a keypoint skeleton.
  Skeleton,
  /// Sample image color for a mask selection.
  ColorSample
};
/// Use the imaging layer's geometry categories for stored annotation objects.
using backend::imaging::AnnotationShape;
/// Lifecycle of an annotation pointer gesture.
enum class AnnotationPointerPhase : std::uint8_t {
  /// Start a gesture and establish its target.
  Begin,
  /// Apply an intermediate pointer movement to the active gesture.
  Update,
  /// Finish the gesture and submit the resulting edit.
  End,
  /// Abandon an in-progress gesture.
  Cancel
};
/// Use the imaging layer's rules for coupling spline handles.
using backend::imaging::AnnotationSplineHandleMode;
/// Geometry element addressed by an annotation pointer target.
enum class AnnotationHandleRole : std::uint8_t {
  /// Position of an individual point annotation.
  Point,
  /// Anchor joining adjacent curve segments.
  SplineKnot,
  /// Control point for the curve entering a knot.
  SplineInHandle,
  /// Control point for the curve leaving a knot.
  SplineOutHandle,
  /// Position of one indexed skeleton joint.
  SkeletonNode,
  /// Corner used to adjust a rectangular extent.
  BoxCorner
};
/// Postprocessing operation requested for a segmentation mask.
enum class AnnotationMaskCleanup : std::uint8_t {
  /// Keep the largest connected foreground region.
  LargestComponent,
  /// Fill enclosed background regions inside the mask.
  FillHoles,
  /// Expand foreground pixels using the cleanup neighborhood.
  Dilate,
  /// Shrink foreground pixels using the cleanup neighborhood.
  Erode,
  /// Erode then dilate to remove small foreground features.
  Open,
  /// Dilate then erode to close small gaps.
  Close
};
/// Known persistence effect of the most recent document save.
enum class AnnotationSaveStatus : std::uint8_t {
  /// No save outcome has been recorded.
  Idle,
  /// The write committed and the saved revision matches the document revision.
  Saved,
  /// The write was confirmed unapplied.
  Failed,
  /// The write may have taken effect but commitment could not be established.
  Uncertain
};
/// Discrete editor actions available independently of pointer gestures.
enum class AnnotationSidebarCommand : std::uint8_t {
  /// Request assisted annotation for the current scene.
  Assist,
  /// Remove the selected object.
  Delete,
  /// Append a copy of the selected object and select it.
  Duplicate,
  /// Reverse the latest available document change.
  Undo,
  /// Reapply a previously undone edit.
  Redo,
  /// Activate the box tool for an existing selected rectangle.
  RedrawBox,
  /// Append and select an empty knot on the current spline.
  SplineInsertKnot,
  /// Join the final knot back to the first.
  SplineClose,
  /// Remove the closing connection while retaining all knots.
  SplineReopen,
  /// Erase the selected knot and clear its selection.
  SplineDeleteKnot,
  /// Move to the next skeleton joint, wrapping at the end.
  SkeletonSkip,
  /// Mark the selected joint unannotated.
  SkeletonHide,
  /// Mark the selected joint visible.
  SkeletonShow,
  /// Mark the joint annotated but obscured.
  SkeletonOccluded,
  /// Reset the selected joint to the origin and mark it unannotated.
  SkeletonReseed
};
/// Frame acquisition and navigation requests. Imported still images have no frame provider and
/// reject these actions.
enum class AnnotationSetupAction : std::uint8_t {
  /// Begin acquiring frames from the configured live source.
  StartLive,
  /// End live frame acquisition.
  StopLive,
  /// Load the current source frame again.
  ReloadFrame,
  /// Move back one frame when the source supports navigation.
  PreviousFrame,
  /// Advance to the next available frame.
  NextFrame
};
MMLTK_REFLECT_ENUM(AnnotationTool)
MMLTK_REFLECT_ENUM(AnnotationPointerPhase)
MMLTK_REFLECT_ENUM(AnnotationHandleRole)
MMLTK_REFLECT_ENUM(AnnotationMaskCleanup)
MMLTK_REFLECT_ENUM(AnnotationSaveStatus)
MMLTK_REFLECT_ENUM(AnnotationSidebarCommand)
MMLTK_REFLECT_ENUM(AnnotationSetupAction)

/// Fixed-capacity object name using printable ASCII and zero-filled unused storage.
struct[[= kAnnotationTextPolicy]] AnnotationText final {
  /// Owned bytes of the label followed by zero padding.
  std::array<char, kAnnotationTextPolicy.capacity> bytes{};
  /// Number of active bytes in the label.
  std::uint8_t size = 0U;

  /// Copy a valid label or return an invalid empty value without truncation.
  [[nodiscard]] static AnnotationText From(const std::string_view value) noexcept {
    AnnotationText result{};
    if (!kAnnotationTextPolicy.accepts(value)) {
      return result;
    }
    result.size = static_cast<std::uint8_t>(value.size());
    std::copy_n(value.data(), value.size(), result.bytes.data());
    return result;
  }

  /// Check length, allowed characters and zero padding.
  [[nodiscard]] bool valid() const noexcept {
    return size <= bytes.size() && kAnnotationTextPolicy.accepts({bytes.data(), size}) &&
           std::ranges::all_of(bytes.begin() + size, bytes.end(),
                               [](const char item) { return item == '\0'; });
  }

  /// Borrow the active characters while storage remains unchanged, returning an empty view for
  /// invalid text.
  [[nodiscard]] std::string_view view() const noexcept {
    return valid() ? std::string_view{bytes.data(), size} : std::string_view{};
  }

  /// Order labels by their fixed storage and active length.
  auto operator<=>(const AnnotationText&) const = default;
};

/// Floating-point location in frame coordinates.
struct AnnotationPoint final {
  /// Horizontal position in source pixels.
  float x = 0.0F;
  /// Vertical position in source pixels.
  float y = 0.0F;

  /// Reject infinite or undefined coordinates on either axis.
  [[nodiscard]] bool finite() const noexcept { return std::isfinite(x) && std::isfinite(y); }

  /// Compare horizontal positions before vertical positions.
  auto operator<=>(const AnnotationPoint&) const = default;
};

/// Axis-aligned rectangle described by ordered frame coordinates.
struct AnnotationBox final {
  /// Corner with the lesser horizontal and vertical coordinates.
  AnnotationPoint first{};
  /// Opposite corner with the greater coordinates.
  AnnotationPoint second{};

  /// Require finite ordered endpoints, allowing zero extent.
  [[nodiscard]] bool valid() const noexcept {
    return first.finite() && second.finite() && first.x <= second.x && first.y <= second.y;
  }

  /// Compare the first corner and then the opposite corner.
  auto operator<=>(const AnnotationBox&) const = default;
};

/// Use the imaging layer's color representation for masks and category palettes.
using backend::imaging::AnnotationColor;

/// Sample color and independent channel tolerances for an annotation mask.
struct AnnotationColorRange final {
  /// Reference color around which the range is formed.
  AnnotationColor center{};
  /// Permitted downward deviation from the center color.
  AnnotationColor minus{};
  /// Permitted upward deviation from the center color.
  AnnotationColor plus{};
  /// Whether the range is being populated through color sampling.
  bool sampling = false;

  /// Require valid color values for the center and both tolerances.
  [[nodiscard]] bool valid() const noexcept {
    return center.valid() && minus.valid() && plus.valid();
  }

  /// Compare the center, tolerances and sampling flag.
  auto operator<=>(const AnnotationColorRange&) const = default;
};

/// Optional curve control point associated with a spline knot.
struct AnnotationSplineHandle final {
  /// Control position in source pixel coordinates.
  AnnotationPoint point{};
  /// Whether the curve uses this control point.
  bool enabled = false;

  /// Require finite coordinates even for an inactive handle.
  [[nodiscard]] bool valid() const noexcept { return point.finite(); }

  /// Compare position and participation in curve interpolation.
  auto operator<=>(const AnnotationSplineHandle&) const = default;
};

/// Curve anchor with independent incoming and outgoing controls.
struct AnnotationSplineKnot final {
  /// Anchor location in frame pixels.
  AnnotationPoint point{};
  /// Handle controlling the segment approaching this knot.
  AnnotationSplineHandle in{};
  /// Handle controlling the segment departing this knot.
  AnnotationSplineHandle out{};
  /// Constraint governing how the two handles move together.
  AnnotationSplineHandleMode mode = AnnotationSplineHandleMode::Corner;

  /// Check finite anchor and handle coordinates and a recognized coupling mode.
  [[nodiscard]] bool valid() const noexcept {
    return point.finite() && in.valid() && out.valid() &&
           mmltk::frameworks::reflection::enum_contains(mode);
  }

  /// Compare the anchor, both handles and their coupling rule.
  auto operator<=>(const AnnotationSplineKnot&) const = default;
};

/// Named joint with a frame position and annotation visibility.
struct AnnotationSkeletonNode final {
  /// Nonempty joint name bounded by the class catalog limit and free of embedded nulls.
  MMLTK_MAX_BYTES(mmltk::backend::data::catalog::kKeypointNameCapacity) std::string key;
  /// Joint location in source image pixels.
  AnnotationPoint point{};
  /// Whether the joint is annotated, visible or occluded.
  mmltk::backend::data::catalog::KeypointVisibility visibility =
      mmltk::backend::data::catalog::KeypointVisibility::Visible;

  /// Return true for both visible and occluded annotations.
  [[nodiscard]] bool visible() const noexcept {
    return visibility != mmltk::backend::data::catalog::KeypointVisibility::Unannotated;
  }

  /// Check the key, finite coordinates and recognized visibility state.
  [[nodiscard]] bool valid() const noexcept {
    return !key.empty() && key.size() <= mmltk::backend::data::catalog::kKeypointNameCapacity &&
           key.find('\0') == std::string::npos && point.finite() &&
           mmltk::frameworks::reflection::enum_contains(visibility);
  }

  /// Compare the joint's key, position and visibility.
  auto operator<=>(const AnnotationSkeletonNode&) const = default;
};

/// Connection between two different nodes in an object's skeleton.
struct AnnotationEdge final {
  /// Index of the first node within the object's node list.
  std::uint16_t source = 0U;
  /// Index of the other endpoint within the same node list.
  std::uint16_t target = 0U;
  /// Compare edges by their ordered endpoint indices.
  auto operator<=>(const AnnotationEdge&) const = default;
};

/// Inclusive horizontal span of foreground pixels in one image row.
struct AnnotationMaskRun final {
  /// Zero-based image row containing the span.
  std::uint16_t row = 0U;
  /// Column of the first covered pixel.
  std::uint16_t first = 0U;
  /// Column of the last covered pixel, inclusive.
  std::uint16_t last = 0U;

  /// Check endpoint order, permitting a single-pixel run.
  [[nodiscard]] bool valid() const noexcept { return first <= last; }

  /// Order spans by row, starting column and ending column.
  auto operator<=>(const AnnotationMaskRun&) const = default;
};

/// Run-length mask with cleanup settings and explicit presence.
struct AnnotationMask final {
  /// Bounded collection of horizontal foreground spans.
  MMLTK_MAX_ITEMS(kAnnotationMaskRunCapacity) std::vector<AnnotationMaskRun> runs {};
  /// Pixel radius associated with mask cleanup.
  std::uint16_t cleanup_radius = 0U;
  /// Selected operation for refining the foreground.
  AnnotationMaskCleanup cleanup = AnnotationMaskCleanup::LargestComponent;
  /// Whether the object carries mask data.
  bool present = false;

  /// Check run capacity, cleanup choice and endpoint order. Scene validation checks frame bounds.
  [[nodiscard]] bool valid() const noexcept {
    return runs.size() <= kAnnotationMaskRunCapacity &&
           mmltk::frameworks::reflection::enum_contains(cleanup) &&
           std::ranges::all_of(runs, [](const auto& run) { return run.valid(); });
  }

  /// Compare mask spans, cleanup options and presence.
  auto operator<=>(const AnnotationMask&) const = default;
};

/// One categorized annotation with shape-specific geometry and mask or skeleton data.
struct AnnotationObject final {
  /// Printable label identifying the object.
  AnnotationText name{};
  /// Geometry interpretation used when displaying and editing the object.
  AnnotationShape shape = AnnotationShape::Box;
  /// Bounds of the rectangular annotation or associated mask.
  AnnotationBox box{};
  /// Position for a point-shaped annotation.
  AnnotationPoint point{};
  /// Segmentation coverage represented by horizontal pixel spans.
  AnnotationMask mask{};
  /// Color range supporting inclusion in the mask.
  AnnotationColorRange sup{};
  // CLEANUP-IGNORE: Object geometry and scene catalogs are distinct canonical bounded fields, not parallel mappings.
  /// Color range used to exclude pixels from the mask.
  AnnotationColorRange nosup{};
  /// Bounded set of frame positions associated with mask editing.
  MMLTK_MAX_ITEMS(kAnnotationGeometryCapacity) std::vector<AnnotationPoint> mask_points {};
  /// Curve anchors in traversal order, limited by the geometry budget.
  MMLTK_MAX_ITEMS(kAnnotationGeometryCapacity) std::vector<AnnotationSplineKnot> spline_knots {};
  /// Ordered joints whose keys must match any applicable category schema.
  MMLTK_MAX_ITEMS(kAnnotationJointCapacity) std::vector<AnnotationSkeletonNode> skeleton_nodes {};
  /// Connections referencing distinct entries in the object's joint list.
  MMLTK_MAX_ITEMS(kAnnotationEdgeCapacity) std::vector<AnnotationEdge> skeleton_edges {};
  /// Index into the owning scene's category catalog.
  std::uint16_t category = 0U;
  /// Whether the outline connects its final knot back to its first.
  bool spline_closed = false;
  /// Whether the object is enabled in the scene.
  bool enabled = true;

  /// Check local geometry limits, coordinates and joint connections. Each edge must join two
  /// different in-range nodes.
  [[nodiscard]] bool valid() const noexcept {
    if (mask_points.size() > kAnnotationGeometryCapacity ||
        spline_knots.size() > kAnnotationGeometryCapacity ||
        skeleton_nodes.size() > kAnnotationJointCapacity ||
        skeleton_edges.size() > kAnnotationEdgeCapacity)
      return false;
    if (!name.valid() || !mmltk::frameworks::reflection::enum_contains(shape) || !point.finite() ||
        !mask.valid() || !sup.valid() || !nosup.valid()) {
      return false;
    }
    if (shape == AnnotationShape::Box && !box.valid())
      return false;
    if (!std::ranges::all_of(mask_points, [](const auto& item) { return item.finite(); }) ||
        !std::ranges::all_of(spline_knots, [](const auto& item) { return item.valid(); }) ||
        !std::ranges::all_of(skeleton_nodes, [](const auto& item) { return item.valid(); })) {
      return false;
    }
    return std::ranges::all_of(skeleton_edges, [this](const auto& edge) {
      return edge.source < skeleton_nodes.size() && edge.target < skeleton_nodes.size() &&
             edge.source != edge.target;
    });
  }

  /// For a skeleton with an applicable category schema, require exactly the declared joint names in
  /// order.
  [[nodiscard]] bool schema_matches(
      std::span<const mmltk::backend::data::catalog::ClassKeypointSchema> schemas) const noexcept {
    if (shape != AnnotationShape::Skeleton || category >= schemas.size())
      return true;
    const auto& names = schemas[category].names;
    if (names.size() != skeleton_nodes.size())
      return false;
    for (std::size_t index = 0; index < names.size(); ++index)
      if (names[index] != skeleton_nodes[index].key)
        return false;
    return true;
  }

  /// Compare all object content including inactive geometry and display flags.
  auto operator<=>(const AnnotationObject&) const = default;
};

/// Accumulate scene and prospective journal costs against the same document limits. Discard the
/// budget after a failed addition.
class AnnotationDocumentBudget final {
public:
  /// Charge schema names and encoded bytes, returning false if either limit would be exceeded.
  [[nodiscard]] bool AddSchema(
      const mmltk::backend::data::catalog::ClassKeypointSchema& schema) noexcept;
  /// Charge mask runs, skeleton geometry, joint names and encoded object bytes.
  [[nodiscard]] bool AddObject(const AnnotationObject& object) noexcept;

private:
  /// Measure reflected transport size without copying the scene or payload. Return false on
  /// measurement or budget failure.
  template <class Record>
  bool AddEncoded(const Record& record) noexcept;

  // Reflected transport measurement allocates no second scene or payload.
  // The reserve covers category/palette arrays, resource identity, editor facts
  // and the publication wrapper independently of per-object contents.
  /// Charge a byte count only if it fits the remaining snapshot budget.
  bool Bytes(std::size_t count) noexcept {
    if (count > kAnnotationUiStateByteBudget - bytes_)
      return false;
    bytes_ += count;
    return true;
  }

  /// Running encoded size including a 512 KiB reserve for catalogs, resource, editor and
  /// publication metadata.
  std::size_t bytes_ = 512U * 1024U;

  /// Increase one usage counter only when the requested amount fits its capacity.
  static bool Add(std::size_t count, std::size_t& used, std::size_t capacity) noexcept {
    if (count > capacity - used)
      return false;
    used += count;
    return true;
  }

  /// Skeleton nodes charged across all admitted objects.
  std::size_t joints_ = 0;
  /// Connections charged across the document's skeletons.
  std::size_t edges_ = 0;
  /// Combined bytes of class schema names and object joint keys.
  std::size_t names_ = 0;
  /// Total mask spans charged by objects so far.
  std::size_t runs_ = 0;
};

/// Runtime identity used to retain a gesture's target independently of persisted object contents.
struct AnnotationTargetIdentity final {
  /// Identity of the object holding the interaction.
  std::uint64_t object = 0U;
  /// Identity of the editable subelement within that object.
  std::uint64_t element = 0U;
  /// Compare object identity before subelement identity.
  auto operator<=>(const AnnotationTargetIdentity&) const = default;
};

/// Optional scene object and specific editable geometry under the pointer.
struct AnnotationPointerTarget final {
  /// Object index when the pointer addresses existing content.
  std::optional<std::uint16_t> object{};
  /// Index within the selected geometry, supplied together with the handle role.
  std::optional<std::uint16_t> element{};
  /// Meaning of the element index for the targeted shape.
  std::optional<AnnotationHandleRole> role{};

  /// Require a recognized role paired with an element, and an object for every element.
  [[nodiscard]] bool valid() const noexcept {
    return (!role || mmltk::frameworks::reflection::enum_contains(*role)) &&
           element.has_value() == role.has_value() && (!element || object.has_value());
  }

  /// Compare the object, element and role of two pointer hits.
  auto operator<=>(const AnnotationPointerTarget&) const = default;
};

/// Controller-owned editor selections and assistance status published separately from
/// author-supplied scene content.
struct AnnotationEditorFacts final {
  /// Index of the current object, absent when selection is clear.
  std::optional<std::uint16_t> selected_object{};
  /// Index of the selected class in the scene catalog.
  std::optional<std::uint16_t> selected_category{};
  /// Index of the selected knot within the current spline.
  std::optional<std::uint16_t> selected_spline_segment{};
  /// Joint index targeted by skeleton commands.
  std::optional<std::uint16_t> selected_skeleton_joint{};
  /// Mode governing the next editing gesture.
  AnnotationTool tool = AnnotationTool::Select;
  /// Whether the editor's save control is held.
  bool hold_save = false;
  /// Whether assisted editing is available for this scene.
  bool assist_available = false;
  /// Whether an assistance request is still being processed.
  bool assist_running = false;
  /// Compare selections, editing mode, save hold and assistance status.
  auto operator<=>(const AnnotationEditorFacts&) const = default;
};

/// Canonical scene installed, displayed and persisted as one value. The editor separately owns
/// history and operation identities.
struct AnnotationSceneContent final {
  /// Revisioned workspace resource identifying this annotation document.
  WorkspaceResource document{};
  /// Ordered class labels referenced by object category indices.
  MMLTK_MAX_ITEMS(kAnnotationCategoryCapacity)
  std::vector<mmltk::backend::data::catalog::ClassName> categories{};
  /// Optional category colors. A populated palette must match the catalog length.
  MMLTK_MAX_ITEMS(kAnnotationCategoryCapacity) std::vector<AnnotationColor> palette {};
  /// Bounded collection of editable scene objects.
  MMLTK_MAX_ITEMS(kAnnotationObjectCapacity) std::vector<AnnotationObject> objects {};
  /// Joint definitions by category, covering at most the available classes.
  MMLTK_MAX_ITEMS(kAnnotationCategoryCapacity)
  std::vector<mmltk::backend::data::catalog::ClassKeypointSchema> keypoint_schemas{};
  /// Frame width in pixels, positive when a frame is ready.
  std::uint16_t frame_width = 0U;
  /// Frame height in pixels, positive when a frame is ready.
  std::uint16_t frame_height = 0U;
  /// Position of the displayed frame within the selected source.
  std::uint32_t frame_index = 0U;
  /// Whether dimensions are available for enforcing image bounds.
  bool frame_ready = false;

  /// Check scene references, schemas and budgets. Ready frames permit points on the outer boundary
  /// but require mask runs to stay inside the pixel grid.
  [[nodiscard]] bool valid() const noexcept {
    if (!document.valid() || categories.size() > kAnnotationCategoryCapacity ||
        objects.size() > kAnnotationObjectCapacity ||
        palette.size() > kAnnotationCategoryCapacity ||
        (!palette.empty() && palette.size() != categories.size()) ||
        !std::ranges::all_of(palette, [](const auto& color) { return color.valid(); }))
      return false;
    AnnotationDocumentBudget budget;
    if (keypoint_schemas.size() > categories.size())
      return false;
    try {
      for (const auto& schema : keypoint_schemas) {
        mmltk::backend::data::catalog::validate_keypoint_schema(schema);
        if (!budget.AddSchema(schema))
          return false;
      }
    } catch (...) {
      return false;
    }
    for (const auto& object : objects)
      if (!object.schema_matches(keypoint_schemas) || !budget.AddObject(object))
        return false;
    if (frame_ready && (frame_width == 0U || frame_height == 0U))
      return false;
    const auto point_in_frame = [this](const AnnotationPoint point) {
      return !frame_ready || (point.x >= 0.0F && point.y >= 0.0F && point.x <= frame_width &&
                              point.y <= frame_height);
    };
    if (!std::ranges::all_of(categories, [](const auto& item) { return item.valid(); }) ||
        !std::ranges::all_of(objects, [this, &point_in_frame](const auto& item) {
          return item.valid() && item.category < categories.size() && point_in_frame(item.point) &&
                 point_in_frame(item.box.first) && point_in_frame(item.box.second) &&
                 std::ranges::all_of(
                     item.mask.runs,
                     [this](const auto& run) {
                       return !frame_ready || (run.row < frame_height && run.last < frame_width);
                     }) &&
                 std::ranges::all_of(item.mask_points, point_in_frame) &&
                 std::ranges::all_of(
                     item.spline_knots,
                     [&point_in_frame](const auto& knot) {
                       return point_in_frame(knot.point) && point_in_frame(knot.in.point) &&
                              point_in_frame(knot.out.point);
                     }) &&
                 std::ranges::all_of(
                     item.skeleton_nodes,
                     [&point_in_frame](const auto& node) { return point_in_frame(node.point); });
        })) {
      return false;
    }
    return true;
  }

  /// Compare document identity, catalog, annotations and frame state.
  auto operator<=>(const AnnotationSceneContent&) const = default;
};

// The sole public and persisted Annotation state. ApplicationUiState, the
// reflected schema, UI projection, and persistence all use
// this exact type. Private editor work remains inside AnnotationSystem.
/// Controller's availability decision for a single editing tool.
struct AnnotationToolCapability final {
  /// Editing mode described by this capability.
  AnnotationTool tool = AnnotationTool::Select;
  /// Whether the current scene permits selecting that mode.
  bool available = false;
  /// Compare the editing mode and its availability.
  auto operator<=>(const AnnotationToolCapability&) const = default;
};

/// Shared public and persisted annotation snapshot. Private interaction and history storage stay
/// with the annotation system.
struct AnnotationUiState final {
  /// Document content represented by this snapshot.
  AnnotationSceneContent scene{};
  /// Current selection and interaction facts supplied by the editor.
  AnnotationEditorFacts editor{};
  /// Bounded list of editing modes and their availability.
  MMLTK_MAX_ITEMS(mmltk::frameworks::reflection::enum_entries<AnnotationTool>().size())
  std::vector<AnnotationToolCapability> tool_capabilities{};
  /// Whether a prior edit can be reversed.
  bool can_undo = false;
  /// Whether an undone change can be reapplied.
  bool can_redo = false;
  /// Whether the source permits moving between frames.
  bool source_navigation_available = false;
  /// Persistence result reported for the most recent save attempt.
  AnnotationSaveStatus save_status = AnnotationSaveStatus::Idle;
  /// Identity assigned to the latest save attempt.
  std::uint64_t save_generation = 0U;
  /// Version of the interaction state used by editing inputs.
  std::uint64_t interaction_revision = 0U;
  /// Current content revision, matching the workspace resource revision.
  std::uint64_t document_revision = 0U;
  /// Most recent confirmed saved revision, never greater than the current document revision.
  std::uint64_t saved_revision = 0U;
  /// Version identifying changes in the scene presented to the viewer.
  std::uint64_t scene_revision = 0U;

  /// Recognize an uninstalled document with empty collections, default editor facts and no
  /// lifecycle activity.
  [[nodiscard]] bool empty() const noexcept {
    return tool_capabilities.empty() && !can_undo && !can_redo && !source_navigation_available &&
           !scene.document.valid() && scene.categories.empty() && scene.palette.empty() &&
           scene.keypoint_schemas.empty() && scene.objects.empty() &&
           editor == AnnotationEditorFacts{} && save_status == AnnotationSaveStatus::Idle &&
           save_generation == 0U && interaction_revision == 0U && document_revision == 0U &&
           saved_revision == 0U && scene_revision == 0U;
  }

  /// Accept an empty state or a valid scene with valid tool and save codes, in-range object and
  /// category selections and consistent revisions.
  [[nodiscard]] bool valid() const noexcept {
    if (!scene.document.valid())
      return empty();
    if (!scene.valid() || !mmltk::frameworks::reflection::enum_contains(editor.tool))
      return false;
    if (editor.selected_object && *editor.selected_object >= scene.objects.size())
      return false;
    if (editor.selected_category && *editor.selected_category >= scene.categories.size())
      return false;
    return mmltk::frameworks::reflection::enum_contains(save_status) && document_revision != 0U &&
           saved_revision <= document_revision && scene_revision != 0U &&
           interaction_revision != 0U && scene.document.revision == document_revision;
  }

  // CLEANUP-IGNORE: AnnotationUiState closes its canonical domain declaration before the reflected inventory.
  /// Compare the complete snapshot including lifecycle identities and editor capabilities.
  auto operator<=>(const AnnotationUiState&) const = default;
};
// CLEANUP-IGNORE: These registrations materialize distinct canonical Annotation types; structural projection is already shared.
MMLTK_REFLECT_FIELDS(AnnotationText)
MMLTK_REFLECT_FIELDS(AnnotationPoint)
MMLTK_REFLECT_FIELDS(AnnotationBox)
MMLTK_REFLECT_FIELDS(AnnotationColorRange)
MMLTK_REFLECT_FIELDS(AnnotationSplineHandle)
MMLTK_REFLECT_FIELDS(AnnotationSplineKnot)
MMLTK_REFLECT_FIELDS(AnnotationSkeletonNode)
MMLTK_REFLECT_FIELDS(AnnotationEdge)
MMLTK_REFLECT_FIELDS(AnnotationMaskRun)
MMLTK_REFLECT_FIELDS(AnnotationMask)
MMLTK_REFLECT_FIELDS(AnnotationObject)
MMLTK_REFLECT_FIELDS(AnnotationPointerTarget)
MMLTK_REFLECT_FIELDS(AnnotationTargetIdentity)
MMLTK_REFLECT_FIELDS(AnnotationEditorFacts)
MMLTK_REFLECT_FIELDS(AnnotationSceneContent)
MMLTK_REFLECT_FIELDS(AnnotationToolCapability)
MMLTK_REFLECT_FIELDS(AnnotationUiState)
/// Encode the shared snapshot into bounded persistence storage through one reflected schema. Return
/// false on failure. Keep the reflected persistence schema and its instantiation local to this
/// owner.
[[nodiscard]] bool encode_annotation_persistence(const AnnotationUiState& state,
                                                 std::vector<std::byte>& destination) noexcept;
/// Decode borrowed bytes, normalize supported joint visibility fields and return no state for
/// malformed or invalid documents.
[[nodiscard]] std::optional<AnnotationUiState> decode_annotation_persistence(
    std::span<const std::byte> bytes) noexcept;
}  // namespace mmltk::controller::contracts
