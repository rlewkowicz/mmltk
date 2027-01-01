#pragma once
#include "mmltk/frameworks/reflection/member_path.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "backend/data/catalog/class_catalog.h"
#include "backend/imaging/resample/image_resize.h"
#include "backend/media/capture/video_device_inventory.h"
#include "backend/media/live/ingress/live_capture.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_collection_state.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/decision/live_detection_completion.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/media/live/live_sample_settings.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "controller/contracts/model/model.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/presentation/visual/visual_source_projection.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/presentation/visual/visual_training_document.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "live_image_metadata.h"
#include "live_input.h"
#include "analysis/live_model_selection.h"

namespace mmltk::backend::media::live {
class LiveAnalysisProduct;
class LiveSampleCollector;
struct ManualOverlayDocumentSnapshot;
}  // namespace mmltk::backend::media::live

namespace mmltk::controller {
namespace contracts {
struct LiveSaveSelection;
}
class SettingsSystem;
class ModelSystem;
class DatasetSystem;
/// Exposes capture identity, mode and geometry to Live snapshot readers.
using backend::media::live::LiveCaptureFacts;
/// Distinguishes capture processing from crop editing in controller state.
using backend::media::live::LiveCaptureMode;
/// Represents a proposed capture layout submitted to the processing source.
using backend::media::live::LiveCrop;
/// Communicates backend model preparation and admission state to Live clients.
using backend::media::live::LiveModelPhase;

/// Configures native capture dependencies, queue capacities and optional integration hooks.
struct LiveNativeConfiguration final {
  /// Delays a normally admitted manual frame read beyond history advancement without granting
  /// admission.
  std::shared_ptr<const backend::media::live::ManualOverlayDocumentSnapshot>
      retained_reader_document{};
  /// Identifies the session bus used to negotiate screen capture.
  std::string screen_bus_address{};
  /// Roots video node discovery and validation, defaulting to the device directory.
  std::filesystem::path video_device_directory{"/dev"};
  /// Supplies device operations for camera discovery and capture.
  mmltk::backend::media::capture::CaptureDeviceApi capture_api{};
  /// Obtains graphics resources needed by the selected capture path.
  std::function<frameworks::gpu::CaptureGraphics()> graphics_session{};
  /// Keeps associated capture resources alive with the native configuration.
  std::shared_ptr<void> capture_custody{};
  /// Defaults the requested camera width to 1920 pixels.
  std::uint32_t capture_width = 1920U;
  /// Defaults the requested camera height to 1080 pixels.
  std::uint32_t capture_height = 1080U;
  /// Requests four V4L2 capture buffers by default.
  std::uint32_t capture_buffers = 4U;
  /// Identifies capture originating from a fixture for source qualification.
  bool fixture_origin{};
  /// Shares compiled policy resolution across capture, display and assist sampling.
  std::shared_ptr<backend::media::live::LivePolicyCompiler> policies =
      std::make_shared<backend::media::live::LivePolicyCompiler>();
  /// Reserves three ingress entries by default for incoming capture work.
  std::uint32_t ingress_slots = 3U;
  /// Controls delayed reader history depth, with interactive capture retaining only the latest
  /// input.
  std::uint32_t raw_history_slots = 3U;
  /// Budgets concurrent analysis entries, defaulting to two.
  std::uint32_t analysis_slots = 2U;
  /// Allows three composite outputs in the producer by default.
  std::uint32_t composite_slots = 3U;
  /// Reserves two entries for manual overlays by default.
  std::uint32_t manual_overlay_slots = 2U;
  /// Caps manual overlay instances at 256 by default.
  std::uint32_t maximum_manual_instances = 256U;
  /// Shares the controller-installed sample collector with the media pipeline.
  std::shared_ptr<backend::media::live::LiveSampleCollector> samples{};
  /// Receives completed detections from the configured media plane.
  backend::media::live::LiveDetectionCallback detection_completed{};
};
struct LivePublishedSample;

/// Pins one image allocation together with its immutable analysis until the read is released.
class LiveAnalysisRead final {
public:
  /// Creates an empty read holding no receiver capacity.
  LiveAnalysisRead() noexcept = default;
  /// Transfers the sample and image borrow to the destination read.
  LiveAnalysisRead(LiveAnalysisRead&&) noexcept = default;
  /// Replaces the current borrow with both resources from the incoming read.
  LiveAnalysisRead& operator=(LiveAnalysisRead&&) noexcept = default;
  /// Requires a valid image and a retained analysis ready for reading.
  [[nodiscard]] bool valid() const noexcept;
  /// Returns the retained presentation identity or an empty frame for an absent sample.
  [[nodiscard]] const VisualFrame& frame() const noexcept;
  /// Borrows the optional admitted model associated with these pixels.
  [[nodiscard]] const std::optional<LiveReadyModel>& model() const noexcept;
  /// Exposes the retained decision selection when supplied by the sample.
  [[nodiscard]] const std::shared_ptr<const backend::media::live::LiveFrameDecisions>& selection()
      const noexcept;
  /// Borrows the product for the lifetime of a valid read.
  [[nodiscard]] const backend::media::live::LiveAnalysisProduct& analysis() const;

  /// Provides access to image planes while keeping the matching sample pinned.
  [[nodiscard]] const mmltk::frameworks::gpu::BorrowedImageProductReadView& image() const noexcept {
    return image_;
  }

private:
  /// Requires selected decisions and a detection completion matching the admitted model generation.
  [[nodiscard]] bool TrainingAvailable() const noexcept;
  /// Moves valid pixels into a document read, returns empty for an invalid read and throws for
  /// absent document identity or unencodable metadata.
  [[nodiscard]] VisualDocumentRead TakeDocument() &&;
  /// Combines a retained publication with its verified image borrow.
  LiveAnalysisRead(std::shared_ptr<const LivePublishedSample>,
                   frameworks::gpu::BorrowedImageProductReadView) noexcept;
  /// Prevents reuse of the analysis and selection underlying this read.
  std::shared_ptr<const LivePublishedSample> sample_;
  /// Pins the matching GPU image allocation through the borrow.
  mmltk::frameworks::gpu::BorrowedImageProductReadView image_;
  friend class LiveSystem;
};

/// Exposes policy settings and edit revisions together with the sampled policy.
using backend::media::live::LivePolicyRead;
/// Describes whether the requested training image geometry can be used.
enum class LiveSaveGeometryPhase : std::uint8_t {
  /// Awaits resolution of the dataset or a committed capture crop.
  Pending,
  /// Provides validated dimensions and a resolved resize mode.
  Ready,
  /// Indicates that the selection cannot supply valid save geometry.
  Failed
};

/// Reports how a capture will be resized for the selected training destination.
struct LiveSaveGeometry final {
  /// Starts pending until the save selection has been evaluated.
  LiveSaveGeometryPhase phase = LiveSaveGeometryPhase::Pending;
  /// Identifies the compiled source considered for matching dataset geometry.
  contracts::ExploreSourceFact source{};
  /// Records whether the compiled dataset was explicitly selected.
  bool explicit_bin = false;
  /// Reports existing dataset dimensions in pixels when inspection succeeds.
  std::optional<VisualExtent> bin_extent{};
  /// Chooses the source of output dimensions, defaulting to dataset matching.
  backend::media::live::LiveSaveSize size = backend::media::live::LiveSaveSize::MatchDataset;
  /// Holds the resolved target width and height in pixels.
  VisualExtent extent{};
  /// Selects the resampling layout, defaulting to letterboxing.
  backend::imaging::resample::ImageResizeMode resize =
      backend::imaging::resample::ImageResizeMode::Letterbox;
  /// Carries a bounded failure, waiting reason or optional inspection warning.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail {};

  /// Reports whether the resolved target can be used for saving.
  [[nodiscard]] bool Ready() const noexcept { return phase == LiveSaveGeometryPhase::Ready; }
};
MMLTK_REFLECT_ENUM(LiveSaveGeometryPhase)
MMLTK_REFLECT_FIELDS(LiveSaveGeometry)

/// Summarizes a revision of the class catalog without copying its rows.
struct LiveCatalogFact final {
  /// Guards paginated reads against class changes between requests.
  std::uint64_t revision{};
  /// Distinguishes resolved foreground classes from raw model output slots.
  backend::data::catalog::ClassReferenceDomain domain =
      backend::data::catalog::ClassReferenceDomain::RawOutputSlot;
  /// Bounds the zero-based row index accepted for this revision.
  std::uint32_t rows{};
  /// Explains any class mapping restriction that prevents training export.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string save_error {};
};

/// Addresses one page of a class schema at a specific revision.
struct LiveCatalogCursor final {
  /// Selects a current or held catalog and rejects expired revisions.
  std::uint64_t revision{};
  /// Identifies the zero-based class entry to inspect.
  std::uint32_t row{};
  /// Starts at zero or a multiple of 16 below the longest schema column.
  std::uint32_t offset{};
};

/// Returns one catalog row or a bounded slice of its joint schema.
struct LiveCatalogPage final {
  /// Identifies the row and schema offset served by this reply.
  LiveCatalogCursor cursor{};
  /// Marks model slots resolving the class name by zero-based bit position.
  std::uint32_t slot_mask{};
  /// Advances within the schema or to the next row until exhausted.
  std::optional<LiveCatalogCursor> next{};
  /// Identifies the foreground class when a catalog resolves the row.
  std::optional<backend::media::live::LiveClassKey> key{};
  /// Offers a display color for resolved foreground classes.
  std::optional<contracts::AnnotationColor> color{};
  /// Contains at most 16 elements from each keypoint schema column.
  backend::data::catalog::ClassKeypointSchema schema{};
};
/// Tracks how the displayed image follows the capture stream.
enum class LiveHoldPhase : std::uint8_t {
  /// Displays successive incoming products as they become available.
  Following,
  /// Arms capture to retain the next eligible analysis.
  Next,
  /// Keeps one selected detection available through display and policy changes.
  Held
};

/// Chooses an existing displayed analysis or arms a future selection.
struct LiveHoldRequest final {
  /// Requests that exact available frame, or the next eligible sample when absent.
  std::optional<VisualFrame> frame;
};

/// Binds an assist preview to a policy edit and image selection.
struct LivePreviewRequest final {
  /// Names the selected held frame for exact preview matching.
  VisualFrame frame{};
  /// Rejects preview requests for a superseded policy revision.
  std::uint64_t edit_revision{};
  /// Describes the assist overlay to render on the selected view.
  backend::media::live::LiveAssistPreview preview{};
  /// Verifies the spatial mapping when previewing following images.
  backend::media::live::LiveSpatialBinding binding{};
};
MMLTK_REFLECT_FIELDS(LivePreviewRequest)
MMLTK_REFLECT_FIELDS(LiveCatalogFact)
MMLTK_REFLECT_FIELDS(LiveCatalogCursor)
MMLTK_REFLECT_FIELDS(LiveCatalogPage)
MMLTK_REFLECT_ENUM(LiveHoldPhase)
MMLTK_REFLECT_FIELDS(LiveHoldRequest)

/// Provides transient progress and performance observations for a Live session.
struct MMLTK_EVENT(Transient) LiveTelemetry {
  /// Sets the control reporting interval to 100 million nanoseconds.
  static constexpr std::uint64_t control_interval_ns = 100'000'000U;
  /// Orders observations including transient updates between control changes.
  std::uint64_t revision{};
  /// Associates observations with the corresponding control state revision.
  std::uint64_t lifecycle_revision{};
  /// Counts completed frames reported by the capture controller.
  std::uint64_t completed_frames{};
  /// Combines producer work and receiver presentation timing observations.
  backend::media::live::LivePerformance performance{};
};
MMLTK_REFLECT_FIELDS(LiveTelemetry)

/// Pairs output identity with telemetry from the same publication.
struct LiveOutputObservation : LiveTelemetry {
  /// Identifies the image revision exposed by this observation.
  VisualFrame frame{};
  /// Provides the document identity corresponding to the observed frame.
  VisualDocumentFacts document{};
};
MMLTK_REFLECT_FIELDS(LiveOutputObservation)
/// Carries peer presentation times back to receiver timing accounting.
using backend::media::live::LivePresentationFeedback;
/// Budgets 320 KiB for three 64 KiB layouts plus model and control state. The remaining 128 KiB
/// covers four slot reports, the model selection and Live controls.
inline constexpr std::size_t kLiveSnapshotByteBudget = 320U * 1024U;

/// Reports preparation and admission independently for one model slot.
struct LiveSlotStatus final {
  /// Identifies the zero-based analysis slot associated with this status.
  std::uint32_t slot{};
  /// Starts disabled and tracks preparation through admission or failure.
  LiveModelPhase phase = LiveModelPhase::Disabled;
  /// Exposes model loading progress for this slot.
  contracts::ModelProgress progress{};
  /// Preserves the slot failure within the visual diagnostic byte limit.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string error {};
  /// Describes the model installed for this slot when available.
  std::optional<LiveReadyModel> admitted_model{};
};
MMLTK_REFLECT_FIELDS(LiveSlotStatus)

namespace control {
/// Combines Live capture controls, model admission, review selection and collection state.
struct LiveSnapshot : LiveTelemetry {
  /// Remains true through requested cancellation until capture has settled.
  bool running = false;
  /// Distinguishes pending shutdown from a run accepting more commands.
  bool cancellation_requested = false;
  /// Reports negotiated source geometry, current crop and editing status.
  LiveCaptureFacts capture{};
  /// Summarizes preparation of the selected model configuration.
  LiveModelPhase model_phase = LiveModelPhase::Disabled;
  /// Exposes the representative model preparation progress to control readers.
  contracts::ModelProgress model_progress{};
  /// Identifies the admitted model used for current processing when available.
  std::optional<LiveReadyModel> admitted_model{};
  /// Provides bounded per-slot status for the configured model selections.
  MMLTK_MAX_ITEMS(backend::media::live::kLiveModelSlots) std::vector<LiveSlotStatus> model_slots {};
  /// Advertises the current class domain and revision for paginated reads.
  LiveCatalogFact catalog{};
  /// Reports the current training target and whether it can be resolved.
  LiveSaveGeometry save_geometry{};
  /// Shows collection progress and outstanding sample processing.
  backend::media::live::LiveCollectionState collection{};
  /// Selects following, pending selection or inspection of a retained sample.
  LiveHoldPhase hold = LiveHoldPhase::Following;
  /// Identifies the frame pinned for held analysis when available.
  std::optional<VisualFrame> held_frame;
  /// Keeps a stable nonzero selection identity across held preview redraws.
  std::uint64_t held_selection{};
  /// Retains class meaning for the selected detection independently of later admissions.
  std::optional<LiveCatalogFact> held_catalog;
  /// Records the requested rendering of the active Live selection.
  backend::media::live::LiveViewRequest view{};
  /// Explains why the requested view failed within the diagnostic byte budget.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string view_failure;
  /// Prevents another assist click while the current one is in flight.
  bool assist_pending{};
  /// Reports the most recent completed sampling request for this selection.
  std::optional<LiveAssistClickResult> assist_result;
  /// Marks an unsettled crop command that only cancellation may supersede.
  bool crop_pending = false;
  /// Orders changes to effective policy including uncommitted preview edits.
  std::uint64_t policy_revision{};
};
MMLTK_REFLECT_FIELDS(LiveSnapshot)
}  // namespace control

/// Extends control state with the exact image and document exposed to presentation.
struct LiveSnapshot final : control::LiveSnapshot {
  /// Identifies the control payload shared with lifecycle events.
  using control_type = control::LiveSnapshot;
  /// Names the currently presented Live image including its resource revisions.
  VisualFrame frame{};
  /// Links the displayed output to its published document facts.
  VisualDocumentFacts document{};

  /// Extracts telemetry and image identity as an output observation.
  [[nodiscard]] LiveOutputObservation output() const {
    return {static_cast<const LiveTelemetry&>(*this), frame, document};
  }

  /// Replaces observed telemetry and image facts while preserving control fields.
  void InstallOutput(const LiveOutputObservation& observed) {
    static_cast<LiveTelemetry&>(*this) = observed;
    frame = observed.frame;
    document = observed.document;
  }
};

/// Delivers a collection revision independently of larger Live snapshots.
struct MMLTK_EVENT(Critical) LiveCollectionChanged final {
  /// Carries the collector state whose event delivery is being acknowledged.
  backend::media::live::LiveCollectionState collection{};
};
MMLTK_REFLECT_FIELDS(LiveCollectionChanged)

/// Signals a critical change in the capture or review controls.
struct MMLTK_EVENT(Critical) LiveChanged final {
  /// Supplies updated control state without copying the full image observation.
  control::LiveSnapshot snapshot{};
};

/// Reports a Live operation failure together with the resulting controls.
struct MMLTK_EVENT(Critical) LiveFailed final {
  /// Preserves the control state associated with the failure notification.
  control::LiveSnapshot snapshot{};
  /// Describes the failed operation within the visual failure byte limit.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
};

/// Reports discovery requests and completed camera inventories.
struct MMLTK_EVENT(Critical) LiveVideoDevicesChanged final {
  /// Orders discovery starts and results independently of frame revisions.
  std::uint64_t revision{};
  /// Distinguishes an outstanding discovery pass from a completed inventory.
  bool refreshing{};
  /// Includes discovered video nodes and any scan error.
  backend::media::capture::VideoDeviceInventory inventory{};
};

/// Builds a device-specific image runtime sharing the controller revision sequence.
using LiveRuntimeFactory =
    std::function<std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime>(
        VisualDeviceSettings, const LiveNativeConfiguration&,
        std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>)>;
// CLEANUP-IGNORE: Live runtime construction, input endpoint, and source projection are independent canonical domain declarations.
/// Creates a primary-context receiver with space for borrowed, committed, preview and replacement
/// images.
[[nodiscard]] std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime> make_native_live_runtime(
    VisualDeviceSettings, const LiveNativeConfiguration&,
    std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>);

/// Coordinates Live capture, review, policy edits and training collection for a visual workspace.
class LiveSystem final : public VisualWorkspaceProducer<LiveSystem> {
public:
  /// Routes peer mouse input to Live while its workspace worker is available.
  MMLTK_INTERACTION() void Input(WorkspaceMouse);
  /// Updates timing only for the active peer and running capture.
  MMLTK_INTERACTION() void ObservePresentation(LivePresentationFeedback);
  /// Invalidates prior offers, retires peer timing and clears assist drafts on peer change.
  /// Disconnecting can also cancel a crop edit.
  void SetInputPeer(std::uint64_t);
  /// Schedules application settings refresh without propagating failures to the notifier.
  void SettingsChanged() noexcept;
  /// Projects Live frame identity, revision and metadata into workspace presentation.
  using visual_source = VisualSourceProjection<
      LiveSnapshot, PresentationSourceKind::Live,
      mmltk::frameworks::reflection::member_path<&LiveSnapshot::frame>,
      mmltk::frameworks::reflection::member_path<&LiveSnapshot::frame, &VisualFrame::revision>,
      LiveImageMetadata>;
  /// Uses transient Live telemetry for progress delivery.
  using progress_type = LiveTelemetry;
  /// Enumerates output, progress, control, failure, discovery and collection events.
  using event_type = std::variant<LiveOutputObservation, LiveTelemetry, LiveChanged, LiveFailed,
                                  LiveVideoDevicesChanged, LiveCollectionChanged>;
  /// Creates the worker and borrows supplied application services through shutdown.
  LiveSystem(VisualDeviceSettings, LiveRuntimeFactory, SystemEventSink<event_type> = {},
             VisualDiagnosticSink = {}, SettingsSystem* = nullptr, ModelSystem* = nullptr,
             LiveNativeConfiguration = {}, DatasetSystem* = nullptr);
  /// Settles capture and joins background workers before releasing controller state.
  ~LiveSystem();
  /// Requests idle camera discovery, reusing current state during capture or an existing scan.
  MMLTK_INTENT [[nodiscard]] LiveVideoDevicesChanged RefreshVideoDevices();
  /// Schedules one run with a positive rate denominator and camera dimensions within capacity. The
  /// returned snapshot precedes asynchronous source startup.
  /// @return A snapshot of the admitted run. Capture may still be starting.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot Start(LiveStart);
  /// Previews, publishes or cancels a versioned policy mutation and rejects stale drafts.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot EditPolicy(backend::media::live::LivePolicyEdit);
  /// Returns installed policy with any compatible preview and current edit revision.
  [[nodiscard]] LivePolicyRead EffectivePolicy() const;
  /// Evaluates capture and dataset preferences, returning a phase and diagnostic on refusal.
  [[nodiscard]] LiveSaveGeometry ResolveSaveGeometry(const contracts::LiveSaveSelection&) const;
  /// Reads up to 16 elements per column. Expired revisions are busy and invalid rows or offsets are
  /// rejected.
  MMLTK_INTENT [[nodiscard]] LiveCatalogPage ReadCatalog(LiveCatalogCursor) const;
  /// Schedules collection for processing capture with settings and an admitted model.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot StartCollection();
  /// Withdraws a pending collection start and asks the collector to stop.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot StopCollection();
  /// Submits the original crop and masks for a matching, complete inference. Rejects expired reads,
  /// incompatible learning crops and collector contention.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot Keep(VisualFrame);
  /// Looks up a retained detection in the collector, returning empty for invalid reads.
  [[nodiscard]] std::optional<backend::media::live::LiveSampleIdentity> SavedIdentity(
      const LiveAnalysisRead&) const;
  /// Pins the current analysis or a retained offer with matching capture and model generation.
  /// Omitting the frame arms the next selection.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot Hold(LiveHoldRequest);
  /// Releases the current selection and resumes following incoming frames.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot Resume();
  /// Matches held previews by exact frame and following previews by spatial binding. An outdated
  /// selection or edit revision raises a busy error.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot PreviewAssist(LivePreviewRequest);
  /// Queues one asynchronous pick against retained pixels and rejects stale or concurrent requests.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot AssistClick(LiveAssistClick);
  /// Requests entry into crop editing on an active source.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot BeginCropEdit();
  /// Queues a validated crop layout and reserves settings for its routes.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot ApplyCrop(LiveCrop);
  /// Requests restoration of the previous layout for the specified geometry identity.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot UndoCrop(backend::media::live::LiveGeometryIdentity);
  /// Withdraws a pending correction or requests cancellation of crop editing.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot CancelCropEdit();
  // CLEANUP-IGNORE: Live Stop is a distinct reflected endpoint with Live-specific cancellation semantics.
  /// Requests cancellation and returns without waiting for capture settlement.
  MMLTK_INTENT [[nodiscard]] LiveSnapshot Stop() noexcept;
  /// Waits after Stop for capture to finish even if presentation still owns image reads.
  void WaitForCaptureStop() noexcept;
  /// Stops discovery and collection, drains capture and retires receiver resources.
  void Shutdown() noexcept;
  // CLEANUP-IGNORE: The Live snapshot and adjacent read API belong to this sealed domain, with shared execution in VisualRuntimeOwner.
  /// Copies the current Live state with a refreshed collection observation.
  MMLTK_SNAPSHOT(kLiveSnapshotByteBudget) [[nodiscard]] LiveSnapshot snapshot() const;
  /// Samples workspace source identity and frame state under the controller lock.
  [[nodiscard]] VisualSourceObservation ObserveSource() const;
  /// Copies metadata for an available preview or retained image, otherwise returning empty.
  [[nodiscard]] std::optional<LiveImageMetadata> ImageSnapshot(const VisualFrame&) const;
  /// Visits matching metadata outside the state lock and retains eligible successful offers for
  /// Hold.
  [[nodiscard]] bool VisitImageMetadata(const VisualFrame&,
                                        std::function_ref<bool(const LiveImageMetadata&)>) const;
  /// Borrows the image and corresponding materialized scene when analysis remains available.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;
  /// Returns the exact document when available. Only a complete held selection gains a
  /// materializer, which requires the same nonzero hold identity.
  [[nodiscard]] VisualTrainingDocumentRead BorrowHeldTrainingDocument(const VisualFrame&) const;
  /// Borrows only the runtime image matching the current presentation frame.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
  /// Retains matching pixels and analysis together or returns an empty read on expiry.
  [[nodiscard]] LiveAnalysisRead ReadAnalysis(const VisualFrame&) const;

private:
  friend class VisualWorkspaceProducer<LiveSystem>;
  /// Provides the visual producer with its image execution and retirement owner.
  [[nodiscard]] detail::VisualRuntimeOwner& WorkspaceOwner() const noexcept;
  class Impl;
  /// Owns the controller state and workers until subsystem destruction.
  std::unique_ptr<Impl> impl_;
};
MMLTK_REFLECT_FIELDS(LiveVideoDevicesChanged)
MMLTK_REFLECT_FIELDS(LiveSnapshot)
MMLTK_REFLECT_FIELDS(LiveChanged)
MMLTK_REFLECT_FIELDS(LiveFailed)
}  // namespace mmltk::controller
