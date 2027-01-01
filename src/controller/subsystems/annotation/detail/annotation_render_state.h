#pragma once
#include <cstddef>
#include "frameworks/gpu/image/image_buffer.h"
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>
#include "controller/contracts/workspace/annotation.h"
#include "annotation_mask.h"
#include "annotation_object_identity.h"

namespace mmltk::controller {
/// Describes an uncommitted drag without copying full object geometry.
struct AnnotationDragPreview final {
  /// Identifies the object and handle captured by the original press.
  contracts::AnnotationPointerTarget target;
  /// Records the initial image-space point used to compute displacement.
  contracts::AnnotationPoint origin;
  /// Supplies the latest image-space location for drawing the drag.
  contracts::AnnotationPoint point;
  /// Compares the captured target and both positions for preview reuse.
  bool operator==(const AnnotationDragPreview&) const = default;
};

/// Applies a drag to mutable geometry using caller-owned mask scratch.
void materialize_annotation_drag(contracts::AnnotationObject&, const AnnotationDragPreview&,
                                 const contracts::AnnotationSceneContent&,
                                 subsystems::annotation::MaskScratch&);
/// Moves a knot and clamps handles or applies the selected handle constraint.
[[nodiscard]] contracts::AnnotationSplineKnot annotation_drag_knot(
    contracts::AnnotationSplineKnot, const AnnotationDragPreview&,
    const contracts::AnnotationSceneContent&);

/// Transfers exclusive custody from input preparation to rendering through GPU settlement.
struct AnnotationRenderState final {
  /// Retains optional assist pixels through submission and rendering.
  std::shared_ptr<const frameworks::gpu::ImageBuffer> assist_preview;
  /// Identifies which assist overlay the renderer must draw.
  std::uint64_t assist_revision{};
  /// Shares frozen annotation content between render and review consumers.
  std::shared_ptr<const contracts::AnnotationSceneContent> scene;
  /// Preserves stable identities aligned with the immutable scene objects.
  std::shared_ptr<const std::vector<subsystems::annotation::AnnotationObjectIdentity>> identities;
  /// Snapshots selection and tool facts affecting presentation.
  contracts::AnnotationEditorFacts editor{};
  /// Identifies the scene revision from which this description was captured.
  std::uint64_t scene_revision = 0U;
  /// Caches materialized preview geometry for repeated reads during rendering.
  mutable contracts::AnnotationObject preview{};
  /// Defers full geometry changes while presenting a handle drag.
  std::optional<AnnotationDragPreview> drag;
  /// Shares brush rows until complete object geometry is requested.
  std::optional<subsystems::annotation::MaskRows> brush_rows;
  /// Prevents repeated expansion of brush or drag data during object access.
  mutable bool preview_materialized = false;
  /// Reuses temporary intervals for drawing transformed mask geometry.
  mutable subsystems::annotation::MaskScratch preview_scratch;
  /// Identifies the overridden object index or the next index for creation.
  std::optional<std::size_t> preview_object;
  /// Associates transient object geometry with a stable drawing identity.
  std::uint64_t preview_identity = 0U;
  /// Correlates a frozen render description with its diagnostic evidence.
  std::uint64_t generation = 0U;
  /// Separates rendering work belonging to different opened documents.
  std::uint64_t document_epoch = 0U;

  /// Includes an extra object when the preview represents creation.
  [[nodiscard]] std::size_t ObjectCount() const noexcept {
    return scene->objects.size() + (preview_object == scene->objects.size() ? 1U : 0U);
  }

  /// Returns scene geometry or lazily materializes the requested preview object.
  [[nodiscard]] const contracts::AnnotationObject& ObjectAt(const std::size_t index) const {
    if (preview_object != index)
      return scene->objects.at(index);
    if (!preview_materialized) {
      if (drag) {
        preview = scene->objects.at(index);
        materialize_annotation_drag(preview, *drag, *scene, preview_scratch);
      }
      if (brush_rows)
        brush_rows->Materialize(preview);
      preview_materialized = true;
    }
    return preview;
  }

  /// Indicates that drawing this mask requires the active drag transform.
  [[nodiscard]] bool TransformsMask(std::size_t index) const noexcept {
    return drag && preview_object == index &&
           scene->objects[index].shape == contracts::AnnotationShape::Mask;
  }

  /// Borrows original geometry for dragging and materialized geometry for other previews.
  [[nodiscard]] const contracts::AnnotationObject& DrawingObjectAt(std::size_t index) const {
    return drag && preview_object == index ? scene->objects[index] : ObjectAt(index);
  }

  /// Computes dragged box edges for a target with an active drag.
  [[nodiscard]] contracts::AnnotationBox TargetBox(std::size_t index) const {
    contracts::AnnotationObject bounds;
    bounds.box = scene->objects[index].box;
    materialize_annotation_drag(bounds, *drag, *scene, preview_scratch);
    return bounds.box;
  }

  /// Returns the preview position when dragging a point object.
  [[nodiscard]] contracts::AnnotationPoint DrawingPoint(std::size_t index) const {
    return drag && preview_object == index &&
                   drag->target.role == contracts::AnnotationHandleRole::Point
               ? drag->point
               : DrawingObjectAt(index).point;
  }

  /// Projects just the affected spline knot and its handles during dragging.
  [[nodiscard]] contracts::AnnotationSplineKnot DrawingKnot(std::size_t index,
                                                            std::size_t knot) const {
    auto result = DrawingObjectAt(index).spline_knots[knot];
    if (drag && preview_object == index && drag->target.element == knot)
      result = annotation_drag_knot(result, *drag, *scene);
    return result;
  }

  /// Exposes the dragged joint position while preserving unaffected skeleton coordinates.
  [[nodiscard]] contracts::AnnotationPoint DrawingNode(std::size_t index, std::size_t node) const {
    return drag && preview_object == index &&
                   drag->target.role == contracts::AnnotationHandleRole::SkeletonNode &&
                   drag->target.element == node
               ? drag->point
               : DrawingObjectAt(index).skeleton_nodes[node].point;
  }
};
}  // namespace mmltk::controller
