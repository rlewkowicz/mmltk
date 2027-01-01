#include "controller/presentation/visual/annotation_palette.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include <deque>
#include <cstdlib>
#include <cstdio>
#include <stdexcept>
#include <meta>
#include "detail/annotation_mask.h"
#include "detail/annotation_document.h"
#include "detail/annotation_object_identity.h"
#include "detail/annotation_render_state.h"
#include "annotation_system.h"

namespace mmltk::controller::subsystems::annotation {
namespace {
/// Provides the shared tool and selection state used in journal transitions.
using domain::AnnotationEditorFacts;
/// Supplies the editable scene geometry validated by each reducer.
using domain::AnnotationSceneContent;

/// Caches whether MMLTK_ANNOTATION_DIAGNOSTICS equals the single character 1.
[[nodiscard]] bool annotation_diagnostics_enabled() noexcept {
  static const bool enabled = [] {
    const char* value = std::getenv("MMLTK_ANNOTATION_DIAGNOSTICS");
    return value != nullptr && value[0] == '1' && value[1] == '\0';
  }();
  return enabled;
}

/// Retains at most 32 entries in each history direction.
inline constexpr std::size_t kHistoryCapacity = 32U;
/// Classifies the operation fixed at gesture admission.
enum class AnnotationPointerAction : std::uint8_t {
  /// Selects the hit object or moves it when displacement occurs.
  Select,
  /// Defines box geometry from the original press and release.
  BoxDrag,
  /// Places a point in the current image coordinate system.
  PointPlace,
  /// Accumulates painted or erased support in shared preview rows.
  Brush,
  /// Fills connected background on an existing mask.
  Fill,
  /// Appends a control point to spline geometry.
  SplineKnot,
  /// Places a joint in the selected skeleton.
  SkeletonJoint,
  /// Updates a specific handle captured by the initial press.
  HandleDrag,
  /// Defers color application to the owner of clean image pixels.
  ColorSample
};

/// Keeps the admitted gesture and transient rendering state separate from committed geometry.
struct PointerFacts final {
  /// Prevents a second gesture from beginning before the current one ends.
  bool active = false;
  /// Rejects progress intended for another gesture.
  std::uint64_t interaction_id = 0U;
  /// Records the operation that must remain consistent through release.
  AnnotationPointerAction action = AnnotationPointerAction::Select;
  /// Retains object and element positions resolved at gesture admission.
  domain::AnnotationPointerTarget target{};
  /// Preserves stable identifiers for the original pointer target.
  domain::AnnotationTargetIdentity identity{};
  /// Stores the starting pixel position for displacement and box creation.
  domain::AnnotationPoint origin{};
  /// Tracks the last accepted position used to draw the preview.
  domain::AnnotationPoint latest{};
  /// Rejects repeated or out-of-order samples for this interaction.
  std::uint64_t sequence = 0U;
  /// Marks an active mask stroke with preview rows.
  bool brush = false;
  /// Indicates visible provisional geometry for a drag.
  bool preview = false;
  /// Records the active stroke radius in image pixels.
  std::uint16_t brush_radius = 0U;
  /// Reserves object identity for a gesture creating new geometry.
  std::uint64_t created_identity = 0U;

  /// Reports whether a stroke or geometry preview affects rendering.
  [[nodiscard]] bool HasPreview() const noexcept { return brush || preview; }
};

/// Preserves both editor states and the reversible payload for one document change.
struct JournalEntry final {
  /// Represents a journal transition containing editor facts alone.
  struct Facts final {};

  /// Stores an object insertion, replacement or removal with stable identities.
  struct Object final {
    /// Records the affected position in scene order.
    std::uint16_t index = 0U;
    /// Indicates that replay must find the original object at this index.
    bool before_present = true;
    /// Indicates whether forward application leaves an object at the edited position.
    bool after_present = true;
    /// Preserves original geometry for validation and reversal.
    domain::AnnotationObject before{};
    /// Holds the replacement geometry when the operation keeps or creates an object.
    domain::AnnotationObject after{};
    /// Retains original object and element identifiers for undo.
    AnnotationObjectIdentity before_identity{};
    /// Supplies identities and candidate provenance for the resulting geometry.
    AnnotationObjectIdentity after_identity{};
  };

  /// Records a reversible change at the end of the class list.
  struct Category final {
    /// Identifies the affected position in category order.
    std::uint16_t index = 0U;
    /// Requires the recorded category to exist before forward removal.
    bool before_present = true;
    /// Marks a category present after forward insertion.
    bool after_present = true;
    /// Retains the original class name for restoration.
    mmltk::backend::data::catalog::ClassName before{};
    /// Holds the class name to append during forward replay.
    mmltk::backend::data::catalog::ClassName after{};
  };

  /// Saves the complete ordered object collection for reversible scene clearing.
  struct ClearObjects final {
    /// Retains removed geometry in its original order.
    std::vector<domain::AnnotationObject> objects{};
    /// Restores object references and candidate associations alongside cleared geometry.
    std::vector<AnnotationObjectIdentity> identities{};
  };

  /// Represents a reversible reorder using only two positions.
  struct MoveObject final {
    /// Identifies the object's original zero-based index.
    std::uint16_t from{};
    /// Specifies its final index after rotating intervening entries.
    std::uint16_t to{};

    /// Returns the inverse move by exchanging source and destination.
    [[nodiscard]] MoveObject reversed() const noexcept { return {to, from}; }

    /// Maps any prior object position through the proposed reorder.
    [[nodiscard]] std::size_t index_after(std::size_t index) const noexcept {
      if (index == from)
        return to;
      if (from < index && index <= to)
        return index - 1U;
      if (to <= index && index < from)
        return index + 1U;
      return index;
    }

    /// Rotates the affected range in a compatible object or identity vector.
    template <class T>
    void apply(std::vector<T>& values) const noexcept {
      static_assert(std::is_nothrow_move_constructible_v<T> &&
                    std::is_nothrow_move_assignable_v<T> && std::is_nothrow_swappable_v<T>);
      const auto first = values.begin();
      if (from < to)
        std::rotate(first + from, first + from + 1, first + to + 1);
      else if (to < from)
        std::rotate(first + to, first + from, first + from + 1);
    }
  };

  /// Records frame position and readiness on both sides of a transition.
  struct Frame final {
    /// Requires this frame index for forward application.
    std::uint32_t before_index = 0U;
    /// Selects the frame index installed by replay.
    std::uint32_t after_index = 0U;
    /// Captures image availability before changing frame position.
    bool before_ready = false;
    /// Specifies image readiness after the transition.
    bool after_ready = false;
  };

  /// Preserves editor selection and tool settings before this change.
  AnnotationEditorFacts before{};
  /// Defines editor facts restored on forward application.
  AnnotationEditorFacts after{};
  /// Distinguishes reversible changes to content, ordering, frames and editor facts.
  using Mutation = std::variant<Facts, Object, Category, ClearObjects, MoveObject, Frame>;
  /// Owns the operation-specific payload through undo and redo.
  Mutation mutation{};
};

static_assert(std::is_trivially_copyable_v<JournalEntry::MoveObject> &&
              sizeof(JournalEntry::MoveObject) == 2 * sizeof(std::uint16_t));
// History remains owned by its source until admission and live payload preparation
// succeed. Direction changes references, never the retained entry's payloads.
static_assert(std::is_nothrow_move_constructible_v<JournalEntry> &&
              std::is_nothrow_move_assignable_v<JournalEntry>);

/// Borrows a retained journal entry in the requested direction without moving its payload.
struct JournalView final {
  /// Remains owned by the source history through admission and preparation.
  const JournalEntry& entry;
  /// Interprets stored before and after states in reverse for undo.
  bool reverse = false;
  /// References the editor facts expected at the start of application.
  const AnnotationEditorFacts& before;

  /// Returns the destination editor facts for the chosen direction.
  [[nodiscard]] const AnnotationEditorFacts& after() const {
    return reverse ? entry.before : entry.after;
  }

  /// Reverses object positions only when traversing history backward.
  [[nodiscard]] JournalEntry::MoveObject directed(JournalEntry::MoveObject move) const noexcept {
    return reverse ? move.reversed() : move;
  }

  /// Borrows the source value of a directional payload pair.
  template <class T>
  [[nodiscard]] const T& Before(const T& first, const T& second) const {
    return reverse ? second : first;
  }

  /// Borrows the destination value of a directional payload pair.
  template <class T>
  [[nodiscard]] const T& After(const T& first, const T& second) const {
    return reverse ? first : second;
  }
};

/// Owns the admitted document, ephemeral interactions and bounded history.
struct DocumentState final {
  /// Contains the current scene, editor selections and persistence observations.
  domain::AnnotationUiState ui{};
  /// Aligns stable object and element identities with current scene order.
  std::vector<AnnotationObjectIdentity> identities;
  /// Allocates nonzero identifiers within this document.
  std::uint64_t next_identity = 1U;
  /// Tracks a single active gesture and its provisional geometry.
  PointerFacts pointer{};
  /// Keeps the editable mask object for an unfinished stroke.
  domain::AnnotationObject brush;
  /// Shares touched scanlines with previews before committing the stroke.
  MaskRows brush_rows;
  /// Stores provisional geometry for a newly dragged object.
  domain::AnnotationObject preview;
  /// Reuses temporary runs during brushing and geometric transforms.
  MaskScratch mask_scratch;
  /// Holds recent reversible changes with the newest at the back.
  std::deque<JournalEntry> undo{};
  /// Preserves undone edits until a new content change commits.
  std::deque<JournalEntry> redo{};
  /// Borrows the current refusal explanation for result formatting.
  std::string_view rejection = "The action requires a compatible selected object or handle";
};

/// Records an operation-specific reason and returns the rejection outcome.
[[nodiscard]] DocumentOutcome refused(
    DocumentState& state,
    const std::string_view reason = "The action requires a compatible selected object or handle") {
  state.rejection = reason;
  return DocumentOutcome::Rejected;
}

/// Reports that a bounded editor resource has been exhausted.
[[nodiscard]] DocumentOutcome capacity(const DocumentState&) {
  return DocumentOutcome::Capacity;
}

/// Preserves capacity failures and maps other admission failures to rejection.
[[nodiscard]] DocumentOutcome reject_admission(DocumentState& state, DocumentOutcome outcome) {
  return outcome == DocumentOutcome::Capacity ? capacity(state) : refused(state);
}

/// Changes object selection and clears subordinate knot and joint selections.
void select_object(AnnotationEditorFacts& editor,
                   std::optional<std::uint16_t> object = {}) noexcept {
  editor.selected_object = object;
  editor.selected_spline_segment.reset();
  editor.selected_skeleton_joint.reset();
}

/// Rebuilds nodes and edges from the class schema, preserving joints by name.
void initialize_skeleton(domain::AnnotationObject& object,
                         const backend::data::catalog::ClassKeypointSchema& schema) {
  std::vector<domain::AnnotationSkeletonNode> nodes;
  nodes.reserve(schema.names.size());
  for (const auto& name : schema.names) {
    const auto old =
        std::ranges::find(object.skeleton_nodes, name, &domain::AnnotationSkeletonNode::key);
    nodes.push_back(old == object.skeleton_nodes.end()
                        ? domain::AnnotationSkeletonNode{.key = name,
                                                         .visibility = backend::data::catalog::
                                                             KeypointVisibility::Unannotated}
                        : *old);
  }
  object.skeleton_nodes = std::move(nodes);
  object.skeleton_edges.clear();
  for (const auto& edge : schema.skeleton)
    object.skeleton_edges.push_back({edge.first, edge.second});
}

/// Checks established document identity for previews that leave admitted content unchanged. Scene
/// import and journal admission validate the content before preview.
[[nodiscard]] bool pointer_ready(const DocumentState& state) {
  return state.ui.scene.document.valid();
}

/// Requires an opened document with valid editor and scene state.
[[nodiscard]] bool current(const DocumentState& state) {
  return pointer_ready(state) && state.ui.valid();
}

/// Checks all three document counters for space before a content edit.
[[nodiscard]] bool next_revision_available(const DocumentState& state) {
  return state.ui.document_revision != std::numeric_limits<std::uint64_t>::max() &&
         state.ui.scene_revision != std::numeric_limits<std::uint64_t>::max() &&
         state.ui.interaction_revision != std::numeric_limits<std::uint64_t>::max();
}

/// Accepts finite points including boundary edges on a ready frame.
[[nodiscard]] bool point_in_frame(const AnnotationSceneContent& scene,
                                  const domain::AnnotationPoint point) {
  return point.finite() &&
         (!scene.frame_ready || (point.x >= 0.0F && point.y >= 0.0F &&
                                 point.x <= scene.frame_width && point.y <= scene.frame_height));
}

/// Orders two arbitrary pixel corners into minimum and maximum bounds.
[[nodiscard]] domain::AnnotationBox box_between(const domain::AnnotationPoint first,
                                                const domain::AnnotationPoint second) {
  return {.first = {.x = std::min(first.x, second.x), .y = std::min(first.y, second.y)},
          .second = {.x = std::max(first.x, second.x), .y = std::max(first.y, second.y)}};
}

/// Checks class and schema consistency plus every geometry point against frame bounds.
[[nodiscard]] bool object_valid_for(const domain::AnnotationObject& object,
                                    const std::size_t categories,
                                    const AnnotationSceneContent& scene) {
  if (!object.valid() || !object.schema_matches(scene.keypoint_schemas) ||
      object.category >= categories || !point_in_frame(scene, object.point) ||
      !point_in_frame(scene, object.box.first) || !point_in_frame(scene, object.box.second)) {
    return false;
  }
  return std::ranges::all_of(
             object.mask_points,
             [&scene](const auto& point) { return point_in_frame(scene, point); }) &&
         std::ranges::all_of(object.spline_knots,
                             [&scene](const auto& knot) {
                               return point_in_frame(scene, knot.point) &&
                                      point_in_frame(scene, knot.in.point) &&
                                      point_in_frame(scene, knot.out.point);
                             }) &&
         std::ranges::all_of(object.skeleton_nodes, [&scene](const auto& node) {
           return point_in_frame(scene, node.point);
         });
}

/// Projects the object list after a proposed journal operation without applying it.
struct ObjectAfterView final {
  /// Borrows the unchanged scene as the basis for prospective object reads.
  const AnnotationSceneContent& scene;
  /// Optionally overlays a directed journal operation during admission.
  const JournalView* entry = nullptr;

  /// Computes prospective object count including insertion, removal and clear reversal.
  [[nodiscard]] std::size_t size() const {
    if (const auto* clear =
            entry ? std::get_if<JournalEntry::ClearObjects>(&entry->entry.mutation) : nullptr)
      return entry->reverse ? clear->objects.size() : 0U;
    const auto* mutation =
        entry ? std::get_if<JournalEntry::Object>(&entry->entry.mutation) : nullptr;
    if (!mutation)
      return scene.objects.size();
    if (!entry->Before(mutation->before_present, mutation->after_present) &&
        entry->After(mutation->before_present, mutation->after_present))
      return scene.objects.size() + 1U;
    if (entry->Before(mutation->before_present, mutation->after_present) &&
        !entry->After(mutation->before_present, mutation->after_present))
      return scene.objects.size() - 1U;
    return scene.objects.size();
  }

  /// Resolves an index against proposed geometry or returns null when unavailable.
  [[nodiscard]] const domain::AnnotationObject* at(const std::size_t index) const {
    if (const auto* clear =
            entry ? std::get_if<JournalEntry::ClearObjects>(&entry->entry.mutation) : nullptr)
      return entry->reverse && index < clear->objects.size() ? &clear->objects[index] : nullptr;
    if (const auto* move =
            entry ? std::get_if<JournalEntry::MoveObject>(&entry->entry.mutation) : nullptr) {
      const auto source = entry->directed(*move).reversed().index_after(index);
      return source < scene.objects.size() ? &scene.objects[source] : nullptr;
    }
    const auto* mutation =
        entry ? std::get_if<JournalEntry::Object>(&entry->entry.mutation) : nullptr;
    if (!mutation)
      return index < scene.objects.size() ? &scene.objects[index] : nullptr;
    const std::size_t changed = mutation->index;
    if (entry->Before(mutation->before_present, mutation->after_present) &&
        entry->After(mutation->before_present, mutation->after_present)) {
      if (index >= scene.objects.size())
        return nullptr;
      return index == changed ? &entry->After(mutation->before, mutation->after)
                              : &scene.objects[index];
    }
    if (!entry->Before(mutation->before_present, mutation->after_present) &&
        entry->After(mutation->before_present, mutation->after_present)) {
      if (index >= size())
        return nullptr;
      return index == changed
                 ? &entry->After(mutation->before, mutation->after)
                 : (index < changed ? &scene.objects[index] : &scene.objects[index - 1U]);
    }
    if (entry->Before(mutation->before_present, mutation->after_present) &&
        !entry->After(mutation->before_present, mutation->after_present)) {
      if (index >= size())
        return nullptr;
      return index < changed ? &scene.objects[index] : &scene.objects[index + 1U];
    }
    return nullptr;
  }
};

/// Verifies object, role and element compatibility against a projected list.
[[nodiscard]] bool target_valid_for(const domain::AnnotationPointerTarget& target,
                                    const ObjectAfterView& objects) {
  if (!target.valid() || (target.object && *target.object >= objects.size()) ||
      (target.element && !target.object) || target.element.has_value() != target.role.has_value())
    return false;
  if (!target.element || !target.role)
    return true;
  const auto* object = objects.at(*target.object);
  if (!object)
    return false;
  switch (*target.role) {
    case domain::AnnotationHandleRole::BoxCorner:
      return (object->shape == domain::AnnotationShape::Box ||
              object->shape == domain::AnnotationShape::Mask) &&
             *target.element < 4U;
    case domain::AnnotationHandleRole::Point:
      return object->shape == domain::AnnotationShape::Point && *target.element == 0U;
    case domain::AnnotationHandleRole::SplineKnot:
    case domain::AnnotationHandleRole::SplineInHandle:
    case domain::AnnotationHandleRole::SplineOutHandle:
      return object->shape == domain::AnnotationShape::Spline &&
             *target.element < object->spline_knots.size();
    case domain::AnnotationHandleRole::SkeletonNode:
      return object->shape == domain::AnnotationShape::Skeleton &&
             *target.element < object->skeleton_nodes.size();
  }
  return false;
}

/// Validates prospective selections, schemas and object geometry against document budgets.
[[nodiscard]] DocumentOutcome facts_admission(const AnnotationSceneContent& scene,
                                              const AnnotationEditorFacts& facts,
                                              const JournalView* entry = nullptr) {
  if (!mmltk::frameworks::reflection::enum_contains(facts.tool)) {
    return DocumentOutcome::Rejected;
  }
  ObjectAfterView objects{.scene = scene, .entry = entry};
  if (facts.selected_object && *facts.selected_object >= objects.size())
    return DocumentOutcome::Rejected;
  const auto* category =
      entry ? std::get_if<JournalEntry::Category>(&entry->entry.mutation) : nullptr;
  const std::size_t category_count =
      scene.categories.size() +
      ((category && !entry->Before(category->before_present, category->after_present) &&
        entry->After(category->before_present, category->after_present))
           ? 1U
           : 0U) -
      ((category && entry->Before(category->before_present, category->after_present) &&
        !entry->After(category->before_present, category->after_present))
           ? 1U
           : 0U);
  if (facts.selected_category && *facts.selected_category >= category_count)
    return DocumentOutcome::Rejected;
  if (facts.selected_spline_segment) {
    if (!facts.selected_object)
      return DocumentOutcome::Rejected;
    const auto* object = objects.at(*facts.selected_object);
    if (!object || *facts.selected_spline_segment >= object->spline_knots.size())
      return DocumentOutcome::Rejected;
  }
  if (facts.selected_skeleton_joint) {
    if (!facts.selected_object)
      return DocumentOutcome::Rejected;
    const auto* object = objects.at(*facts.selected_object);
    if (!object || *facts.selected_skeleton_joint >= object->skeleton_nodes.size())
      return DocumentOutcome::Rejected;
  }
  domain::AnnotationDocumentBudget budget;
  for (const auto& schema : scene.keypoint_schemas)
    if (!budget.AddSchema(schema))
      return DocumentOutcome::Capacity;
  for (std::size_t index = 0U; index != objects.size(); ++index) {
    const auto* object = objects.at(index);
    if (!object || !object_valid_for(*object, category_count, scene))
      return DocumentOutcome::Rejected;
    if (!budget.AddObject(*object))
      return DocumentOutcome::Capacity;
  }
  return DocumentOutcome::Applied;
}

/// Requires matching starting facts and validates the proposed document before mutation.
[[nodiscard]] DocumentOutcome entry_admission(const DocumentState& state,
                                              const JournalView& entry) {
  if (entry.before != state.ui.editor || entry.entry.mutation.valueless_by_exception())
    return DocumentOutcome::Rejected;
  const auto& scene = state.ui.scene;
  const bool mutation_valid = std::visit(
      [&scene, &entry, &state](const auto& mutation) {
        /// Chooses precondition checks specific to the proposed journal payload.
        using Mutation = std::remove_cvref_t<decltype(mutation)>;
        if constexpr (std::same_as<Mutation, JournalEntry::Facts>) {
          return true;
        } else if constexpr (std::same_as<Mutation, JournalEntry::Object>) {
          if (entry.Before(mutation.before_present, mutation.after_present) ==
              entry.After(mutation.before_present, mutation.after_present)) {
            if (!entry.Before(mutation.before_present, mutation.after_present) ||
                mutation.index >= scene.objects.size() ||
                scene.objects[mutation.index] != entry.Before(mutation.before, mutation.after))
              return false;
          } else if (entry.Before(mutation.before_present, mutation.after_present)) {
            if (mutation.index >= scene.objects.size() ||
                scene.objects[mutation.index] != entry.Before(mutation.before, mutation.after))
              return false;
          } else if (mutation.index > scene.objects.size()) {
            return false;
          }
          return !entry.After(mutation.before_present, mutation.after_present) ||
                 object_valid_for(entry.After(mutation.before, mutation.after),
                                  scene.categories.size(), scene);
        } else if constexpr (std::same_as<Mutation, JournalEntry::Category>) {
          if (entry.Before(mutation.before_present, mutation.after_present) ==
              entry.After(mutation.before_present, mutation.after_present))
            return false;
          if (entry.Before(mutation.before_present, mutation.after_present)) {
            return !scene.categories.empty() && mutation.index + 1U == scene.categories.size() &&
                   scene.categories[mutation.index] ==
                       entry.Before(mutation.before, mutation.after);
          }
          return mutation.index == scene.categories.size() &&
                 entry.After(mutation.before, mutation.after).valid();
        } else if constexpr (std::same_as<Mutation, JournalEntry::ClearObjects>) {
          return entry.reverse ? scene.objects.empty() : mutation.objects == scene.objects;
        } else if constexpr (std::same_as<Mutation, JournalEntry::MoveObject>) {
          return scene.objects.size() == state.identities.size() &&
                 mutation.from < scene.objects.size() && mutation.to < scene.objects.size();
        } else {
          return entry.Before(mutation.before_index, mutation.after_index) == scene.frame_index &&
                 entry.Before(mutation.before_ready, mutation.after_ready) == scene.frame_ready;
        }
      },
      entry.entry.mutation);
  return mutation_valid ? facts_admission(scene, entry.after(), &entry) : DocumentOutcome::Rejected;
}

/// Reserves vector growth before applying a journal change.
template <class T>
void prepare_append(std::vector<T>& values) {
  static_assert(std::is_nothrow_move_constructible_v<T> && std::is_nothrow_move_assignable_v<T>);
  if (values.size() == values.capacity())
    values.reserve(values.size() + std::max(values.size(), std::size_t{1U}));
}

/// Prepares destination payload and palette while history still owns the original.
[[nodiscard]] JournalEntry prepare_application(DocumentState& state, const JournalView& view,
                                               std::vector<domain::AnnotationColor>& palette) {
  JournalEntry prepared{.after = view.after()};
  std::visit(
      [&](const auto& mutation) {
        /// Selects the resources to stage for this payload type.
        using Mutation = std::remove_cvref_t<decltype(mutation)>;
        auto& payload = prepared.mutation.emplace<Mutation>();
        if constexpr (std::same_as<Mutation, JournalEntry::Object>) {
          payload.index = mutation.index;
          payload.before_present = view.Before(mutation.before_present, mutation.after_present);
          payload.after_present = view.After(mutation.before_present, mutation.after_present);
          if (payload.after_present) {
            payload.after = view.After(mutation.before, mutation.after);
            payload.after_identity = view.After(mutation.before_identity, mutation.after_identity);
            if (!payload.before_present) {
              prepare_append(state.ui.scene.objects);
              prepare_append(state.identities);
            }
          }
        } else if constexpr (std::same_as<Mutation, JournalEntry::Category>) {
          payload.before_present = view.Before(mutation.before_present, mutation.after_present);
          payload.after_present = view.After(mutation.before_present, mutation.after_present);
          payload.after = view.After(mutation.before, mutation.after);
          if (payload.after_present)
            prepare_append(state.ui.scene.categories);
          palette = mmltk::controller::annotation_class_palette(state.ui.scene.categories.size() +
                                                                (payload.after_present ? 1U : 0U) -
                                                                (payload.before_present ? 1U : 0U));
        } else if constexpr (std::same_as<Mutation, JournalEntry::ClearObjects>) {
          if (view.reverse)
            payload = mutation;
        } else if constexpr (std::same_as<Mutation, JournalEntry::MoveObject>) {
          payload = view.directed(mutation);
        } else if constexpr (std::same_as<Mutation, JournalEntry::Frame>) {
          payload.after_index = view.After(mutation.before_index, mutation.after_index);
          payload.after_ready = view.After(mutation.before_ready, mutation.after_ready);
        }
      },
      view.entry.mutation);
  return prepared;
}

/// Installs prepared changes in scene and identity order with corresponding editor facts.
void apply_forward(DocumentState& state, const JournalView& retained, JournalEntry& entry,
                   std::vector<domain::AnnotationColor>& palette) {
  auto& scene = state.ui.scene;
  std::visit(
      [&scene, &state, &palette](auto& mutation) {
        /// Selects insertion, removal, rotation or replacement for the prepared payload.
        using Mutation = std::remove_cvref_t<decltype(mutation)>;
        if constexpr (std::same_as<Mutation, JournalEntry::Object>) {
          if (!mutation.before_present && mutation.after_present) {
            scene.objects.insert(scene.objects.begin() + mutation.index, std::move(mutation.after));
            state.identities.insert(state.identities.begin() + mutation.index,
                                    std::move(mutation.after_identity));
          } else if (mutation.before_present && !mutation.after_present) {
            scene.objects.erase(scene.objects.begin() + mutation.index);
            state.identities.erase(state.identities.begin() + mutation.index);
          } else {
            scene.objects[mutation.index] = std::move(mutation.after);
            state.identities[mutation.index] = std::move(mutation.after_identity);
          }
        } else if constexpr (std::same_as<Mutation, JournalEntry::Category>) {
          if (!mutation.before_present && mutation.after_present)
            scene.categories.push_back(std::move(mutation.after));
          else
            scene.categories.pop_back();
          scene.palette = std::move(palette);
        } else if constexpr (std::same_as<Mutation, JournalEntry::ClearObjects>) {
          scene.objects = std::move(mutation.objects);
          state.identities = std::move(mutation.identities);
        } else if constexpr (std::same_as<Mutation, JournalEntry::MoveObject>) {
          mutation.apply(scene.objects);
          mutation.apply(state.identities);
        } else if constexpr (std::same_as<Mutation, JournalEntry::Frame>) {
          scene.frame_index = mutation.after_index;
          scene.frame_ready = mutation.after_ready;
        }
      },
      entry.mutation);
  state.ui.editor = retained.after();
}

/// Ends the gesture, advances content revisions and resets save status.
void mark_edited(DocumentState& state) {
  state.pointer = {};
  ++state.ui.document_revision;
  ++state.ui.scene_revision;
  ++state.ui.interaction_revision;
  state.ui.scene.document.revision = state.ui.document_revision;
  state.ui.save_status = domain::AnnotationSaveStatus::Idle;
}

/// Checks whether editor facts or the retained mutation would actually change state.
[[nodiscard]] bool entry_changes(const JournalEntry& entry) {
  if (entry.before != entry.after)
    return true;
  return std::visit(
      [](const auto& mutation) {
        /// Selects equality criteria for the specific kind of reversible change.
        using Mutation = std::remove_cvref_t<decltype(mutation)>;
        if constexpr (std::same_as<Mutation, JournalEntry::Facts>) {
          return false;
        } else if constexpr (std::same_as<Mutation, JournalEntry::Object> ||
                             std::same_as<Mutation, JournalEntry::Category>) {
          return mutation.before_present != mutation.after_present ||
                 mutation.before != mutation.after;
        } else if constexpr (std::same_as<Mutation, JournalEntry::ClearObjects>) {
          return !mutation.objects.empty();
        } else if constexpr (std::same_as<Mutation, JournalEntry::MoveObject>) {
          return mutation.from != mutation.to;
        } else {
          return mutation.before_index != mutation.after_index ||
                 mutation.before_ready != mutation.after_ready;
        }
      },
      entry.mutation);
}

/// Counts stable element identifiers needed for spline knots or skeleton nodes.
[[nodiscard]] std::size_t identity_element_count(const domain::AnnotationObject& object) noexcept {
  if (object.shape == domain::AnnotationShape::Spline)
    return object.spline_knots.size();
  if (object.shape == domain::AnnotationShape::Skeleton)
    return object.skeleton_nodes.size();
  return 0U;
}

/// Returns a fresh document identifier and throws before counter exhaustion.
[[nodiscard]] std::uint64_t allocate_identity(DocumentState& state) {
  if (state.next_identity == std::numeric_limits<std::uint64_t>::max())
    throw std::length_error("Annotation runtime identity capacity exhausted");
  return state.next_identity++;
}

/// Allocates element identifiers and reuses a supplied provisional object identity.
[[nodiscard]] AnnotationObjectIdentity make_identity(DocumentState& state,
                                                     const domain::AnnotationObject& object,
                                                     const std::uint64_t created_identity = 0U) {
  AnnotationObjectIdentity identity{.object = created_identity ? created_identity
                                                               : allocate_identity(state)};
  const auto count = identity_element_count(object);
  if (count != 0U)
    identity.elements.reserve(count);
  for (std::size_t index = 0; index < count; ++index)
    identity.elements.push_back(allocate_identity(state));
  return identity;
}

/// Preserves surviving knot identities and remaps skeleton joints by key across class changes.
void identify_mutation(DocumentState& state, JournalEntry& entry) {
  if (auto* object = std::get_if<JournalEntry::Object>(&entry.mutation)) {
    if (object->before_present)
      object->before_identity = state.identities.at(object->index);
    if (!object->after_present)
      return;
    if (!object->before_present) {
      const auto candidate = object->after_identity.candidate;
      object->after_identity = make_identity(state, object->after, object->after_identity.object);
      object->after_identity.candidate = candidate;
      return;
    }
    object->after_identity = object->before_identity;
    auto& elements = object->after_identity.elements;
    if (object->before.shape != object->after.shape)
      elements.clear();
    const auto count = identity_element_count(object->after);
    if (object->before.category != object->after.category &&
        object->before.shape == domain::AnnotationShape::Skeleton &&
        object->after.shape == domain::AnnotationShape::Skeleton &&
        !std::ranges::equal(object->before.skeleton_nodes, object->after.skeleton_nodes, {},
                            &domain::AnnotationSkeletonNode::key,
                            &domain::AnnotationSkeletonNode::key)) {
      std::vector<std::uint64_t> mapped;
      mapped.reserve(count);
      for (const auto& node : object->after.skeleton_nodes) {
        const auto previous = std::ranges::find(object->before.skeleton_nodes, node.key,
                                                &domain::AnnotationSkeletonNode::key);
        mapped.push_back(previous == object->before.skeleton_nodes.end()
                             ? allocate_identity(state)
                             : object->before_identity.elements.at(static_cast<std::size_t>(
                                   previous - object->before.skeleton_nodes.begin())));
      }
      elements = std::move(mapped);
      return;
    }
    if (elements.size() > count) {
      // The sole element-removal operation removes the selected spline
      // knot. Keep the surviving knots' identities even at reused indices.
      if (object->before.shape != domain::AnnotationShape::Spline ||
          elements.size() != count + 1U || !entry.before.selected_spline_segment)
        throw std::logic_error("Annotation element identity mutation is incomplete");
      elements.erase(elements.begin() + *entry.before.selected_spline_segment);
    }
    while (elements.size() < count)
      elements.push_back(allocate_identity(state));
  } else if (auto* clear = std::get_if<JournalEntry::ClearObjects>(&entry.mutation)) {
    clear->identities = state.identities;
  }
}

/// Validates and stages meaningful changes before appending undo history and clearing redo.
[[nodiscard]] DocumentOutcome commit(DocumentState& state, JournalEntry entry) {
  if (!current(state))
    return refused(state);
  if (const auto outcome = entry_admission(state, JournalView{entry, false, entry.before});
      outcome != DocumentOutcome::Applied)
    return reject_admission(state, outcome);
  if (!entry_changes(entry))
    return DocumentOutcome::Applied;
  if (!next_revision_available(state))
    return refused(state);
  identify_mutation(state, entry);
  std::vector<domain::AnnotationColor> palette;
  auto prepared = prepare_application(state, JournalView{entry, false, entry.before}, palette);
  state.undo.push_back(std::move(entry));
  if (state.undo.size() > kHistoryCapacity)
    state.undo.pop_front();
  apply_forward(state, JournalView{state.undo.back(), false, state.ui.editor}, prepared, palette);
  state.redo.clear();
  mark_edited(state);
  return DocumentOutcome::Applied;
}

/// Pairs two editor snapshots with a content-free journal payload.
[[nodiscard]] JournalEntry facts_entry(const AnnotationEditorFacts& before,
                                       const AnnotationEditorFacts& after) {
  return {.before = before, .after = after, .mutation = JournalEntry::Facts{}};
}

/// Validates editor-only updates and advances interaction and scene revisions without journaling.
[[nodiscard]] DocumentOutcome change_editor_facts(
    DocumentState& state, const std::function_ref<void(AnnotationEditorFacts&)> mutate) {
  auto after = state.ui.editor;
  mutate(after);
  if (const auto outcome = facts_admission(state.ui.scene, after);
      outcome != DocumentOutcome::Applied)
    return reject_admission(state, outcome);
  if (after == state.ui.editor)
    return DocumentOutcome::Applied;
  state.pointer = {};
  state.ui.editor = after;
  ++state.ui.interaction_revision;
  ++state.ui.scene_revision;
  return DocumentOutcome::Applied;
}
/// Selects which history supplies the next reversible operation.
enum class JournalDirection : std::uint8_t {
  /// Applies the most recent committed change in reverse.
  Undo,
  /// Reapplies the last successfully undone change.
  Redo,
};

/// Validates and prepares history transfer before relinquishing the source entry.
[[nodiscard]] DocumentOutcome apply_journal(DocumentState& state,
                                            const JournalDirection direction) {
  auto& source = direction == JournalDirection::Undo ? state.undo : state.redo;
  auto& destination = direction == JournalDirection::Undo ? state.redo : state.undo;
  if (!current(state))
    return refused(state);
  if (source.empty())
    return DocumentOutcome::Applied;
  if (destination.size() == kHistoryCapacity)
    destination.pop_front();
  if (!next_revision_available(state))
    return refused(state);
  const JournalView applied{source.back(), direction == JournalDirection::Undo, state.ui.editor};
  if (const auto outcome = entry_admission(state, applied); outcome != DocumentOutcome::Applied)
    return reject_admission(state, outcome);
  std::vector<domain::AnnotationColor> palette;
  auto prepared = prepare_application(state, applied, palette);
  // Allocate the deque node while the source still owns the complete history.
  destination.emplace_back();
  destination.back() = std::move(source.back());
  apply_forward(
      state, JournalView{destination.back(), direction == JournalDirection::Undo, state.ui.editor},
      prepared, palette);
  source.pop_back();
  mark_edited(state);
  return DocumentOutcome::Applied;
}

/// Combines editor states and an owned mutation into one reversible record.
[[nodiscard]] JournalEntry journal_entry(const AnnotationEditorFacts& before,
                                         const AnnotationEditorFacts& after,
                                         JournalEntry::Mutation mutation) {
  return {.before = before, .after = after, .mutation = std::move(mutation)};
}

/// Packages an object transition with optional identity reserved during creation.
[[nodiscard]] JournalEntry object_entry(const AnnotationEditorFacts& before,
                                        const AnnotationEditorFacts& after,
                                        const std::uint16_t index, const bool before_present,
                                        const domain::AnnotationObject& before_object,
                                        const bool after_present,
                                        domain::AnnotationObject after_object,
                                        const std::uint64_t created_identity = 0U) {
  return journal_entry(before, after,
                       JournalEntry::Object{.index = index,
                                            .before_present = before_present,
                                            .after_present = after_present,
                                            .before = before_object,
                                            .after = std::move(after_object),
                                            .after_identity = {.object = created_identity}});
}

/// Mutates a copy and commits the resulting geometry and editor selection together.
template <class Mutate>
[[nodiscard]] DocumentOutcome change_object(DocumentState& state, const std::uint16_t index,
                                            const AnnotationEditorFacts& before,
                                            AnnotationEditorFacts after, Mutate&& mutate) {
  const domain::AnnotationObject& original = state.ui.scene.objects[index];
  domain::AnnotationObject changed = original;
  std::forward<Mutate>(mutate)(changed, after);
  // CLEANUP-IGNORE: Object mutation commit and category journal construction are distinct canonical variant
  // alternatives.
  return commit(state,
                object_entry(before, after, index, true, original, true, std::move(changed)));
}

/// Builds a class-list transition with both presence flags and names.
[[nodiscard]] JournalEntry category_entry(
    const AnnotationEditorFacts& before, const AnnotationEditorFacts& after,
    const std::uint16_t index, const bool before_present,
    const mmltk::backend::data::catalog::ClassName& before_category, const bool after_present,
    const mmltk::backend::data::catalog::ClassName& after_category) {
  return journal_entry(before, after,
                       JournalEntry::Category{.index = index,
                                              .before_present = before_present,
                                              .after_present = after_present,
                                              .before = before_category,
                                              .after = after_category});
}

/// Checks a pointer target against the current unmodified scene.
[[nodiscard]] bool target_valid(const AnnotationSceneContent& scene,
                                const AnnotationEditorFacts& editor,
                                const domain::AnnotationPointerTarget& target) {
  (void)editor;
  return target_valid_for(target, ObjectAfterView{.scene = scene});
}

/// Confirms that the tool permits the requested interaction kind.
[[nodiscard]] bool action_matches_tool(const AnnotationPointerAction action,
                                       const domain::AnnotationTool tool) {
  switch (action) {
    case AnnotationPointerAction::Select:
      return true;
    case AnnotationPointerAction::BoxDrag:
      return tool == domain::AnnotationTool::Box;
    case AnnotationPointerAction::PointPlace:
      return tool == domain::AnnotationTool::Point;
    case AnnotationPointerAction::Brush:
      return tool == domain::AnnotationTool::MaskPaint || tool == domain::AnnotationTool::MaskErase;
    case AnnotationPointerAction::Fill:
      return tool == domain::AnnotationTool::MaskFill;
    case AnnotationPointerAction::SplineKnot:
      return tool == domain::AnnotationTool::Spline;
    case AnnotationPointerAction::SkeletonJoint:
      return tool == domain::AnnotationTool::Skeleton;
    case AnnotationPointerAction::HandleDrag:
      return true;
    case AnnotationPointerAction::ColorSample:
      return tool == domain::AnnotationTool::ColorSample;
  }
  return false;
}

/// Chooses gesture behavior from the current tool and targeted handle.
[[nodiscard]] AnnotationPointerAction pointer_action(
    const domain::AnnotationTool tool, const domain::AnnotationPointerTarget& target) {
  if (target.role == domain::AnnotationHandleRole::SplineInHandle ||
      target.role == domain::AnnotationHandleRole::SplineOutHandle)
    return AnnotationPointerAction::HandleDrag;
  switch (tool) {
    case domain::AnnotationTool::Select:
      return AnnotationPointerAction::Select;
    case domain::AnnotationTool::Box:
      return AnnotationPointerAction::BoxDrag;
    case domain::AnnotationTool::MaskPaint:
    case domain::AnnotationTool::MaskErase:
      return AnnotationPointerAction::Brush;
    case domain::AnnotationTool::MaskFill:
      return AnnotationPointerAction::Fill;
    case domain::AnnotationTool::Spline:
      return AnnotationPointerAction::SplineKnot;
    case domain::AnnotationTool::Point:
      return AnnotationPointerAction::PointPlace;
    case domain::AnnotationTool::Skeleton:
      return AnnotationPointerAction::SkeletonJoint;
    case domain::AnnotationTool::ColorSample:
      return AnnotationPointerAction::ColorSample;
  }
  return AnnotationPointerAction::Select;
}

/// Requires an in-range object selection with the specified geometry kind.
[[nodiscard]] bool selected_shape(const AnnotationSceneContent& scene,
                                  const std::optional<std::uint16_t> selected,
                                  const domain::AnnotationShape shape) {
  return selected && *selected < scene.objects.size() && scene.objects[*selected].shape == shape;
}

/// Checks frame, class, shape and selection constraints for tool or pointer admission.
[[nodiscard]] bool tool_applicable(const AnnotationSceneContent& scene, domain::AnnotationTool tool,
                                   std::optional<std::uint16_t> target,
                                   bool pointer_target) noexcept {
  if (!scene.frame_ready || !mmltk::frameworks::reflection::enum_contains(tool))
    return false;
  if (target && *target >= scene.objects.size())
    return false;
  const auto is_shape = [&](domain::AnnotationShape shape) {
    return target && scene.objects[*target].shape == shape;
  };
  switch (tool) {
    case domain::AnnotationTool::Select:
      return true;
    case domain::AnnotationTool::MaskErase:
    case domain::AnnotationTool::MaskFill:
    case domain::AnnotationTool::ColorSample:
      return is_shape(domain::AnnotationShape::Mask);
    case domain::AnnotationTool::MaskPaint:
      return !scene.categories.empty() &&
             (!pointer_target || !target || is_shape(domain::AnnotationShape::Mask));
    case domain::AnnotationTool::Box:
      return !scene.categories.empty() &&
             (!pointer_target || !target || is_shape(domain::AnnotationShape::Box) ||
              is_shape(domain::AnnotationShape::Mask));
    case domain::AnnotationTool::Point:
      return !scene.categories.empty() &&
             (!pointer_target || !target || is_shape(domain::AnnotationShape::Point));
    case domain::AnnotationTool::Spline:
      return !scene.categories.empty() &&
             (!pointer_target || !target || is_shape(domain::AnnotationShape::Spline));
    case domain::AnnotationTool::Skeleton:
      return !scene.categories.empty() &&
             (!pointer_target || !target || is_shape(domain::AnnotationShape::Skeleton));
  }
  return false;
}

/// Requires matching gesture identity, target, action and a strictly newer sample.
[[nodiscard]] bool continues_pointer(const PointerFacts& active,
                                     const mmltk::controller::AnnotationPointer& request,
                                     const AnnotationPointerAction action) {
  return active.active && active.interaction_id == request.interaction_id &&
         request.sequence > active.sequence && active.action == action &&
         active.target == request.target;
}

/// Enables a spline handle and constrains its counterpart within the frame.
void set_spline_handle(domain::AnnotationSplineKnot& knot, domain::AnnotationHandleRole role,
                       domain::AnnotationPoint point, const AnnotationSceneContent& scene) {
  auto& selected = role == domain::AnnotationHandleRole::SplineInHandle ? knot.in : knot.out;
  auto& opposite = role == domain::AnnotationHandleRole::SplineInHandle ? knot.out : knot.in;
  selected = {.point = point, .enabled = true};
  if (knot.mode == domain::AnnotationSplineHandleMode::Corner)
    return;
  const float dx = knot.point.x - point.x, dy = knot.point.y - point.y;
  const float length = std::hypot(dx, dy);
  if (length == 0)
    return;
  float scale =
      knot.mode == domain::AnnotationSplineHandleMode::Mirrored
          ? 1.0F
          : std::hypot(opposite.point.x - knot.point.x, opposite.point.y - knot.point.y) / length;
  if (dx > 0)
    scale = std::min(scale, (scene.frame_width - knot.point.x) / dx);
  if (dx < 0)
    scale = std::min(scale, -knot.point.x / dx);
  if (dy > 0)
    scale = std::min(scale, (scene.frame_height - knot.point.y) / dy);
  if (dy < 0)
    scale = std::min(scale, -knot.point.y / dy);
  opposite = {.point = {knot.point.x + dx * scale, knot.point.y + dy * scale}, .enabled = true};
}

/// Applies displacement to selected geometry and transforms attached mask support.
void drag_object(domain::AnnotationObject& object, const domain::AnnotationPointerTarget& target,
                 const domain::AnnotationPoint origin, const domain::AnnotationPoint point,
                 const AnnotationSceneContent& scene, MaskScratch& scratch) {
  const auto original_box = object.box;
  if (target.role == domain::AnnotationHandleRole::BoxCorner) {
    const auto corner = *target.element;
    const domain::AnnotationPoint anchor{
      corner == 0 || corner == 3 ? object.box.second.x : object.box.first.x,
      corner < 2 ? object.box.second.y : object.box.first.y};
    const domain::AnnotationPoint corner_point{
      corner == 0 || corner == 3 ? object.box.first.x : object.box.second.x,
      corner < 2 ? object.box.first.y : object.box.second.y};
    object.box = box_between(anchor, {std::clamp(corner_point.x + point.x - origin.x, 0.0F,
                                                 static_cast<float>(scene.frame_width)),
                                      std::clamp(corner_point.y + point.y - origin.y, 0.0F,
                                                 static_cast<float>(scene.frame_height))});
  } else if (target.role == domain::AnnotationHandleRole::Point)
    object.point = point;
  else if (target.role == domain::AnnotationHandleRole::SplineKnot) {
    object.spline_knots[*target.element] =
        annotation_drag_knot(object.spline_knots[*target.element], {target, origin, point}, scene);
  } else if (target.role == domain::AnnotationHandleRole::SplineInHandle ||
             target.role == domain::AnnotationHandleRole::SplineOutHandle)
    set_spline_handle(object.spline_knots[*target.element], *target.role, point, scene);
  else if (target.role == domain::AnnotationHandleRole::SkeletonNode)
    object.skeleton_nodes[*target.element].point = point;
  else if (object.shape == domain::AnnotationShape::Box ||
           object.shape == domain::AnnotationShape::Mask) {
    const float dx = std::clamp(point.x - origin.x, -object.box.first.x,
                                scene.frame_width - object.box.second.x);
    const float dy = std::clamp(point.y - origin.y, -object.box.first.y,
                                scene.frame_height - object.box.second.y);
    object.box.first.x += dx;
    object.box.second.x += dx;
    object.box.first.y += dy;
    object.box.second.y += dy;
  }
  if (object.shape == domain::AnnotationShape::Mask)
    transform_mask(object, original_box, object.box, scratch);
}

/// Stages a provisional box or marks an existing target for deferred drag drawing.
void update_drag_preview(DocumentState& state, const domain::AnnotationPoint point) {
  auto& pointer = state.pointer;
  if (pointer.action == AnnotationPointerAction::BoxDrag && !pointer.target.object &&
      !state.ui.scene.categories.empty() &&
      state.ui.scene.objects.size() < domain::kAnnotationObjectCapacity) {
    auto& object = state.preview;
    const domain::AnnotationObject empty;
    object = empty;
    object.name = domain::AnnotationText::From("box");
    object.shape = domain::AnnotationShape::Box;
    object.category = state.ui.editor.selected_category.value_or(0U);
    object.box = box_between(pointer.origin, point);
    pointer.preview = true;
  } else if ((pointer.action == AnnotationPointerAction::Select ||
              pointer.action == AnnotationPointerAction::HandleDrag) &&
             pointer.target.object) {
    pointer.preview = true;
  }
}
}  // namespace

/// Accepts sequence-one starts and keeps progress provisional until a valid ending.
[[nodiscard]] DocumentOutcome reduce_pointer(DocumentState& state,
                                             const mmltk::controller::AnnotationPointer& request,
                                             const std::uint16_t brush_radius) {
  const auto tool = state.ui.editor.tool;
  const auto action = pointer_action(tool, request.target);
  const auto refuse_pointer = [&](const std::string_view reason =
                                      "Pointer coordinates or target are invalid for this tool") {
    if ((request.phase == domain::AnnotationPointerPhase::End ||
         request.phase == domain::AnnotationPointerPhase::Cancel) &&
        state.pointer.active && state.pointer.interaction_id == request.interaction_id) {
      state.pointer = {};
    }
    return refused(state, reason);
  };
  if (!pointer_ready(state))
    return refused(state, "Open an image before editing");
  if (!request.valid() || !mmltk::frameworks::reflection::enum_contains(request.phase) ||
      !mmltk::frameworks::reflection::enum_contains(tool) || request.interaction_id == 0U ||
      request.sequence == 0U || !point_in_frame(state.ui.scene, request.point) ||
      !target_valid(state.ui.scene, state.ui.editor, request.target) ||
      (!action_matches_tool(action, tool) ||
       !tool_applicable(state.ui.scene, tool, request.target.object, true))) {
    return refuse_pointer();
  }
  const auto before = state.ui.editor;
  auto after = before;
  if (request.phase == domain::AnnotationPointerPhase::Begin) {
    if (request.sequence != 1U || state.pointer.active) {
      return refused(state, "A new gesture requires sequence one and no active gesture");
    }
    state.pointer = {.active = true,
                     .interaction_id = request.interaction_id,
                     .action = action,
                     .target = request.target,
                     .identity = request.identity,
                     .origin = request.point,
                     .latest = request.point,
                     .sequence = request.sequence,
                     .brush_radius = brush_radius};
    if (action == AnnotationPointerAction::Brush) {
      if (!state.ui.scene.frame_ready || state.ui.scene.categories.empty()) {
        state.pointer = {};
        return refused(state);
      }
      if (!request.target.object &&
          state.ui.scene.objects.size() >= domain::kAnnotationObjectCapacity) {
        state.pointer = {};
        return capacity(state);
      }
      auto& brush = state.brush;
      if (request.target.object)
        brush = state.ui.scene.objects[*request.target.object];
      else {
        if (tool == domain::AnnotationTool::MaskErase) {
          state.pointer = {};
          return refused(state);
        }
        const domain::AnnotationObject empty;
        brush = empty;
        brush.name = domain::AnnotationText::From("mask");
        brush.shape = domain::AnnotationShape::Mask;
        brush.category = after.selected_category.value_or(0U);
      }
      if (brush.shape != domain::AnnotationShape::Mask) {
        state.pointer = {};
        return refused(state);
      }
      state.brush_rows.Assign(brush);
      brush.mask.runs.clear();
      state.brush_rows.Stroke(request.point, request.point, brush_radius,
                              state.ui.scene.frame_width, state.ui.scene.frame_height,
                              tool == domain::AnnotationTool::MaskErase, state.mask_scratch);
      state.pointer.brush = true;
    }
    update_drag_preview(state, request.point);
    if (!request.target.object && state.pointer.HasPreview())
      state.pointer.created_identity = allocate_identity(state);
    return DocumentOutcome::Applied;
  }
  if (request.phase == domain::AnnotationPointerPhase::Update) {
    if (!continues_pointer(state.pointer, request, action)) {
      return refuse_pointer(
          "Gesture identity, target or sequence does not match the active gesture");
    }
    const bool changed =
        state.pointer.latest != request.point || state.pointer.brush_radius != brush_radius;
    if (state.pointer.brush && changed)
      state.brush_rows.Stroke(state.pointer.latest, request.point, brush_radius,
                              state.ui.scene.frame_width, state.ui.scene.frame_height,
                              tool == domain::AnnotationTool::MaskErase, state.mask_scratch);
    if (changed)
      update_drag_preview(state, request.point);
    state.pointer.latest = request.point;
    state.pointer.sequence = request.sequence;
    state.pointer.brush_radius = brush_radius;
    return DocumentOutcome::Applied;
  }
  if (request.phase == domain::AnnotationPointerPhase::Cancel) {
    if (!continues_pointer(state.pointer, request, action)) {
      return refuse_pointer(
          "Gesture identity, target or sequence does not match the active gesture");
    }
    state.pointer = {};
    return DocumentOutcome::Applied;
  }
  if (!continues_pointer(state.pointer, request, action)) {
    return refuse_pointer("Gesture identity, target or sequence does not match the active gesture");
  }
  after.tool = tool;
  const auto origin = state.pointer.origin;
  const auto target = state.pointer.target;
  const auto created_identity = state.pointer.created_identity;
  auto* brush = state.pointer.brush ? &state.brush : nullptr;
  if (brush) {
    state.brush_rows.Stroke(state.pointer.latest, request.point, brush_radius,
                            state.ui.scene.frame_width, state.ui.scene.frame_height,
                            tool == domain::AnnotationTool::MaskErase, state.mask_scratch);
    state.brush_rows.Materialize(*brush);
  }
  state.pointer = {};
  const auto& scene = state.ui.scene;
  switch (action) {
    case AnnotationPointerAction::Select:
      if (target.object && request.point != origin) {
        const auto& existing = scene.objects[*target.object];
        auto object = existing;
        drag_object(object, target, origin, request.point, scene, state.mask_scratch);
        after.selected_object = target.object;
        return commit(state,
                      object_entry(before, after, *target.object, true, existing, true, object));
      }
      select_object(after, target.object);
      if (after == before)
        return DocumentOutcome::Applied;
      return change_editor_facts(state, [&after](auto& facts) { facts = after; });
    case AnnotationPointerAction::BoxDrag: {
      if (origin == request.point)
        return DocumentOutcome::Applied;
      if (!target.object) {
        if (scene.categories.empty() || scene.objects.size() >= domain::kAnnotationObjectCapacity)
          return capacity(state);
        domain::AnnotationObject object{};
        object.name = domain::AnnotationText::From("box");
        object.shape = domain::AnnotationShape::Box;
        object.box = box_between(origin, request.point);
        object.category = after.selected_category.value_or(0U);
        select_object(after, static_cast<std::uint16_t>(scene.objects.size()));
        return commit(state,
                      object_entry(before, after, static_cast<std::uint16_t>(scene.objects.size()),
                                   false, {}, true, object, created_identity));
      }
      const auto& existing = scene.objects[*target.object];
      if (existing.shape != domain::AnnotationShape::Box &&
          existing.shape != domain::AnnotationShape::Mask)
        return refuse_pointer();
      auto object = existing;
      object.box = box_between(origin, request.point);
      if (object.shape == domain::AnnotationShape::Mask)
        transform_mask(object, existing.box, object.box, state.mask_scratch);
      select_object(after, target.object);
      return commit(state,
                    object_entry(before, after, *target.object, true, existing, true, object));
    }
    case AnnotationPointerAction::PointPlace:
    case AnnotationPointerAction::Brush:
    case AnnotationPointerAction::Fill:
    case AnnotationPointerAction::SplineKnot:
    case AnnotationPointerAction::SkeletonJoint:
    case AnnotationPointerAction::HandleDrag:
    case AnnotationPointerAction::ColorSample: {
      if (!target.object &&
          (scene.categories.empty() || scene.objects.size() >= domain::kAnnotationObjectCapacity))
        return capacity(state);
      const auto index = target.object.value_or(static_cast<std::uint16_t>(scene.objects.size()));
      const domain::AnnotationObject existing =
          target.object ? scene.objects[index] : domain::AnnotationObject{};
      auto object = existing;
      if (!target.object) {
        object.category = after.selected_category.value_or(0U);
        object.name = domain::AnnotationText::From("annotation");
        switch (action) {
          case AnnotationPointerAction::PointPlace:
            object.shape = domain::AnnotationShape::Point;
            break;
          case AnnotationPointerAction::Brush:
          case AnnotationPointerAction::Fill:
            object.shape = domain::AnnotationShape::Mask;
            break;
          case AnnotationPointerAction::SplineKnot:
            object.shape = domain::AnnotationShape::Spline;
            break;
          case AnnotationPointerAction::SkeletonJoint:
            object.shape = domain::AnnotationShape::Skeleton;
            break;
          default:
            return refuse_pointer();
        }
      }
      switch (action) {
        case AnnotationPointerAction::PointPlace:
          if (object.shape != domain::AnnotationShape::Point)
            return refuse_pointer();
          object.point = request.point;
          break;
        case AnnotationPointerAction::Brush:
          if (object.shape != domain::AnnotationShape::Mask)
            return refuse_pointer();
          if (!brush)
            return refuse_pointer();
          object = *brush;
          break;
        case AnnotationPointerAction::Fill:
          if (object.shape != domain::AnnotationShape::Mask)
            return refuse_pointer();
          fill_mask(object, request.point, scene.frame_width, scene.frame_height);
          break;
        case AnnotationPointerAction::SplineKnot:
          if (object.shape != domain::AnnotationShape::Spline)
            return refuse_pointer();
          if (object.spline_knots.size() >= domain::kAnnotationGeometryCapacity)
            return capacity(state);
          object.spline_knots.push_back({.point = request.point});
          after.selected_spline_segment =
              static_cast<std::uint16_t>(object.spline_knots.size() - 1U);
          break;
        case AnnotationPointerAction::SkeletonJoint:
          if (object.shape != domain::AnnotationShape::Skeleton)
            return refuse_pointer();
          if (object.category < scene.keypoint_schemas.size()) {
            const auto& schema = scene.keypoint_schemas[object.category];
            if (schema.names.empty())
              return refuse_pointer();
            if (object.skeleton_nodes.empty())
              initialize_skeleton(object, schema);
            const auto joint = after.selected_skeleton_joint.value_or(0U);
            if (joint >= object.skeleton_nodes.size())
              return refuse_pointer();
            object.skeleton_nodes[joint].point = request.point;
            object.skeleton_nodes[joint].visibility =
                mmltk::backend::data::catalog::KeypointVisibility::Visible;
            after.selected_skeleton_joint =
                static_cast<std::uint16_t>((joint + 1U) % object.skeleton_nodes.size());
            break;
          }
          if (object.skeleton_nodes.size() >= domain::kAnnotationJointCapacity)
            return capacity(state);
          if (!object.skeleton_nodes.empty())
            object.skeleton_edges.push_back(
                {static_cast<std::uint16_t>(object.skeleton_nodes.size() - 1),
                 static_cast<std::uint16_t>(object.skeleton_nodes.size())});
          object.skeleton_nodes.push_back(
              {.key = "joint " + std::to_string(object.skeleton_nodes.size()),
               .point = request.point});
          after.selected_skeleton_joint =
              static_cast<std::uint16_t>(object.skeleton_nodes.size() - 1U);
          break;
        case AnnotationPointerAction::HandleDrag:
          if (object.shape != domain::AnnotationShape::Spline || !target.element || !target.role)
            return refuse_pointer();
          set_spline_handle(object.spline_knots[*target.element], *target.role, request.point,
                            scene);
          break;
        case AnnotationPointerAction::ColorSample:
          return DocumentOutcome::
              Applied;  // The native clean-image owner applies the sampled color.
          break;
        default:
          return refuse_pointer();
      }
      after.selected_object = index;
      if (object.shape != domain::AnnotationShape::Spline)
        after.selected_spline_segment.reset();
      if (object.shape != domain::AnnotationShape::Skeleton)
        after.selected_skeleton_joint.reset();
      return commit(state, object_entry(before, after, index, target.object.has_value(), existing,
                                        true, object, created_identity));
    }
  }
  return refuse_pointer();
}

/// Selects an applicable editing tool or explains why it is unavailable.
[[nodiscard]] DocumentOutcome reduce_tool(DocumentState& state, const domain::AnnotationTool tool) {
  if (!current(state) ||
      !tool_applicable(state.ui.scene, tool, state.ui.editor.selected_object, false))
    return refused(state, "The selected tool is unavailable for this image and object");
  return change_editor_facts(state, [tool](AnnotationEditorFacts& editor) { editor.tool = tool; });
}

/// Refuses frame-provider commands for an imported image lacking timeline or live access.
[[nodiscard]] DocumentOutcome reduce_setup(DocumentState& state,
                                           const domain::AnnotationSetupAction action) {
  if (!current(state) || !mmltk::frameworks::reflection::enum_contains(action))
    return refused(state);
  return refused(state, "This imported image has no live or timeline frame provider");
}

/// Updates the editor's save hold flag without changing document content.
[[nodiscard]] DocumentOutcome reduce_hold(DocumentState& state, const bool enabled) {
  // CLEANUP-IGNORE: Hold and tool requests mutate distinct editor facts through the shared change_editor_facts owner.
  if (!current(state))
    return refused(state);
  return change_editor_facts(
      state, [enabled](AnnotationEditorFacts& editor) { editor.hold_save = enabled; });
}

/// Selects an existing scene object through editor-only validation.
[[nodiscard]] DocumentOutcome reduce_object(DocumentState& state, const std::uint16_t object) {
  if (!current(state) || object >= state.ui.scene.objects.size())
    return refused(state);
  return change_editor_facts(
      state, [object](AnnotationEditorFacts& editor) { select_object(editor, object); });
}

/// Appends a unique category and selects it within the catalog capacity.
[[nodiscard]] DocumentOutcome reduce_category(DocumentState& state,
                                              const domain::AnnotationText& category) {
  if (!current(state) || !category.valid())
    return refused(state);
  const auto& scene = state.ui.scene;
  if (std::ranges::any_of(scene.categories,
                          [&](const auto& existing) { return existing.value == category.view(); }))
    return refused(state, "Class name is already present");
  if (scene.categories.size() >= domain::kAnnotationCategoryCapacity)
    return capacity(state);
  auto after = state.ui.editor;
  after.selected_category = static_cast<std::uint16_t>(scene.categories.size());
  return commit(state, category_entry(state.ui.editor, after,
                                      static_cast<std::uint16_t>(scene.categories.size()), false,
                                      {}, true, {.value = std::string{category.view()}}));
}

/// Changes class and inclusion, rebuilding skeleton nodes when the new schema applies.
[[nodiscard]] DocumentOutcome reduce_object_facts(DocumentState& state,
                                                  const std::uint16_t category,
                                                  const bool enabled) {
  if (!current(state) || !state.ui.editor.selected_object ||
      category >= state.ui.scene.categories.size())
    return refused(state);
  const auto index = *state.ui.editor.selected_object;
  return change_object(
      state, index, state.ui.editor, state.ui.editor,
      [&state, category, enabled](domain::AnnotationObject& object, AnnotationEditorFacts& editor) {
        if (object.category != category && object.shape == domain::AnnotationShape::Skeleton &&
            category < state.ui.scene.keypoint_schemas.size()) {
          initialize_skeleton(object, state.ui.scene.keypoint_schemas[category]);
          editor.selected_skeleton_joint.reset();
        }
        object.category = category;
        object.enabled = enabled;
      });
}

/// Selects a valid subelement of a compatible active shape.
template <class Elements>
[[nodiscard]] DocumentOutcome select_element(
    DocumentState& state, std::uint16_t index, domain::AnnotationShape shape,
    Elements domain::AnnotationObject::* elements,
    std::optional<std::uint16_t> AnnotationEditorFacts::* selection) {
  const auto& scene = state.ui.scene;
  const auto selected = state.ui.editor.selected_object;
  if (!current(state) || !selected_shape(scene, selected, shape) ||
      index >= (scene.objects[*selected].*elements).size())
    return refused(state);
  return change_editor_facts(
      state, [selection, index](AnnotationEditorFacts& editor) { editor.*selection = index; });
}

/// Journals an in-frame handle position and constraint for the selected spline knot.
[[nodiscard]] DocumentOutcome reduce_handle(DocumentState& state,
                                            const domain::AnnotationHandleRole handle,
                                            const domain::AnnotationSplineHandleMode mode,
                                            const domain::AnnotationPoint point) {
  const auto& scene = state.ui.scene;
  if (!current(state) ||
      !selected_shape(scene, state.ui.editor.selected_object, domain::AnnotationShape::Spline) ||
      !state.ui.editor.selected_spline_segment || !point_in_frame(scene, point) ||
      (handle != domain::AnnotationHandleRole::SplineInHandle &&
       handle != domain::AnnotationHandleRole::SplineOutHandle) ||
      !mmltk::frameworks::reflection::enum_contains(mode))
    return refused(state);
  const auto index = *state.ui.editor.selected_object;
  return change_object(state, index, state.ui.editor, state.ui.editor,
                       [handle, mode, point, &state, &scene](domain::AnnotationObject& object,
                                                             AnnotationEditorFacts&) {
                         auto& knot = object.spline_knots[*state.ui.editor.selected_spline_segment];
                         knot.mode = mode;
                         set_spline_handle(knot, handle, point, scene);
                       });
}

/// Applies validated cleanup to the selected mask with a bounded pixel radius.
[[nodiscard]] DocumentOutcome reduce_mask_cleanup(DocumentState& state,
                                                  const domain::AnnotationMaskCleanup operation,
                                                  const std::uint16_t cleanup_radius) {
  const auto& scene = state.ui.scene;
  if (!current(state) ||
      !selected_shape(scene, state.ui.editor.selected_object, domain::AnnotationShape::Mask) ||
      cleanup_radius < domain::kMinAnnotationMaskCleanupRadius ||
      cleanup_radius > domain::kMaxAnnotationMaskCleanupRadius ||
      !mmltk::frameworks::reflection::enum_contains(operation))
    return refused(state);
  const auto index = *state.ui.editor.selected_object;
  return change_object(state, index, state.ui.editor, state.ui.editor,
                       [operation, cleanup_radius, &scene](domain::AnnotationObject& object,
                                                           AnnotationEditorFacts&) {
                         cleanup_mask(object, operation, cleanup_radius, scene.frame_width,
                                      scene.frame_height);
                       });
}

/// Updates both support ranges only when valid for an existing mask.
[[nodiscard]] DocumentOutcome reduce_mask_colors(DocumentState& state,
                                                 const domain::AnnotationColorRange& sup,
                                                 const domain::AnnotationColorRange& nosup) {
  if (!current(state) ||
      !selected_shape(state.ui.scene, state.ui.editor.selected_object,
                      domain::AnnotationShape::Mask) ||
      // CLEANUP-IGNORE: Mask-color validation and object-category validation guard different domain invariants.
      !sup.valid() || !nosup.valid())
    return refused(state);
  const auto index = *state.ui.editor.selected_object;
  return change_object(state, index, state.ui.editor, state.ui.editor,
                       [&sup, &nosup](domain::AnnotationObject& object, AnnotationEditorFacts&) {
                         object.sup = sup;
                         object.nosup = nosup;
                       });
}

/// Clears all objects reversibly and leaves an already empty scene unchanged.
[[nodiscard]] DocumentOutcome reduce_scene(DocumentState& state) {
  if (!current(state) || !next_revision_available(state)) {
    return refused(state);
  }
  if (state.ui.scene.objects.empty())
    return DocumentOutcome::Applied;
  auto after = state.ui.editor;
  select_object(after);
  return commit(state,
                journal_entry(state.ui.editor, after,
                              JournalEntry::ClearObjects{.objects = state.ui.scene.objects}));
}

/// Replaces validated scene state with fresh identities, revisions and empty history.
[[nodiscard]] DocumentOutcome reduce_open(DocumentState& state,
                                          domain::AnnotationSceneContent content) {
  if (state.ui.document_revision == std::numeric_limits<std::uint64_t>::max() || !content.valid())
    return DocumentOutcome::Rejected;
  DocumentState replacement{};
  const std::uint64_t revision = state.ui.document_revision + 1U;
  replacement.ui.scene = std::move(content);
  replacement.identities.reserve(domain::kAnnotationObjectCapacity);
  for (const auto& object : replacement.ui.scene.objects)
    replacement.identities.push_back(make_identity(replacement, object));
  replacement.ui.document_revision = revision;
  replacement.ui.scene_revision = revision;
  replacement.ui.interaction_revision = revision;
  replacement.ui.scene.document.revision = revision;
  if (!replacement.ui.scene.categories.empty())
    replacement.ui.editor.selected_category = 0U;
  state = std::move(replacement);
  return DocumentOutcome::Applied;
}

/// Applies the newest undo entry or succeeds unchanged if none remain.
[[nodiscard]] DocumentOutcome reduce_undo(DocumentState& state);
/// Restores the latest undone change when redo history is available.
[[nodiscard]] DocumentOutcome reduce_redo(DocumentState& state);

/// Dispatches selection-specific object, spline, joint and history operations.
[[nodiscard]] DocumentOutcome reduce_sidebar(DocumentState& state,
                                             const domain::AnnotationSidebarCommand command) {
  if (!current(state) || !mmltk::frameworks::reflection::enum_contains(command))
    return refused(state);
  if (command == domain::AnnotationSidebarCommand::Undo)
    return reduce_undo(state);
  if (command == domain::AnnotationSidebarCommand::Redo)
    return reduce_redo(state);
  const auto& scene = state.ui.scene;
  const auto before = state.ui.editor;
  auto after = before;
  switch (command) {
    case domain::AnnotationSidebarCommand::Assist:
      if (!after.assist_available)
        return refused(state);
      after.assist_running = true;
      return commit(state, facts_entry(before, after));
    case domain::AnnotationSidebarCommand::Delete: {
      if (!before.selected_object)
        return refused(state);
      const auto index = *before.selected_object;
      const auto object = scene.objects[index];
      select_object(after);
      return commit(state, object_entry(before, after, index, true, object, false, {}));
    }
    case domain::AnnotationSidebarCommand::Duplicate: {
      if (!before.selected_object)
        return refused(state);
      if (scene.objects.size() >= domain::kAnnotationObjectCapacity)
        return capacity(state);
      const auto object = scene.objects[*before.selected_object];
      select_object(after, static_cast<std::uint16_t>(scene.objects.size()));
      auto entry = object_entry(before, after, static_cast<std::uint16_t>(scene.objects.size()),
                                false, {}, true, object);
      std::get<JournalEntry::Object>(entry.mutation).after_identity.candidate =
          state.identities[*before.selected_object].candidate;
      return commit(state, std::move(entry));
    }
    case domain::AnnotationSidebarCommand::RedrawBox:
      if (!selected_shape(scene, before.selected_object, domain::AnnotationShape::Box) ||
          before.tool == domain::AnnotationTool::Box)
        return refused(state);
      after.tool = domain::AnnotationTool::Box;
      return commit(state, facts_entry(before, after));
    case domain::AnnotationSidebarCommand::SplineInsertKnot: {
      if (!selected_shape(scene, before.selected_object, domain::AnnotationShape::Spline))
        return refused(state);
      const auto index = *before.selected_object;
      const auto object = scene.objects[index];
      if (object.spline_knots.size() >= domain::kAnnotationGeometryCapacity)
        return capacity(state);
      return change_object(
          state, index, before, after,
          [](domain::AnnotationObject& changed, AnnotationEditorFacts& changed_facts) {
            changed.spline_knots.push_back({});
            changed_facts.selected_spline_segment =
                static_cast<std::uint16_t>(changed.spline_knots.size() - 1U);
          });
    }
    case domain::AnnotationSidebarCommand::SplineClose:
    case domain::AnnotationSidebarCommand::SplineReopen: {
      if (!selected_shape(scene, before.selected_object, domain::AnnotationShape::Spline))
        return refused(state);
      const auto index = *before.selected_object;
      return change_object(state, index, before, after,
                           [command](domain::AnnotationObject& changed, AnnotationEditorFacts&) {
                             changed.spline_closed =
                                 command == domain::AnnotationSidebarCommand::SplineClose;
                           });
    }
    case domain::AnnotationSidebarCommand::SplineDeleteKnot: {
      if (!selected_shape(scene, before.selected_object, domain::AnnotationShape::Spline) ||
          !before.selected_spline_segment)
        return refused(state);
      const auto index = *before.selected_object;
      return change_object(
          state, index, before, after,
          [&before](domain::AnnotationObject& changed, AnnotationEditorFacts& changed_facts) {
            changed.spline_knots.erase(changed.spline_knots.begin() +
                                       *before.selected_spline_segment);
            changed_facts.selected_spline_segment.reset();
          });
    }
    case domain::AnnotationSidebarCommand::SkeletonSkip: {
      if (!selected_shape(scene, before.selected_object, domain::AnnotationShape::Skeleton))
        return refused(state);
      const auto size = scene.objects[*before.selected_object].skeleton_nodes.size();
      if (size == 0U)
        return refused(state);
      after.selected_skeleton_joint = static_cast<std::uint16_t>(
          (before.selected_skeleton_joint.value_or(static_cast<std::uint16_t>(size - 1U)) + 1U) %
          size);
      return commit(state, facts_entry(before, after));
    }
    case domain::AnnotationSidebarCommand::SkeletonReseed: {
      if (!selected_shape(scene, before.selected_object, domain::AnnotationShape::Skeleton) ||
          !before.selected_skeleton_joint) {
        return refused(state);
      }
      const auto index = *before.selected_object;
      return change_object(state, index, before, after,
                           [&before](domain::AnnotationObject& changed, AnnotationEditorFacts&) {
                             auto& joint = changed.skeleton_nodes[*before.selected_skeleton_joint];
                             joint.point = {};
                             joint.visibility =
                                 mmltk::backend::data::catalog::KeypointVisibility::Unannotated;
                           });
    }
    case domain::AnnotationSidebarCommand::SkeletonHide:
    case domain::AnnotationSidebarCommand::SkeletonShow:
    case domain::AnnotationSidebarCommand::SkeletonOccluded: {
      if (!selected_shape(scene, before.selected_object, domain::AnnotationShape::Skeleton) ||
          !before.selected_skeleton_joint)
        return refused(state);
      const auto index = *before.selected_object;
      return change_object(
          state, index, before, after,
          [&before, command](domain::AnnotationObject& changed, AnnotationEditorFacts&) {
            changed.skeleton_nodes[*before.selected_skeleton_joint].visibility =
                command == domain::AnnotationSidebarCommand::SkeletonShow
                    ? mmltk::backend::data::catalog::KeypointVisibility::Visible
                : command == domain::AnnotationSidebarCommand::SkeletonOccluded
                    ? mmltk::backend::data::catalog::KeypointVisibility::Occluded
                    : mmltk::backend::data::catalog::KeypointVisibility::Unannotated;
          });
    }
    case domain::AnnotationSidebarCommand::Undo:
    case domain::AnnotationSidebarCommand::Redo:
      break;
  }
  return refused(state);
}

[[nodiscard]] DocumentOutcome reduce_undo(DocumentState& state) {
  return apply_journal(state, JournalDirection::Undo);
}

[[nodiscard]] DocumentOutcome reduce_redo(DocumentState& state) {
  return apply_journal(state, JournalDirection::Redo);
}

/// Reduces document commands and manages immutable render snapshots for readers.
class AnnotationDocument::Impl final {
  friend class AnnotationDocument;

public:
  /// Checks catalog and origin alignment and invalidates render caches on successful replacement.
  [[nodiscard]] DocumentResult Open(
      domain::AnnotationSceneContent content,
      std::span<const backend::media::live::LiveCandidateOrigin> origins) {
    if (!origins.empty() && origins.size() != content.objects.size())
      return Result(DocumentOutcome::Rejected, "source associations");
    if (!content.valid())
      return Result(DocumentOutcome::Rejected, "open");
    try {
      const mmltk::backend::data::catalog::ClassCatalog catalog(
          mmltk::backend::data::catalog::OrderedClassCatalog{content.categories});
    } catch (...) {
      return Result(DocumentOutcome::Rejected, "open");
    }
    for (auto& object : content.objects)
      if (origins.empty() && object.shape == domain::AnnotationShape::Mask)
        normalize_mask(object);
    if (content.palette.empty())
      content.palette = mmltk::controller::annotation_class_palette(content.categories.size());
    const auto outcome = reduce_open(state_, std::move(content));
    if (outcome == DocumentOutcome::Applied) {
      for (std::size_t i = 0; i < origins.size(); ++i)
        state_.identities[i].candidate = origins[i];
      capabilities_revision_ = 0U;
      // Open restarts scene revisions from the document revision, so a
      // replacement source may reuse the prior scene revision.
      render_scene_.reset();
    }
    return Result(outcome, "open");
  }

  /// Reduces a pointer observation and clears the gesture on capacity failure.
  [[nodiscard]] DocumentResult Pointer(const mmltk::controller::AnnotationPointer& pointer) {
    const auto scene_revision = state_.ui.scene_revision;
    const auto before = state_.pointer;
    const auto changed = [&] {
      const auto& after = state_.pointer;
      const bool was_preview = before.HasPreview();
      const bool is_preview = after.HasPreview();
      return scene_revision != state_.ui.scene_revision || was_preview != is_preview ||
             (is_preview &&
              (before.latest != after.latest || before.brush_radius != after.brush_radius ||
               before.interaction_id != after.interaction_id));
    };
    if (diagnostics_enabled_) {
      std::fprintf(stderr,
                   "{\"event\":\"annotation.pointer\",\"interaction_id\":%llu,\"sequence\":%llu,"
                   "\"phase\":%u,\"target\":%d,\"x\":%."
                   "3f,\"y\":%.3f,\"radius\":%u}\n",
                   static_cast<unsigned long long>(pointer.interaction_id),
                   static_cast<unsigned long long>(pointer.sequence),
                   static_cast<unsigned>(pointer.phase),
                   pointer.target.object ? static_cast<int>(*pointer.target.object) : -1,
                   pointer.point.x, pointer.point.y, static_cast<unsigned>(pointer.brush_radius));
    }
    try {
      auto result = Result(reduce_pointer(state_, pointer, pointer.brush_radius), "pointer");
      result.render_changed = changed();
      return result;
    } catch (const std::length_error& error) {
      state_.pointer = {};
      return {
        .outcome = DocumentOutcome::Capacity, .detail = error.what(), .render_changed = changed()};
    }
  }

  /// Checks whether the active pointer contributes a provisional drawing.
  [[nodiscard]] bool HasPreview() const noexcept { return state_.pointer.HasPreview(); }

  /// Drops pointer state and returns whether rendering must remove a preview.
  bool PeerClosed() noexcept {
    const bool changed = HasPreview();
    state_.pointer = {};
    return changed;
  }

  /// Ends current gestures before dispatching a typed edit on a valid document.
  [[nodiscard]] DocumentResult Edit(const mmltk::controller::AnnotationEdit& edit) {
    if (!current(state_))
      return {.outcome = DocumentOutcome::Rejected,
              .detail = "Annotation document state is invalid"};
    const auto scene_revision = state_.ui.scene_revision;
    const bool preview = PeerClosed();
    std::string_view operation;
    const auto result = std::visit(
        [this, &operation](const auto& value) -> DocumentOutcome {
          /// Identifies the active edit alternative for reduction and diagnostic naming.
          using Edit = std::remove_cvref_t<decltype(value)>;
          operation = std::meta::identifier_of(^^Edit);
          if constexpr (std::same_as<Edit, mmltk::controller::AnnotationToolEdit>)
            return reduce_tool(state_, value.tool);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationSetupEdit>)
            return reduce_setup(state_, value.action);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationHoldEdit>)
            return reduce_hold(state_, value.enabled);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationSidebarEdit>)
            return reduce_sidebar(state_, value.command);
          // CLEANUP-IGNORE: Every typed edit variant retains an explicit exhaustive reducer arm and domain
          // payload.
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationObjectEdit>)
            return reduce_object(state_, value.object);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationCategoryEdit>)
            return reduce_category(state_, value.category);
          else if constexpr (std::same_as<Edit, AnnotationMoveObjectEdit>) {
            const auto found = std::ranges::find(state_.identities, value.object,
                                                 &AnnotationObjectIdentity::object);
            if (found == state_.identities.end() || value.destination >= state_.identities.size())
              return refused(state_);
            const JournalEntry::MoveObject move{
              static_cast<std::uint16_t>(found - state_.identities.begin()), value.destination};
            auto after = state_.ui.editor;
            if (after.selected_object)
              after.selected_object =
                  static_cast<std::uint16_t>(move.index_after(*after.selected_object));
            return commit(state_, journal_entry(state_.ui.editor, after, move));
          } else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationClassEdit>) {
            if (value.category >= state_.ui.scene.categories.size())
              return refused(state_);
            return change_editor_facts(
                state_, [&value](auto& editor) { editor.selected_category = value.category; });
          } else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationSelectedObjectEdit>)
            return reduce_object_facts(state_, value.category, value.enabled);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationSplineEdit>)
            return select_element(state_, value.segment, domain::AnnotationShape::Spline,
                                  &domain::AnnotationObject::spline_knots,
                                  &AnnotationEditorFacts::selected_spline_segment);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationSplineHandleEdit>)
            return reduce_handle(state_, value.handle, value.mode, value.point);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationSkeletonEdit>)
            return select_element(state_, value.joint, domain::AnnotationShape::Skeleton,
                                  &domain::AnnotationObject::skeleton_nodes,
                                  &AnnotationEditorFacts::selected_skeleton_joint);
          else if constexpr (std::same_as<Edit,
                                          mmltk::controller::AnnotationSkeletonConnectionEdit>) {
            const auto& before = state_.ui.editor;
            const auto& scene = state_.ui.scene;
            if (!current(state_) ||
                !selected_shape(scene, before.selected_object, domain::AnnotationShape::Skeleton))
              return refused(state_);
            const auto& object = scene.objects[*before.selected_object];
            if (value.first == value.second || value.first >= object.skeleton_nodes.size() ||
                value.second >= object.skeleton_nodes.size())
              return refused(state_);
            const auto matches = [&](const domain::AnnotationEdge& edge) {
              return (edge.source == value.first && edge.target == value.second) ||
                     (edge.source == value.second && edge.target == value.first);
            };
            const auto found = std::ranges::find_if(object.skeleton_edges, matches);
            if ((found != object.skeleton_edges.end()) == value.connected)
              return DocumentOutcome::Applied;
            if (value.connected && object.skeleton_edges.size() == domain::kAnnotationEdgeCapacity)
              return capacity(state_);
            return change_object(state_, *before.selected_object, before, before,
                                 [&](domain::AnnotationObject& changed, AnnotationEditorFacts&) {
                                   if (value.connected)
                                     changed.skeleton_edges.push_back({value.first, value.second});
                                   else
                                     std::erase_if(changed.skeleton_edges, matches);
                                 });
          } else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationMaskCleanupEdit>)
            return reduce_mask_cleanup(state_, value.operation, value.radius);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationMaskColorsEdit>)
            return reduce_mask_colors(state_, value.sup, value.nosup);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationSceneEdit>)
            return reduce_scene(state_);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationUndoEdit>)
            return reduce_undo(state_);
          else if constexpr (std::same_as<Edit, mmltk::controller::AnnotationRedoEdit>)
            return reduce_redo(state_);
          else
            static_assert(std::same_as<Edit, void>, "Unhandled AnnotationEdit alternative");
        },
        edit.value);
    auto reduced = Result(result, operation);
    reduced.render_changed = preview || scene_revision != state_.ui.scene_revision;
    return reduced;
  }

  /// Consumes a save generation before I/O and advances the saved revision only on confirmed
  /// durability.
  [[nodiscard]] DocumentResult Save(const std::string_view destination) {
    if (!current(state_))
      return {.outcome = DocumentOutcome::Rejected,
              .detail = "Annotation document state is invalid"};
    if (next_save_generation_ == std::numeric_limits<std::uint64_t>::max())
      return {.outcome = DocumentOutcome::Capacity, .detail = "Annotation save identity exhausted"};
    state_.ui.save_generation = next_save_generation_++;
    const auto effect = save_annotation_document(state_.ui, destination, state_.ui.save_generation);
    if (effect == DocumentSaveEffect::NotApplied) {
      state_.ui.save_status = domain::AnnotationSaveStatus::Failed;
      return {.outcome = DocumentOutcome::Rejected, .detail = "Annotation document save failed"};
    }
    state_.ui.save_status = effect == DocumentSaveEffect::Committed
                                ? domain::AnnotationSaveStatus::Saved
                                : domain::AnnotationSaveStatus::Uncertain;
    if (effect == DocumentSaveEffect::Committed)
      state_.ui.saved_revision = state_.ui.document_revision;
    return {.outcome = DocumentOutcome::Applied, .detail = {}};
  }

  /// Returns the current editor observation by reference.
  [[nodiscard]] const domain::AnnotationUiState& ui() const noexcept { return state_.ui; }

  /// Resolves presses by tool and tests selected handles within six image pixels.
  [[nodiscard]] domain::AnnotationPointerTarget HitTarget(
      domain::AnnotationPoint point) const noexcept {
    /// Distinguishes creation and selection behavior during native hit testing.
    using Tool = domain::AnnotationTool;
    /// Determines the geometry eligible for the active pointer tool.
    using Shape = domain::AnnotationShape;
    /// Identifies the particular handle or joint hit by the press.
    using Role = domain::AnnotationHandleRole;
    const auto& scene = state_.ui.scene;
    const auto selected = state_.ui.editor.selected_object;
    const auto tool = state_.ui.editor.tool;
    if (tool == Tool::Box || tool == Tool::Point)
      return {};
    if (tool != Tool::Select) {
      if (!selected || *selected >= scene.objects.size())
        return {};
      const auto shape = scene.objects[*selected].shape;
      if (((tool == Tool::MaskPaint || tool == Tool::MaskErase || tool == Tool::MaskFill ||
            tool == Tool::ColorSample) &&
           shape == Shape::Mask) ||
          (tool == Tool::Spline && shape == Shape::Spline) ||
          (tool == Tool::Skeleton && shape == Shape::Skeleton))
        return {.object = selected};
      return {};
    }
    const auto near = [point](domain::AnnotationPoint other) {
      return std::hypot(point.x - other.x, point.y - other.y) <= 6.0F;
    };
    if (selected && *selected < scene.objects.size()) {
      const auto& object = scene.objects[*selected];
      const auto handle = [selected](std::size_t element, Role role) {
        return domain::AnnotationPointerTarget{selected, static_cast<std::uint16_t>(element), role};
      };
      if (object.shape == Shape::Box || object.shape == Shape::Mask) {
        const auto& box = object.box;
        const std::array<domain::AnnotationPoint, 4U> corners{
          {{box.first.x - 5.0F, box.first.y - 5.0F},
           {box.second.x + 4.0F, box.first.y - 5.0F},
           {box.second.x + 4.0F, box.second.y + 4.0F},
           {box.first.x - 5.0F, box.second.y + 4.0F}}};
        for (std::size_t index = 0U; index != corners.size(); ++index)
          if (near(corners[index]))
            return handle(index, Role::BoxCorner);
      }
      if (object.shape == Shape::Point && near(object.point))
        return handle(0U, Role::Point);
      for (std::size_t index = 0U; index != object.spline_knots.size(); ++index) {
        const auto& knot = object.spline_knots[index];
        if (near(knot.point))
          return handle(index, Role::SplineKnot);
        if (knot.in.enabled && near(knot.in.point))
          return handle(index, Role::SplineInHandle);
        if (knot.out.enabled && near(knot.out.point))
          return handle(index, Role::SplineOutHandle);
      }
      for (std::size_t index = 0U; index != object.skeleton_nodes.size(); ++index)
        if (object.skeleton_nodes[index].visible() && near(object.skeleton_nodes[index].point))
          return handle(index, Role::SkeletonNode);
    }
    for (std::size_t index = scene.objects.size(); index-- != 0U;) {
      const auto& object = scene.objects[index];
      if (!object.enabled)
        continue;
      bool hit = false;
      switch (object.shape) {
        case Shape::Box:
          hit = point.x >= object.box.first.x - 3.0F && point.x <= object.box.second.x + 3.0F &&
                point.y >= object.box.first.y - 3.0F && point.y <= object.box.second.y + 3.0F;
          break;
        case Shape::Mask: {
          const auto row = static_cast<std::uint16_t>(std::clamp(point.y, 0.0F, 65535.0F));
          auto next = std::upper_bound(object.mask.runs.begin(), object.mask.runs.end(), point.x,
                                       [row](float x, const auto& run) {
                                         return row < run.row || (row == run.row && x < run.first);
                                       });
          if (next != object.mask.runs.begin()) {
            const auto& run = *--next;
            hit = run.row == row && point.x >= run.first && point.x < run.last + 1.0F;
          }
          break;
        }
        case Shape::Point:
          hit = near(object.point);
          break;
        case Shape::Spline:
          hit = std::ranges::any_of(object.spline_knots,
                                    [&](const auto& knot) { return near(knot.point); });
          break;
        case Shape::Skeleton:
          hit = std::ranges::any_of(object.skeleton_nodes, [&](const auto& node) {
            return node.visible() && near(node.point);
          });
          break;
      }
      if (hit) {
        domain::AnnotationPointerTarget target{.object = static_cast<std::uint16_t>(index)};
        if (object.shape == Shape::Point) {
          target.element = 0U;
          target.role = Role::Point;
        }
        return target;
      }
    }
    return {};
  }

  /// Binds initial targets to stable identities and reuses the admitted mapping during progress.
  [[nodiscard]] bool ResolveTarget(mmltk::controller::AnnotationPointer& pointer) const noexcept {
    if (pointer.phase == domain::AnnotationPointerPhase::Begin) {
      pointer.target = HitTarget(pointer.point);
      if (!target_valid(state_.ui.scene, state_.ui.editor, pointer.target))
        return false;
      pointer.identity = {};
      if (pointer.target.object) {
        const auto& identity = state_.identities[*pointer.target.object];
        pointer.identity.object = identity.object;
        if (pointer.target.element) {
          const auto role = *pointer.target.role;
          pointer.identity.element = role == domain::AnnotationHandleRole::BoxCorner ||
                                             role == domain::AnnotationHandleRole::Point
                                         ? static_cast<std::uint64_t>(*pointer.target.element) + 1U
                                         : identity.elements[*pointer.target.element];
        }
      }
      return true;
    }
    if (!pointer.target.valid())
      return false;
    if (!pointer.target.object)
      return pointer.identity.object == 0U && pointer.identity.element == 0U;
    if (!pointer.identity.object)
      return false;
    // Ordinary edits cancel the active reducer gesture, so its accepted
    // current-index mapping remains valid for every ordered update. Only a
    // new gesture searches the bounded identity vector.
    if (pointer.phase != domain::AnnotationPointerPhase::Begin && state_.pointer.active &&
        pointer.interaction_id == state_.pointer.interaction_id &&
        pointer.identity == state_.pointer.identity &&
        pointer.target.role == state_.pointer.target.role) {
      pointer.target = state_.pointer.target;
      return true;
    }
    const auto found = std::ranges::find(state_.identities, pointer.identity.object,
                                         &AnnotationObjectIdentity::object);
    if (found == state_.identities.end())
      return false;
    pointer.target.object = static_cast<std::uint16_t>(found - state_.identities.begin());
    if (!pointer.target.element)
      return pointer.identity.element == 0U && !pointer.target.role;
    if (!pointer.target.role || !pointer.identity.element)
      return false;
    const auto role = *pointer.target.role;
    if (role == domain::AnnotationHandleRole::BoxCorner ||
        role == domain::AnnotationHandleRole::Point) {
      if (pointer.identity.element != static_cast<std::uint64_t>(*pointer.target.element) + 1U)
        return false;
    } else {
      const auto element = std::ranges::find(found->elements, pointer.identity.element);
      if (element == found->elements.end())
        return false;
      pointer.target.element = static_cast<std::uint16_t>(element - found->elements.begin());
    }
    return target_valid(state_.ui.scene, state_.ui.editor, pointer.target);
  }

  /// Checks availability under the stricter requirements of a pointer target.
  [[nodiscard]] bool ToolAvailable(domain::AnnotationTool tool,
                                   std::optional<std::uint16_t> target) const noexcept {
    return tool_applicable(state_.ui.scene, tool, target, true);
  }

  /// Shares immutable committed content and captures active brush or drag preview separately.
  void CaptureRender(AnnotationRenderState& target) {
    target.scene.reset();
    target.identities.reset();
    if (!render_scene_ || render_document_revision_ != state_.ui.document_revision) {
      if (!state_.ui.valid())
        throw contracts::UnavailableError("Annotation document state is invalid");
      auto available = std::ranges::find_if(
          render_storage_, [](const auto& scene) { return !scene || scene.use_count() == 1; });
      if (available == render_storage_.end())
        throw std::logic_error("Annotation render description custody exceeded");
      if (!*available)
        *available = std::make_shared<RenderBacking>();
      (*available)->scene = state_.ui.scene;
      (*available)->identities = state_.identities;
      render_scene_ = *available;
      render_document_revision_ = state_.ui.document_revision;
    }
    target.scene = {render_scene_, &render_scene_->scene};
    target.identities = {render_scene_, &render_scene_->identities};
    target.editor = state_.ui.editor;
    target.scene_revision = state_.ui.scene_revision;
    target.preview_object.reset();
    target.drag.reset();
    target.brush_rows.reset();
    target.preview_materialized = false;
    target.preview_identity = state_.pointer.created_identity;
    if (state_.pointer.HasPreview()) {
      target.preview_object = state_.pointer.target.object.value_or(
          static_cast<std::uint16_t>(state_.ui.scene.objects.size()));
      if (state_.pointer.brush) {
        target.preview = state_.brush;
        target.brush_rows = state_.brush_rows;
      } else if (state_.pointer.target.object) {
        target.drag = AnnotationDragPreview{state_.pointer.target, state_.pointer.origin,
                                            state_.pointer.latest};
      } else {
        target.preview = state_.preview;
      }
    }
  }

private:
  /// Refreshes tool capabilities and history availability before formatting an operation outcome.
  [[nodiscard]] DocumentResult Result(const DocumentOutcome result,
                                      const std::string_view operation) {
    if (capabilities_revision_ != state_.ui.scene_revision) {
      state_.ui.tool_capabilities.clear();
      if (state_.ui.scene.document.valid()) {
        if (!tool_applicable(state_.ui.scene, state_.ui.editor.tool,
                             state_.ui.editor.selected_object, false))
          state_.ui.editor.tool = domain::AnnotationTool::Select;
        for (const auto entry :
             mmltk::frameworks::reflection::enum_entries<domain::AnnotationTool>())
          state_.ui.tool_capabilities.push_back(
              {entry.value, tool_applicable(state_.ui.scene, entry.value,
                                            state_.ui.editor.selected_object, false)});
      }
      capabilities_revision_ = state_.ui.scene_revision;
    }
    state_.ui.can_undo = !state_.undo.empty();
    state_.ui.can_redo = !state_.redo.empty();
    if (diagnostics_enabled_) {
      std::fprintf(
          stderr,
          "{\"event\":\"annotation.document\",\"operation\":\"%.*s\",\"outcome\":%u,\"tool\":%u,"
          "\"document_revision\":%llu,"
          "\"interaction_revision\":%llu,\"selected\":%d,\"reason\":\"%.*s\"}\n",
          static_cast<int>(operation.size()), operation.data(), static_cast<unsigned>(result),
          static_cast<unsigned>(state_.ui.editor.tool),
          static_cast<unsigned long long>(state_.ui.document_revision),
          static_cast<unsigned long long>(state_.ui.interaction_revision),
          state_.ui.editor.selected_object ? static_cast<int>(*state_.ui.editor.selected_object)
                                           : -1,
          result == DocumentOutcome::Applied ? 0 : static_cast<int>(state_.rejection.size()),
          state_.rejection.data());
    }
    if (result == DocumentOutcome::Applied)
      return {.outcome = DocumentOutcome::Applied, .detail = {}};
    if (result == DocumentOutcome::Capacity)
      return {.outcome = DocumentOutcome::Capacity,
              .detail = std::string{"Annotation "} + std::string{operation} +
                        " exceeds bounded editor capacity"};
    return {.outcome = DocumentOutcome::Rejected,
            .detail = std::string{"Annotation "} + std::string{operation} + ": " +
                      std::string{state_.rejection}};
  }

  /// Enables opt-in pointer and document outcome reporting.
  const bool diagnostics_enabled_ = annotation_diagnostics_enabled();
  /// Retains editable content and history across successive document operations.
  DocumentState state_;

  /// Groups immutable scene data and identities in one reusable allocation. Only pool-owned
  /// versions can be refilled. The current document and three render descriptions bound retained
  /// versions, keeping vector destruction off the input path.
  struct RenderBacking final {
    /// Preserves committed content independently of in-progress gestures.
    domain::AnnotationSceneContent scene;
    /// Maps frozen object indices to their document identities.
    std::vector<AnnotationObjectIdentity> identities;
  };

  /// Provides five reusable backings for current input, three render descriptions and one writer.
  std::array<std::shared_ptr<RenderBacking>, 5U> render_storage_{};
  /// Pins the current immutable scene until its document revision changes.
  std::shared_ptr<const RenderBacking> render_scene_;
  /// Identifies the committed revision cached for render reuse.
  std::uint64_t render_document_revision_ = 0U;
  /// Allocates successive persistence attempt identities beginning at one.
  std::uint64_t next_save_generation_ = 1U;
  /// Avoids recalculating tool availability until the scene revision changes.
  std::uint64_t capabilities_revision_ = 0U;
};

AnnotationDocument::AnnotationDocument() : impl_(std::make_unique<Impl>()) {
}

AnnotationDocument::~AnnotationDocument() = default;

DocumentResult AnnotationDocument::Open(
    domain::AnnotationSceneContent content,
    std::span<const backend::media::live::LiveCandidateOrigin> origins) {
  return impl_->Open(std::move(content), origins);
}

std::unique_ptr<AnnotationDocument> AnnotationDocument::PrepareOpen(
    domain::AnnotationSceneContent content,
    std::span<const backend::media::live::LiveCandidateOrigin> origins) const {
  auto replacement = std::make_unique<AnnotationDocument>();
  replacement->impl_->state_.ui.document_revision = ui().document_revision;
  replacement->impl_->next_save_generation_ = impl_->next_save_generation_;
  const auto result = replacement->Open(std::move(content), origins);
  if (result.outcome != DocumentOutcome::Applied)
    throw contracts::InvalidIntentError(result.detail);
  return replacement;
}

void AnnotationDocument::Install(AnnotationDocument& prepared) noexcept {
  impl_.swap(prepared.impl_);
}

std::span<const AnnotationObjectIdentity> AnnotationDocument::identities() const {
  return impl_->state_.identities;
}

DocumentResult AnnotationDocument::ApplyMask(AnnotationMaskApplication mode, std::uint64_t identity,
                                             std::vector<domain::AnnotationMaskRun> rows) {
  auto& state = impl_->state_;
  const auto before = state.ui.editor;
  auto after = before;
  const bool create = mode == AnnotationMaskApplication::Create;
  if (state.pointer.interaction_id || !state.ui.scene.frame_ready || !before.selected_category ||
      (before.selected_object ? identities()[*before.selected_object].object : 0) != identity ||
      (!create && !before.selected_object) || (create && rows.empty()))
    return {DocumentOutcome::Rejected,
            "Mask application requires the original idle selection and trainable support"};
  const auto index = create ? state.ui.scene.objects.size() : std::size_t(*before.selected_object);
  if (create && index >= domain::kAnnotationObjectCapacity)
    return {DocumentOutcome::Capacity, "Annotation object capacity exceeded"};
  const domain::AnnotationObject original =
      create ? domain::AnnotationObject{} : state.ui.scene.objects[index];
  auto object = original;
  if (create) {
    select_object(after, static_cast<std::uint16_t>(index));
    object.category = *before.selected_category;
    object.name = domain::AnnotationText::From("object " + std::to_string(index + 1));
  }
  try {
    apply_selection_rows(object, std::move(rows), mode,
                         {state.ui.scene.frame_width, state.ui.scene.frame_height});
    if (create || object.shape == domain::AnnotationShape::Box)
      object.shape = domain::AnnotationShape::Mask;
    const auto changed = state.ui.scene_revision;
    auto result =
        impl_->Result(commit(state, object_entry(before, after, *after.selected_object, !create,
                                                 original, true, std::move(object))),
                      "apply mask");
    result.render_changed = changed != state.ui.scene_revision;
    return result;
  } catch (const std::length_error& error) {
    return {DocumentOutcome::Capacity, error.what()};
  }
}

DocumentResult AnnotationDocument::Pointer(const mmltk::controller::AnnotationPointer& pointer) {
  return impl_->Pointer(pointer);
}

bool AnnotationDocument::ResolveTarget(
    mmltk::controller::AnnotationPointer& pointer) const noexcept {
  return impl_->ResolveTarget(pointer);
}

bool AnnotationDocument::PeerClosed() noexcept {
  return impl_->PeerClosed();
}

DocumentResult AnnotationDocument::Edit(const mmltk::controller::AnnotationEdit& edit) {
  const bool preview = impl_->HasPreview();
  const auto revision = impl_->ui().scene_revision;
  try {
    return impl_->Edit(edit);
  } catch (const std::length_error& error) {
    return {.outcome = DocumentOutcome::Capacity,
            .detail = error.what(),
            .render_changed = preview || revision != impl_->ui().scene_revision};
  }
}

DocumentResult AnnotationDocument::Save(const std::string_view destination) {
  return impl_->Save(destination);
}

const domain::AnnotationUiState& AnnotationDocument::ui() const noexcept {
  return impl_->ui();
}

bool AnnotationDocument::ToolAvailable(domain::AnnotationTool tool,
                                       std::optional<std::uint16_t> target) const noexcept {
  return impl_->ToolAvailable(tool, target);
}

void AnnotationDocument::CaptureRender(AnnotationRenderState& target) {
  impl_->CaptureRender(target);
}
}  // namespace mmltk::controller::subsystems::annotation

namespace mmltk::controller {
contracts::AnnotationSplineKnot annotation_drag_knot(
    contracts::AnnotationSplineKnot knot, const AnnotationDragPreview& drag,
    const contracts::AnnotationSceneContent& scene) {
  if (drag.target.role == contracts::AnnotationHandleRole::SplineKnot) {
    const float dx = drag.point.x - knot.point.x, dy = drag.point.y - knot.point.y;
    for (auto* handle : {&knot.in, &knot.out}) {
      handle->point.x =
          std::clamp(handle->point.x + dx, 0.0F, static_cast<float>(scene.frame_width));
      handle->point.y =
          std::clamp(handle->point.y + dy, 0.0F, static_cast<float>(scene.frame_height));
    }
    knot.point = drag.point;
  } else if (drag.target.role == contracts::AnnotationHandleRole::SplineInHandle ||
             drag.target.role == contracts::AnnotationHandleRole::SplineOutHandle) {
    subsystems::annotation::set_spline_handle(knot, *drag.target.role, drag.point, scene);
  }
  return knot;
}

void materialize_annotation_drag(contracts::AnnotationObject& object,
                                 const AnnotationDragPreview& drag,
                                 const contracts::AnnotationSceneContent& scene,
                                 subsystems::annotation::MaskScratch& scratch) {
  subsystems::annotation::drag_object(object, drag.target, drag.origin, drag.point, scene, scratch);
}
}  // namespace mmltk::controller
