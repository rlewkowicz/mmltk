#pragma once
#include "mmltk/frameworks/reflection/member_path.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "controller/presentation/visual/visual_source_projection.h"
#include "explore_render_facts.h"
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/workspace/annotation.h"
#include "backend/data/loading/data_loading_options.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "backend/imaging/explore/compiled_explore_export.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "common/system/numa_topology.h"
#include "controller/presentation/visual/visual_document.h"

namespace mmltk::controller {
class SettingsSystem;
/// Allows up to the annotation object limit for every visible gallery position.
inline constexpr std::size_t kExploreLabelCapacity =
    kExploreVisibleItemCapacity * contracts::kAnnotationObjectCapacity;
/// Limits native Explore processing to 64 workers.
inline constexpr std::size_t kExploreMaximumParallelism = 64U;
/// Uses available CPUs for zero and clamps requested workers to CPU and subsystem limits.
[[nodiscard]] std::size_t normalize_explore_parallelism(std::size_t requested);
/// Rejects empty CPU placement. Zero selects its CPU count, while explicit requests are clamped
/// only to one through 64.
[[nodiscard]] std::size_t normalize_explore_parallelism(
    std::size_t requested, const mmltk::common::system::ExecutionPlacement&);
/// Classifies operational failures separately from setup and transport availability.
enum class ExploreFailureKind : std::uint8_t {
  /// Indicates no outstanding Explore failure.
  None,
  /// Identifies a failed browsing or rendering operation.
  Operation,
  /// Reports failure before the image runtime became operational.
  RuntimeInitialization,
  /// Identifies an unavailable explicitly selected image transport.
  SelectedTransportUnavailable
};
/// Selects a step through the filtered detail order.
enum class ExploreNavigation : std::uint8_t {
  /// Moves back one image with wraparound at the beginning.
  Previous,
  /// Moves ahead one image with wraparound at the end.
  Next
};

/// Requests a compiled source with an initial square-card viewport.
struct ExploreOpen final {
  /// Specifies the first grid subject to device and item capacity.
  ExploreViewport viewport{};
  /// Provides the compiled dataset path within 4096 bytes.
  MMLTK_MAX_BYTES(4096U) std::string compiled_source;
  /// Identifies the dataset split, defaulting to a custom source.
  contracts::ExploreDatasetSource selection = contracts::ExploreDatasetSource::Custom;
};

/// Carries a replaceable gallery window request.
struct ExploreViewportUpdate final {
  /// Defines the requested row range and square-card grid.
  ExploreViewport viewport{};

  /// Checks square geometry before separate item and atlas capacity evaluation.
  [[nodiscard]] bool valid() const noexcept { return viewport.square_geometry(); }
};

/// Correlates a requested grid with its admission outcome.
struct ExploreViewportResult final {
  /// Echoes the original window before population-based clipping.
  ExploreViewportUpdate request{};
  /// Distinguishes acceptance from visible count and device extent refusals.
  ExploreViewportOutcome outcome = ExploreViewportOutcome::Ready;
};

/// Requests entry to detail mode for a visible image.
struct ExploreSelect final {
  /// Names a physical slot present in the visible filtered order.
  std::uint32_t compiled_index = 0U;
};

/// Requests relative movement from the current detail selection.
struct ExploreNavigate final {
  /// Chooses the adjacent image, defaulting to forward navigation.
  ExploreNavigation direction = ExploreNavigation::Next;
};

/// Changes whether image previews include configured GPU augmentations.
struct ExploreAugmentationUpdate final {
  /// Enables transformed previews when true and restores ordinary rendering otherwise.
  bool enabled = false;
};

/// Changes the detail view's dimension display preference.
struct ExploreDetailUpdate final {
  /// Requests the source dimensions for the selected compiled image.
  bool show_original_dimensions = false;
};

/// Associates tile readiness with a particular generation and atlas layout.
struct ExploreGalleryReadiness final {
  /// Distinguishes readiness from earlier gallery rendering requests.
  std::uint64_t generation = 0U;
  /// Maps readiness positions to physical image cards.
  ExploreAtlasLayout layout{};
  /// Marks displayable positions within the bounded visible grid.
  MMLTK_MAX_ITEMS(kExploreVisibleItemCapacity) std::vector<bool> slots {};
};

/// Freezes browsing and annotation facts corresponding to a retained rendered image.
struct ExploreImageMetadata final {
  /// Records the observation revision projected into this image metadata.
  std::uint64_t revision = 0U;
  /// Identifies the source and class catalog underlying these pixels.
  ExploreDatasetFacts dataset{};
  /// Supplies the order and visible slot mapping for the image.
  ExploreOrderFacts order{};
  // CLEANUP-IGNORE: Immutable completed-image metadata and mutable logical snapshots carry independently timed facts and different field
  // sets.
  /// Reports which atlas positions contain drawable results.
  ExploreGalleryReadiness gallery{};
  /// Describes the viewport used for this image publication.
  ExploreViewport viewport{};
  /// Records annotation visibility and label presentation preferences.
  ExploreOverlay overlay{};
  /// Carries dimension preferences associated with the detail view.
  ExploreDetailView detail{};
  /// Records transformation enablement and seed for this output.
  ExploreAugmentationPreview augmentation{};
  // CLEANUP-IGNORE: Logical state and completed-image metadata are distinct reflection roots; project_record derives their mapping while their revisions settle independently.
  /// Identifies whether the image represents an atlas or one selection.
  ExploreMode mode = ExploreMode::Gallery;
  /// Names the compiled slot shown in detail mode when present.
  std::optional<std::uint32_t> selected_image{};
  /// Identifies the completed image product including its clean pixel revision.
  VisualFrame frame{};
  /// Links rendered detail to the corresponding visual document resource.
  VisualDocumentFacts document{};
  /// Supplies the projected annotation geometry when an image document exists.
  contracts::AnnotationSceneContent scene{};
  /// Contains bounded display labels mapped to their originating dataset slots.
  MMLTK_MAX_ITEMS(kExploreLabelCapacity) std::vector<ExploreLabel> labels {};
};
/// Tracks asynchronous publication of a filtered compiled dataset selection.
enum class ExploreExportStatus : std::uint8_t {
  /// Indicates no dataset export has started.
  Idle,
  /// Reports an admitted export processing its frozen selection.
  Running,
  /// Indicates cancellation was accepted before the publication boundary.
  Cancelling,
  /// Confirms that the selected dataset was published.
  Succeeded,
  /// Reports completion without publishing any eligible output.
  Empty,
  /// Indicates that cancellation prevented dataset publication.
  Cancelled,
  /// Reports that the export terminated with a diagnostic.
  Failed
};

/// Combines backend progress with destination and controller publication status.
struct ExploreExportState final : backend::imaging::explore::ExploreExportProgress {
  /// Orders export updates independently of browsing revisions.
  std::uint64_t revision = 0U;
  /// Records the current export lifecycle or terminal disposition.
  ExploreExportStatus status = ExploreExportStatus::Idle;
  /// Counts matching source images in the admitted selection.
  std::uint32_t total = 0;
  /// Names the reserved dataset destination when an output run was created.
  MMLTK_MAX_PATH_BYTES std::string dataset_path;
  /// Preserves the export error within the configured diagnostic byte limit.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string failure;
};

namespace control {
/// Describes browsing preferences, demand progress and independent export activity.
struct ExploreSnapshot {
  /// Exposes progress of the separately running dataset publication.
  ExploreExportState dataset_export{};
  /// Orders control observations across browsing and rendering changes.
  std::uint64_t revision = 0U;
  /// Blocks new exclusive operations while an admitted operation settles.
  bool busy = false;
  /// Distinguishes replaceable work in progress from the retained product available for display.
  bool render_pending = false;
  /// Marks closure requested while active operations are being withdrawn.
  bool cancellation_requested = false;
  /// Indicates an available dataset and browsable image product.
  bool ready = false;
  /// Carries the current bounded operational diagnostic when present.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string failure {};
  /// Classifies the reported issue for recovery or transport selection.
  ExploreFailureKind failure_kind = ExploreFailureKind::None;
  /// Reports actual processing parallelism in workers.
  std::size_t nproc = 1U;
  /// Limits atlas width and height in device pixels.
  VisualExtent maximum_atlas_extent{};
  /// Summarizes the admitted compiled source and class interpretation.
  ExploreDatasetFacts dataset{};
  /// Reports filtered population, seed and bounded visible indices.
  ExploreOrderFacts order{};
  /// Links tile readiness to the current progressive rendering generation.
  ExploreGalleryReadiness gallery{};
  /// Specifies the row window constrained to the matching order.
  ExploreViewport viewport{};
  /// Pairs the last observed viewport request with its capacity outcome.
  std::optional<ExploreViewportResult> viewport_result{};
  /// Controls image membership and ordering across browsing and export.
  ExploreFilter filter{};
  /// Selects visible classes and annotation layers for the current view.
  ExploreOverlay overlay{};
  /// Tracks enabled image transformations and preview seed.
  ExploreAugmentationPreview augmentation{};
  /// Records whether to show source dimensions for selected images.
  ExploreDetailView detail{};
  /// Selects the active gallery or detail presentation.
  ExploreMode mode = ExploreMode::Gallery;
  /// Identifies the current detail image by physical compiled index.
  std::optional<std::uint32_t> selected_image{};
};
MMLTK_REFLECT_FIELDS(ExploreSnapshot)
}  // namespace control

/// Extends control observations with frame and annotation data for local consumers.
struct ExploreSnapshot final : control::ExploreSnapshot {
  /// Identifies the reduced control payload delivered by workspace events.
  using control_type = control::ExploreSnapshot;
  /// Names the completed output available for image borrowing.
  VisualFrame frame{};
  /// Identifies the associated document when supplied by the renderer.
  VisualDocumentFacts document{};
  /// Contains current annotation content projected from the image document.
  contracts::AnnotationSceneContent scene{};
  /// Projects labels for the visible compiled images within the configured capacity.
  MMLTK_MAX_ITEMS(kExploreLabelCapacity) std::vector<ExploreLabel> labels {};
};

/// Delivers updated Explore controls using latest-state event semantics.
struct MMLTK_EVENT(LatestState) ExploreChanged final {
  /// Supplies browsing controls independently of full image geometry.
  control::ExploreSnapshot snapshot{};
};

/// Reports the latest dataset export progress and disposition.
struct MMLTK_EVENT(LatestState) ExploreExportChanged final {
  /// Carries the export observation independently of browsing state.
  ExploreExportState snapshot{};
};

/// Signals a critical browsing or rendering failure.
struct MMLTK_EVENT(Critical) ExploreFailed final {
  /// Includes the control state retained or withdrawn after failure.
  control::ExploreSnapshot snapshot{};
  // CLEANUP-IGNORE: Explore failure fields and its direct source registration are canonical domain declarations, independent of Upscale.
  /// Describes the failed operation within the visual failure byte budget.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
  // CLEANUP-IGNORE: Explore source projection and direct input API retain their own canonical identity; execution is already shared.
};

/// Coordinates dataset browsing, progressive image rendering and independent selection export.
class ExploreSystem final : public VisualWorkspaceProducer<ExploreSystem> {
public:
  /// Accepts Explore mouse input only for the current workspace peer.
  MMLTK_INTERACTION() void Input(WorkspaceMouse);
  /// Updates the peer epoch authorized to supply Explore interactions.
  void SetInputPeer(std::uint64_t);
  /// Projects retained frame metadata at the matching observation revision.
  using visual_source =
      VisualSourceProjection<ExploreSnapshot, PresentationSourceKind::Explore,
                             mmltk::frameworks::reflection::member_path<&ExploreSnapshot::frame>,
                             mmltk::frameworks::reflection::member_path<&ExploreSnapshot::revision>,
                             ExploreImageMetadata>;
  /// Combines browse changes, export progress and critical failure notifications.
  using event_type = std::variant<ExploreChanged, ExploreExportChanged, ExploreFailed>;
  // CLEANUP-IGNORE: Explore construction retains its own generated system identity and runtime dependencies.
  /// Borrows settings and creates a visual worker with one through 64 processing lanes.
  ExploreSystem(SettingsSystem&, VisualDeviceSettings, std::size_t nproc, VisualRuntimeFactory,
                SystemEventSink<event_type> = {}, VisualDiagnosticSink = {});
  /// Disconnects gallery callbacks and joins outstanding image and export work.
  ~ExploreSystem();
  /// Admits a compiled dataset and initial grid while the controller is idle.
  /// @return Initial browsing state. Gallery images can become ready independently.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot Open(ExploreOpen);
  /// Replaces pending viewport demand or reports a grid capacity refusal.
  MMLTK_INTERACTION(.replaceable = true) void UpdateViewport(ExploreViewportUpdate);
  // CLEANUP-IGNORE: Interaction-generation observation is not part of the later reflected intent sequence.
  /// Returns the current demand generation, which may revert to a committed gallery after
  /// cancellation.
  [[nodiscard]] std::uint64_t LastInteractionGeneration() const;
  /// Rebuilds the filtered order when needed and applies the requested overlay.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot UpdateFilter(ExploreFilterUpdate);
  /// Updates valid class visibility, reusing pixels for presentation-only changes.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot UpdateOverlay(ExploreOverlay);
  // CLEANUP-IGNORE: Reroll is an independently identified reflected domain endpoint.
  /// Requests a new order seed and requires shuffled browsing.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot Reroll();
  /// Persists augmentation enablement and schedules transformed rendering when ready.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot UpdateAugmentation(ExploreAugmentationUpdate);
  /// Advances the transformation seed only while augmentation preview is enabled.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot RerollAugmentation();
  /// Updates original-dimension presentation on retained images without changing native pixels.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot UpdateDetail(ExploreDetailUpdate);
  /// Requests detail for an image in the current visible filtered order.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot Select(ExploreSelect);
  /// Moves one step through the filtered order from a selected detail image.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot Navigate(ExploreNavigate);
  /// Returns display demand to the gallery and clears the detail selection.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot CloseDetail();
  // CLEANUP-IGNORE: Stop is an independently identified Explore endpoint on the sealed facade.
  /// Freezes the committed selection and requires a destination, visible classes and annotation
  /// types.
  MMLTK_INTENT [[nodiscard]] ExploreExportState StartExport();
  /// Requests cancellation until final publication begins and returns the observed export state.
  MMLTK_INTENT [[nodiscard]] ExploreExportState CancelExport();
  /// Invalidates demand and begins asynchronous unload after cancelling eligible export work.
  MMLTK_INTENT [[nodiscard]] ExploreSnapshot Stop() noexcept;
  /// Reconciles device, loading and active augmentation changes with the open dataset.
  void ExecutionSettingsChanged() noexcept;
  /// Stops workers and releases retained products after export and image activity settle.
  void Shutdown() noexcept;
  /// Returns a synchronized copy of current browsing and export observations.
  MMLTK_SNAPSHOT(contracts::kAnnotationUiStateByteBudget)
  [[nodiscard]] ExploreSnapshot snapshot() const;
  /// Reports retained source identity and the revision through which products were withdrawn.
  [[nodiscard]] VisualSourceObservation ObserveSource() const;
  /// Visits immutable metadata for an exact current observation and returns visitor acceptance.
  [[nodiscard]] bool VisitImageMetadata(const VisualSourceObservation&,
                                        std::function_ref<bool(const ExploreImageMetadata&)>) const;
  /// Copies metadata for a retained detail or gallery frame when available.
  [[nodiscard]] std::optional<ExploreImageMetadata> ImageSnapshot(const VisualFrame&) const;
  /// Borrows only the current image matching the ready controller state.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
  /// Returns an empty borrow for an unavailable or mismatched detail frame and throws if matching
  /// metadata cannot be projected.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;

private:
  friend class VisualWorkspaceProducer<ExploreSystem>;
  /// Provides the visual workspace producer with the Explore runtime owner.
  [[nodiscard]] detail::VisualRuntimeOwner& WorkspaceOwner() const noexcept;
  class Impl;
  /// Owns the admission, rendering and export state for this workspace.
  std::unique_ptr<Impl> impl_;
};
class ExploreAcceptanceGate;

/// Sets native dataset, loading, diagnostic and integration dependencies.
struct ExploreNativeConfiguration final {
  /// Caps compiled source admission at one million images by default.
  std::size_t image_limit = 1'000'000U;
  /// Controls native source loading and transport selection.
  mmltk::backend::data::DataLoadingOptions loading{};
  /// Shares optional integration gates with physical readers and render operations.
  std::shared_ptr<ExploreAcceptanceGate> acceptance{};
  /// Receives optional source, storage and rendering observations.
  VisualDiagnosticSink diagnostics{};
};

/// Builds a native renderer factory and rejects conflicting device or CPU placement.
[[nodiscard]] VisualRuntimeFactory make_native_explore_runtime_factory(
    VisualDeviceSettings, std::size_t,
    // CLEANUP-IGNORE: This native factory and canonical Explore registrations do not duplicate provider schemas.
    ExploreNativeConfiguration,
    std::optional<mmltk::frameworks::gpu::DeviceExecution> execution = {});
// CLEANUP-IGNORE: Explore's separately identified canonical types are not Annotation's reflection declarations.
MMLTK_REFLECT_ENUM(ExploreFailureKind)
MMLTK_REFLECT_ENUM(ExploreNavigation)
MMLTK_REFLECT_FIELDS(ExploreOpen)
MMLTK_REFLECT_FIELDS(ExploreViewportUpdate)
MMLTK_REFLECT_FIELDS(ExploreViewportResult)
MMLTK_REFLECT_FIELDS(ExploreSelect)
MMLTK_REFLECT_FIELDS(ExploreNavigate)
MMLTK_REFLECT_FIELDS(ExploreAugmentationUpdate)
MMLTK_REFLECT_FIELDS(ExploreDetailUpdate)
MMLTK_REFLECT_FIELDS(ExploreGalleryReadiness)
MMLTK_REFLECT_FIELDS(ExploreImageMetadata)
MMLTK_REFLECT_ENUM(ExploreExportStatus)
MMLTK_REFLECT_FIELDS(ExploreExportState)
MMLTK_REFLECT_FIELDS(ExploreSnapshot)
MMLTK_REFLECT_FIELDS(ExploreChanged)
MMLTK_REFLECT_FIELDS(ExploreExportChanged)
MMLTK_REFLECT_FIELDS(ExploreFailed)
}  // namespace mmltk::controller
