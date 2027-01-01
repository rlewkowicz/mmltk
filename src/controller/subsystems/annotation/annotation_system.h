#pragma once
#include "mmltk/frameworks/reflection/member_path.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "controller/presentation/visual/visual_source_projection.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <memory>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <inplace_vector>
#include <string>
#include <string_view>
#include <variant>
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/application_boundary.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/runtime/system_image_model.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "backend/media/live/live_candidate_facts.h"
#include "backend/media/live/live_collection_state.h"
#include "backend/imaging/image_assist_settings.h"
#include "backend/models/rfdetr/contract/learning_profile.h"

namespace mmltk::controller {
struct AnnotationRenderState;

/// Identifies one ordered interaction sample against native annotation geometry.
struct AnnotationPointer final {
  /// Distinguishes the initial press from subsequent progress and terminal events.
  contracts::AnnotationPointerPhase phase = contracts::AnnotationPointerPhase::Begin;
  /// Groups all samples of one gesture under a nonzero identifier.
  std::uint64_t interaction_id = 0U;
  /// Starts at one on press and must strictly increase on later samples of the same gesture.
  std::uint64_t sequence = 0U;
  /// Identifies the object or handle resolved by the press.
  contracts::AnnotationPointerTarget target{};
  /// Binds the positional target to stable document-owned identifiers.
  contracts::AnnotationTargetIdentity identity{};
  // CLEANUP-IGNORE: The resolved native pointer and transport mouse enforce the same canonical brush bounds but retain distinct
  // lifetimes.
  /// Locates the sample in finite image-space pixel coordinates.
  contracts::AnnotationPoint point{};
  /// Sets brush size from 1 through 128 pixels, defaulting to 12.
  MMLTK_MINIMUM(std::uint16_t, contracts::kMinAnnotationBrushRadius)
  MMLTK_MAXIMUM(std::uint16_t, contracts::kMaxAnnotationBrushRadius)
  std::uint16_t brush_radius = contracts::kDefaultAnnotationBrushRadius;

  /// Checks phase, nonzero ordering identifiers, target structure, finite point and brush limits.
  [[nodiscard]] bool valid() const noexcept {
    return mmltk::frameworks::reflection::enum_contains(phase) && interaction_id != 0U &&
           sequence != 0U && target.valid() && point.finite() &&
           brush_radius >= contracts::kMinAnnotationBrushRadius &&
           brush_radius <= contracts::kMaxAnnotationBrushRadius;
  }
};

/// Requests a cropped editable image from a specific published source.
struct AnnotationOpen final {
  /// Identifies the exact image and document to borrow from its producer.
  VisualFrame source{};
  /// Selects a pixel rectangle fully contained in the source.
  VisualRegion crop{};
  /// Requests positive output dimensions no larger than the crop.
  VisualExtent target{};
  /// Optionally remaps classes by name and discards objects outside the learning profile.
  MMLTK_MAX_BYTES(backend::models::rfdetr::kLearningProfileKeyBytes)
  std::string learning_profile{};
};

/// Requests atomic persistence of the current editable document.
struct AnnotationSave final {
  /// Names the output file or directory within a 4096-byte path limit.
  MMLTK_MAX_BYTES(4096U) std::string destination;
};

/// Requests replacement of scene content while retaining current image pixels.
struct AnnotationLoad final {
  /// Names a document file or directory matching the ready source geometry.
  MMLTK_MAX_PATH_BYTES std::string source;
};

/// Switches editing behavior to an available tool.
struct AnnotationToolEdit final {
  /// Selects the active tool, defaulting to object selection.
  contracts::AnnotationTool tool = contracts::AnnotationTool::Select;
};

/// Requests a frame-provider action unavailable on imported still images.
struct AnnotationSetupEdit final {
  /// Specifies the provider operation, defaulting to frame reload.
  contracts::AnnotationSetupAction action = contracts::AnnotationSetupAction::ReloadFrame;
};

/// Updates the editor's hold-save preference independently of document content.
struct AnnotationHoldEdit final {
  /// Enables the hold-save editor flag when true.
  bool enabled = false;
};

/// Invokes a sidebar operation against the current document selection.
struct AnnotationSidebarEdit final {
  /// Identifies the requested action, defaulting to assist.
  contracts::AnnotationSidebarCommand command = contracts::AnnotationSidebarCommand::Assist;
};

/// Selects an existing object and clears subordinate selections.
struct AnnotationObjectEdit final {
  /// Indexes the object in current scene order from zero.
  std::uint16_t object = 0U;
};

/// Adds and selects a distinct category within catalog capacity.
struct AnnotationCategoryEdit final {
  /// Provides the validated name that must be unique in this scene.
  contracts::AnnotationText category{};
};

/// Reorders an object while preserving identity and following the existing selection.
struct AnnotationMoveObjectEdit final {
  /// Identifies the object by stable document identity across order changes.
  std::uint64_t object{};
  /// Specifies the new zero-based position within the existing list.
  std::uint16_t destination{};
};

/// Changes the active class used for object creation.
struct AnnotationClassEdit final {
  /// Indexes an existing scene category from zero.
  std::uint16_t category = 0U;
};

/// Updates category and inclusion for the selected object.
struct AnnotationSelectedObjectEdit final {
  /// Selects the replacement class and associated skeleton schema where applicable.
  std::uint16_t category = 0U;
  /// Controls whether the object participates in reviewed training publication.
  bool enabled = true;
};

/// Selects a knot on the active spline for further editing.
struct AnnotationSplineEdit final {
  /// Indexes the selected spline's knots from zero.
  std::uint16_t segment = 0U;
};

/// Changes one control handle and its knot constraint.
struct AnnotationSplineHandleEdit final {
  /// Chooses the incoming or outgoing handle on the selected knot.
  contracts::AnnotationHandleRole handle = contracts::AnnotationHandleRole::SplineInHandle;
  /// Controls how movement affects the opposite handle, defaulting to corner mode.
  contracts::AnnotationSplineHandleMode mode = contracts::AnnotationSplineHandleMode::Corner;
  /// Specifies the new handle location in image pixels inside the frame.
  contracts::AnnotationPoint point{};
};

/// Sets an undirected edge between distinct nodes of the selected skeleton.
struct AnnotationSkeletonConnectionEdit final {
  /// Indexes the first joint in the active skeleton.
  std::uint16_t first = 0U;
  /// Identifies a different joint in the same skeleton.
  std::uint16_t second = 0U;
  /// Requests edge presence when true and removal otherwise.
  bool connected = true;
};

/// Selects one joint for subsequent skeleton editing.
struct AnnotationSkeletonEdit final {
  /// Specifies the zero-based node index within the selected skeleton.
  std::uint16_t joint = 0U;
};

/// Cleans the selected mask within current image bounds.
struct AnnotationMaskCleanupEdit final {
  /// Chooses component or morphological cleanup, defaulting to the largest component.
  contracts::AnnotationMaskCleanup operation = contracts::AnnotationMaskCleanup::LargestComponent;
  /// Requests a cleanup radius of 1 through 32 pixels, defaulting to 2.
  MMLTK_MINIMUM(std::uint16_t, contracts::kMinAnnotationMaskCleanupRadius)
  MMLTK_MAXIMUM(std::uint16_t, contracts::kMaxAnnotationMaskCleanupRadius)
  std::uint16_t radius = contracts::kDefaultAnnotationMaskCleanupRadius;
};

/// Updates both validated color ranges on the selected mask.
struct AnnotationMaskColorsEdit final {
  /// Defines the colors considered supporting mask evidence.
  contracts::AnnotationColorRange sup{};
  /// Defines the colors considered nonsupporting mask evidence.
  contracts::AnnotationColorRange nosup{};
};

/// Clears scene objects and selection as a reversible operation.
struct AnnotationSceneEdit final {};

/// Requests reversal of the latest retained document edit.
struct AnnotationUndoEdit final {};

/// Requests reapplication of the most recently undone document edit.
struct AnnotationRedoEdit final {};

/// Encapsulates a single typed mutation for ordered document reduction.
struct AnnotationEdit final {
  /// Enumerates supported selection, geometry, setup and journal operations.
  using variant_type =
      std::variant<AnnotationToolEdit, AnnotationSetupEdit, AnnotationHoldEdit,
                   AnnotationSidebarEdit, AnnotationObjectEdit, AnnotationCategoryEdit,
                   AnnotationSelectedObjectEdit, AnnotationSplineEdit, AnnotationSplineHandleEdit,
                   AnnotationSkeletonEdit, AnnotationSkeletonConnectionEdit,
                   AnnotationMaskCleanupEdit, AnnotationMaskColorsEdit, AnnotationSceneEdit,
                   AnnotationUndoEdit, AnnotationRedoEdit, AnnotationClassEdit,
                   AnnotationMoveObjectEdit>;
  /// Holds the specific edit to dispatch, defaulting to tool selection.
  variant_type value{};
};

/// Carries one editor mutation through controller command admission.
struct AnnotationEditRequest final {
  /// Specifies the change applied when the ordered worker reaches this request.
  AnnotationEdit edit{};
};

/// Defines the GPU operations required to open, sample and render editable images.
class AnnotationAlgorithm : public mmltk::frameworks::gpu::SystemImageModel {
public:
  /// Reports reusable workspace coverage, defaulting to no prior coverage.
  [[nodiscard]] virtual mmltk::frameworks::gpu::ImageWorkspaceCoverage WorkspaceCoverage(
      const mmltk::frameworks::gpu::ImageWorkspaceObservation&) const {
    return {};
  }

  /// Allows destruction through the runtime's polymorphic image owner.
  ~AnnotationAlgorithm() override = default;
  /// Binds a clean source plane and the requested crop and output geometry.
  virtual void Open(mmltk::frameworks::gpu::ImagePlaneView source, VisualRegion, VisualExtent) = 0;
  /// Returns image color at an annotation-space point.
  [[nodiscard]] virtual contracts::AnnotationColor Sample(contracts::AnnotationPoint) = 0;
  /// Draws from an immutable baseline while managing allocation-local initialization, damage and
  /// raster inputs.
  virtual void Render(const AnnotationRenderState&, mmltk::frameworks::gpu::ImagePlaneView source,
                      mmltk::frameworks::gpu::ImagePlaneView clean,
                      mmltk::frameworks::gpu::ImagePlaneView semantic,
                      std::uintptr_t stream) const = 0;
};

/// Records optional diagnostic evidence for a single rendered editor state.
struct AnnotationRenderedFacts final {
  /// Checks whether render generation, document, scene and editor facts all agree.
  bool operator==(const AnnotationRenderedFacts&) const = default;
  /// Orders the render request that produced this image.
  std::uint64_t generation = 0U;
  /// Identifies the document installed when rendering began.
  std::uint64_t document_epoch = 0U;
  /// Captures the revision of scene geometry supplied to the renderer.
  std::uint64_t scene_revision = 0U;
  /// Preserves selection and tool state used for this draw.
  contracts::AnnotationEditorFacts editor{};
};

/// Describes a published annotation image and its interaction context.
struct AnnotationImageMetadata final {
  /// Identifies the rendered product and underlying clean image revision.
  VisualFrame frame{};
  /// Provides optional render evidence without granting input authority.
  std::optional<AnnotationRenderedFacts> diagnostics{};
  /// Identifies the assist preview incorporated into these pixels.
  std::uint64_t assist_revision{};
  /// Binds pointer input to the document paired with this image.
  std::uint64_t input_document_epoch{};
};

/// Requests editable training content from a retained Live detection.
struct AnnotationRefineRequest final {
  /// Identifies the exact held Live frame to import.
  VisualFrame source{};
  /// Guards replacement against changes to the current Annotation document.
  std::uint64_t epoch{};
  /// Supplies the nonzero Live selection identity required for materialization.
  std::uint64_t hold{};
};
MMLTK_REFLECT_FIELDS(AnnotationRefineRequest)

/// Binds assist and reviewed publication to one precise editor selection.
struct AnnotationReviewTarget final {
  /// Identifies the installed input document across source replacements.
  std::uint64_t epoch{};
  /// Identifies the training source document or zero without training content.
  std::uint64_t meaning{};
  /// Requires the editable document revision observed by the caller.
  std::uint64_t revision{};
  /// Preserves the selected object's stable identifier or zero without selection.
  std::uint64_t object{};
  /// Detects changes to assist preview and seed history.
  std::uint64_t recipe_revision{};
  /// Includes the active category when a class is selected.
  std::optional<std::uint16_t> category{};
  /// Compares all selection and revision facts to reject obsolete requests.
  bool operator==(const AnnotationReviewTarget&) const = default;
};
/// Specifies how evaluated assist support changes document geometry.
enum class AnnotationMaskApplication : std::uint8_t {
  /// Replaces existing support on the selected object.
  Replace,
  /// Unites selected pixels with current mask or contour support.
  Add,
  /// Removes selected pixels from existing support.
  Subtract,
  /// Appends a new mask object requiring nonempty trainable support.
  Create
};
/// Selects a review assist action against retained clean pixels.
enum class AnnotationAssistOperation : std::uint8_t {
  /// Evaluates revised recipe settings while preserving confirmed seeds.
  Preview,
  /// Samples color from the exact drawn source.
  Pick,
  /// Adds an eligible click within the seed capacity.
  Seed,
  /// Removes the latest seed while preserving it for redo.
  UndoSeed,
  /// Restores the last undone seed when available.
  RedoSeed,
  /// Clears draft settings, preview pixels and seed redo history.
  Cancel,
  /// Commits the currently drawn preview as an undoable mask change.
  Apply
};

/// Combines a revision-checked review selection with an assist operation.
struct AnnotationAssistRequest final {
  /// Requires the original editor selection and recipe generation.
  AnnotationReviewTarget target{};
  /// Identifies the displayed frame required for picks, seeds and application.
  VisualFrame drawn{};
  /// Chooses preview, sampling, seed history or document mutation.
  AnnotationAssistOperation operation{};
  /// Chooses how Apply merges evaluated support into the scene.
  AnnotationMaskApplication application{};
  /// Supplies valid preview settings with unchanged seed history.
  backend::imaging::ImageAssistRecipe recipe{};
  /// Specifies the source pixel and requested seed operation and shape.
  backend::imaging::AssistSeed click{};
  /// Requests inversion of the evaluated selection for preview.
  bool inverted{};
  /// Sets finite overlay opacity from zero to one, defaulting to one half.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float opacity = 0.5F;
};

/// Addresses original candidate evidence independently of editable object order.
struct AnnotationCandidateRequest final {
  /// Rejects candidate requests from a replaced input document.
  std::uint64_t epoch{};
  /// Requires the original training document meaning identity.
  std::uint64_t meaning{};
  /// Indexes the retained candidate list from zero.
  std::uint32_t index{};
};

/// Pairs retained inference evidence with its lookup identity.
struct AnnotationCandidateResult final {
  /// Echoes the document, meaning and index used for lookup.
  AnnotationCandidateRequest request{};
  /// Supplies the requested original training candidate facts.
  backend::media::live::LiveTrainingCandidateFacts candidate{};
};
MMLTK_REFLECT_FIELDS(AnnotationCandidateResult)

/// Describes the active assist draft and available seed actions.
struct AnnotationAssistState final {
  /// Preserves current selection settings and confirmed clicks.
  backend::imaging::ImageAssistRecipe recipe{};
  /// Indicates that the selection support is inverted.
  bool inverted{};
  /// Reports an evaluated preview available for application.
  bool preview{};
  /// Signals that an undone seed can be restored.
  bool can_redo{};
  /// Reports the active overlay fraction, initially one half.
  float opacity = 0.5F;
  /// Contains the sampled color when a pick has completed.
  std::optional<contracts::AnnotationColor> swatch{};
};

/// Tracks publication of one reviewed revision through confirmation or failure.
struct AnnotationTrainingSave final {
  /// Correlates asynchronous writer results with the admitted publication attempt.
  std::uint64_t generation{};
  /// Identifies the input document captured for this write.
  std::uint64_t epoch{};
  /// Records the exact document revision frozen at submission.
  std::uint64_t revision{};
  /// Carries sample identity, destination and current publication disposition.
  backend::media::live::LiveSampleIdentity sample{};
  /// Records the first ordinal of an unresolved publication range.
  std::uint32_t first{};
  /// Records the last ordinal needed to confirm the original range.
  std::uint32_t last{};
  /// Limits the writer diagnostic to 512 bytes.
  MMLTK_MAX_BYTES(512) std::string detail {};
  /// Requires an uncertain nonzero generation and matching receipt fields except diagnostic text.
  [[nodiscard]] bool MatchesUncertain(const AnnotationTrainingSave&) const noexcept;
  /// Updates the publication disposition and truncates its reason to the declared byte limit.
  void Fail(backend::media::live::LiveSampleDisposition, std::string_view);
};
MMLTK_REFLECT_FIELDS(AnnotationReviewTarget)
MMLTK_REFLECT_ENUM(AnnotationMaskApplication)
MMLTK_REFLECT_ENUM(AnnotationAssistOperation)
MMLTK_REFLECT_FIELDS(AnnotationAssistRequest)
MMLTK_REFLECT_FIELDS(AnnotationCandidateRequest)
MMLTK_REFLECT_FIELDS(AnnotationAssistState)
MMLTK_REFLECT_FIELDS(AnnotationTrainingSave)

inline bool AnnotationTrainingSave::MatchesUncertain(
    const AnnotationTrainingSave& request) const noexcept {
  return generation &&
         sample.disposition == backend::media::live::LiveSampleDisposition::Uncertain &&
         frameworks::reflection::record_equal_except<&AnnotationTrainingSave::detail>(*this,
                                                                                      request);
}

inline void AnnotationTrainingSave::Fail(backend::media::live::LiveSampleDisposition disposition,
                                         std::string_view reason) {
  constexpr auto limit =
      frameworks::reflection::policy_of_member<&AnnotationTrainingSave::detail>().maximum_bytes;
  static_assert(limit > 0);
  sample.disposition = disposition;
  detail = reason.substr(0, limit);
}

/// Groups Annotation control observations used independently of rendered pixels.
namespace control {
/// Summarizes editor, training and command state for control event delivery.
struct AnnotationSnapshot {
  /// Orders control updates independently of the frame revision assigned by the renderer.
  std::uint64_t revision = 0U;
  /// Identifies the latest user interface update independent of rendering progress.
  std::uint64_t ui_revision = 0U;
  /// Separates accepted interactions across document replacement boundaries.
  std::uint64_t input_document_epoch = 0U;
  /// Indicates outstanding document commands or an unfinished color sample.
  bool busy = false;
  /// Marks pending cooperative cancellation of outstanding document work.
  bool cancellation_requested = false;
  /// Reports that a source image has been installed for editing.
  bool ready = false;
  /// Indicates attachment of checked legacy geometry to the current image.
  bool legacy_source_attached = false;
  /// Preserves provenance and save constraints of a refined training sample.
  std::optional<VisualTrainingSource> training_source{};
  /// Supplies the identity required for assist and reviewed saving.
  AnnotationReviewTarget review_target{};
  /// Bounds zero-based queries into retained candidate evidence.
  std::uint32_t candidate_count{};
  /// Reports the current recipe, preview and seed redo availability.
  AnnotationAssistState assist{};
  /// Tracks pending, uncertain and settled reviewed publication outcomes.
  AnnotationTrainingSave training_save{};
  /// Exposes the document content, selection and editing capabilities.
  contracts::AnnotationUiState ui{};
};
MMLTK_REFLECT_FIELDS(AnnotationSnapshot)
}  // namespace control

/// Adds the visible image identity to Annotation control observations.
struct AnnotationSnapshot final : control::AnnotationSnapshot {
  /// Selects the shared control payload for latest-state and failure notifications.
  using control_type = control::AnnotationSnapshot;
  /// Identifies the last published render paired with this control state.
  VisualFrame frame{};
};

/// Delivers the most recent editor state to workspace consumers.
struct MMLTK_EVENT(LatestState) AnnotationChanged final {
  /// Carries the current Annotation controls without the rendered frame.
  control::AnnotationSnapshot snapshot{};
};

/// Reports a critical Annotation operation failure and associated control state.
struct MMLTK_EVENT(Critical) AnnotationFailed final {
  /// Exposes editor state after the operation failed.
  control::AnnotationSnapshot snapshot{};
  // CLEANUP-IGNORE: This critical Annotation detail is a distinct reflected event boundary.
  /// Preserves a failure explanation within the visual diagnostic byte capacity.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
};

/// Coordinates ordered document editing, GPU previews and independent reviewed publication.
class AnnotationSystem final : public VisualWorkspaceProducer<AnnotationSystem> {
public:
  /// Projects Annotation frame identity and image metadata into the visual workspace.
  using visual_source =
      VisualSourceProjection<AnnotationSnapshot, PresentationSourceKind::Annotation,
                             mmltk::frameworks::reflection::member_path<&AnnotationSnapshot::frame>,
                             mmltk::frameworks::reflection::member_path<&AnnotationSnapshot::frame,
                                                                        &VisualFrame::revision>,
                             AnnotationImageMetadata>;
  /// Distinguishes control updates, image changes and critical failures.
  using event_type = std::variant<AnnotationChanged, VisualSourceChanged, AnnotationFailed>;
  /// Starts document and image workers with callbacks for borrowing exact source images.
  AnnotationSystem(VisualDeviceSettings, VisualRuntimeFactory, ExactVisualDocumentBorrower,
                   HeldVisualTrainingBorrower, SystemEventSink<event_type> = {},
                   VisualDiagnosticSink = {});
  /// Drains document, writer and renderer activity before releasing backing storage.
  ~AnnotationSystem();
  /// Queues an exact source import and returns its admission snapshot.
  /// @return Admission state for the import. Observe document changes for the loaded image.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot Open(AnnotationOpen);
  /// Requires a valid held frame and queues revision-checked training import.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot Refine(AnnotationRefineRequest);
  /// Submits an assist operation for ordered validation and GPU evaluation.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot Assist(AnnotationAssistRequest);
  /// Requests publication of a matching reviewed revision with retained source pixels.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot SaveTrainingSample(AnnotationReviewTarget);
  /// Queues verification of the original unresolved publication without rewriting the sample.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot ConfirmTrainingSample(AnnotationTrainingSave);
  /// Returns retained evidence or rejects stale source identities and out-of-range indices.
  MMLTK_INTENT
  [[nodiscard]] AnnotationCandidateResult ReadCandidate(AnnotationCandidateRequest) const;
  // CLEANUP-IGNORE: Annotation's pointer/edit/save endpoints are a distinct reflected domain interface.
  /// Queues workspace mouse events only for the active Annotation peer.
  MMLTK_INTERACTION() void Input(WorkspaceMouse);
  // CLEANUP-IGNORE: Annotation document mutation and Explore navigation are separate direct typed domain endpoints.
  /// Orders a gesture boundary before accepting input from a different peer.
  void SetInputPeer(std::uint64_t);
  /// Admits a typed editor change for serial reduction.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot Edit(AnnotationEditRequest);
  // CLEANUP-IGNORE: Annotation persistence and lifecycle methods do not duplicate Explore navigation ownership.
  /// Queues a nonempty document destination for atomic replacement.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot Save(AnnotationSave);
  /// Queues a paired scene reload against the current ready image.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot Load(AnnotationLoad);
  /// Requests command cancellation and returns the current snapshot without joining workers.
  MMLTK_INTENT [[nodiscard]] AnnotationSnapshot Stop() noexcept;
  /// Disconnects input and cancels outstanding gestures at the peer boundary.
  void PeerClosed() noexcept;
  /// Drains publication and rendering before releasing retained review and baseline images.
  void Shutdown() noexcept;
  /// Reports whether both input and renderer execution have stopped.
  [[nodiscard]] bool stopped() const noexcept;
  /// Copies the current editor state and published frame under lock.
  MMLTK_SNAPSHOT(contracts::kAnnotationUiStateByteBudget)
  [[nodiscard]] AnnotationSnapshot snapshot() const;
  /// Returns metadata only when the requested frame matches the current publication.
  [[nodiscard]] std::optional<AnnotationImageMetadata> ImageSnapshot(const VisualFrame&) const;
  /// Samples the presentation source identity and visible frame together.
  [[nodiscard]] VisualSourceObservation ObserveSource() const;
  /// Borrows a renderer product only if it matches current frame facts.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
  /// Pairs matching rendered pixels with a fresh blank document for direct consumption.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;

private:
  friend class VisualWorkspaceProducer<AnnotationSystem>;
  /// Exposes the renderer owner to the shared visual workspace producer.
  [[nodiscard]] detail::VisualRuntimeOwner& WorkspaceOwner() const noexcept;
  class Impl;
  /// Retains the document, execution workers and publication state.
  std::unique_ptr<Impl> impl_;
};

// CLEANUP-IGNORE: The native factory and following reflection inventory are Annotation's canonical owner-colocated API.
/// Creates the native GPU renderer factory for the configured visual device.
[[nodiscard]] VisualRuntimeFactory make_native_annotation_runtime_factory(VisualDeviceSettings);
// CLEANUP-IGNORE: Annotation's canonical field registrations are distinct stable schema identities.
MMLTK_REFLECT_FIELDS(AnnotationPointer)
// CLEANUP-IGNORE: Each canonical Annotation type requires its own registration; projection already shares reflected field machinery.
MMLTK_REFLECT_FIELDS(AnnotationOpen)
MMLTK_REFLECT_FIELDS(AnnotationSave)
MMLTK_REFLECT_FIELDS(AnnotationLoad)
MMLTK_REFLECT_FIELDS(AnnotationToolEdit)
MMLTK_REFLECT_FIELDS(AnnotationSetupEdit)
MMLTK_REFLECT_FIELDS(AnnotationHoldEdit)
// CLEANUP-IGNORE: The remainder of Annotation's field inventory cannot share registrations with Explore types.
MMLTK_REFLECT_FIELDS(AnnotationSidebarEdit)
// CLEANUP-IGNORE: These registrations identify distinct Annotation types; their projections already share reflection.
MMLTK_REFLECT_FIELDS(AnnotationObjectEdit)
MMLTK_REFLECT_FIELDS(AnnotationCategoryEdit)
MMLTK_REFLECT_FIELDS(AnnotationMoveObjectEdit)
MMLTK_REFLECT_FIELDS(
    AnnotationClassEdit)  // CLEANUP-IGNORE: Distinct canonical Annotation types require distinct reflection registrations.
MMLTK_REFLECT_FIELDS(AnnotationSelectedObjectEdit)
// CLEANUP-IGNORE: Annotation edit and publication types have their own schema identities, independent of Explore's registered types.
MMLTK_REFLECT_FIELDS(AnnotationSplineEdit)
MMLTK_REFLECT_FIELDS(AnnotationSplineHandleEdit)
MMLTK_REFLECT_FIELDS(AnnotationSkeletonEdit)
MMLTK_REFLECT_FIELDS(AnnotationSkeletonConnectionEdit)
MMLTK_REFLECT_FIELDS(AnnotationMaskCleanupEdit)
MMLTK_REFLECT_FIELDS(AnnotationMaskColorsEdit)
MMLTK_REFLECT_FIELDS(AnnotationSceneEdit)
MMLTK_REFLECT_FIELDS(AnnotationUndoEdit)
MMLTK_REFLECT_FIELDS(AnnotationRedoEdit)
MMLTK_REFLECT_FIELDS(AnnotationEdit)
MMLTK_REFLECT_FIELDS(AnnotationEditRequest)
MMLTK_REFLECT_FIELDS(AnnotationRenderedFacts)
MMLTK_REFLECT_FIELDS(AnnotationImageMetadata)
MMLTK_REFLECT_FIELDS(AnnotationSnapshot)
MMLTK_REFLECT_FIELDS(AnnotationChanged)
MMLTK_REFLECT_FIELDS(AnnotationFailed)
}  // namespace mmltk::controller
