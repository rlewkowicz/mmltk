#pragma once
#include "src/backend/media/live/manual_overlay_document.h"
#include "src/backend/media/live/live_detection_completion.h"
#include "src/backend/media/live/live_collection_state.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/backend/media/live/live_analysis_product.h"
#include "src/backend/media/live/live_frame_id.h"
#include "src/controller/contracts/annotation.h"
#include "src/controller/contracts/workspace_input.h"
#include "src/controller/contracts/model.h"
#include "src/controller/contracts/explore_filter.h"
#include "src/backend/media/live/live_decision.h"
#include "src/backend/media/live/live_sample_settings.h"
#include "live_model_selection.h"
#include "src/backend/media/live/live_types.h"
#include "src/backend/ml/runtime/analysis_shape.h"
#include "src/frameworks/gpu/runtime/system_image_runtime.h"
#include "src/controller/presentation/visual_source_projection.h"
#include "src/controller/presentation/visual_document.h"
#include "src/controller/presentation/visual_training_document.h"
#include <chrono>
#include <exception>
#include <cstdint>
#include <functional>
#include <vector>
#include "src/backend/media/capture/status.h"
#include "src/backend/media/capture/capture_selection.h"
#include "src/backend/media/capture/source_rate.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/imaging/resample/image_resize.h"
#include "src/backend/media/live/live_capture.h"
#include "src/backend/media/capture/video_device_inventory.h"
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <variant>
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/presentation/visual_system_types.h"
#include "src/controller/presentation/visual_runtime.h"
#include "src/controller/presentation/visual_diagnostics.h"
#include "src/frameworks/gpu/image/image_types.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/runtime/system_image_model.h"
namespace mmltk::backend::media::live {
class LiveSampleCollector;
}
namespace mmltk::controller {
namespace contracts {
struct LiveSaveSelection;
}
class SettingsSystem;
class ModelSystem;
class DatasetSystem;
struct LiveAnalysisConfiguration;
using backend::media::live::LiveCaptureFacts;
using backend::media::live::LiveCaptureMode;
using backend::media::live::LiveCrop;
using backend::media::live::LiveCropCommand;
using backend::media::live::LiveFrameGeometry;
using backend::media::live::LiveFrameId;
using backend::media::live::LiveModelPhase;
using backend::media::live::LiveModelState;
using backend::media::live::LiveOutputGeometry;
using backend::media::live::LiveSource;
struct LiveStart {
 LiveSource source = LiveSource::Screen;
 // An empty camera extent selects the native capture configuration; screen geometry comes from its stream.
 VisualExtent extent{};
 backend::media::capture::SourceRate rate_cap{};
};
struct LiveCaptureStart final : LiveStart {
 std::string video_device_path;
 VisualExtent preferred_crop = backend::media::live::kDefaultLiveCrop;
 std::vector<backend::media::live::LiveCropPlacement> crop_placements{};
 backend::media::capture::CaptureSelection selection{};
 std::shared_ptr<frameworks::gpu::CaptureQualification> qualification{};
};
struct LiveNativeConfiguration final {
 // An integration reader may consume one normally acquired manual frame
 // after the configured history has advanced. It has no admission authority.
 std::shared_ptr<const backend::media::live::ManualOverlayDocumentSnapshot> retained_reader_document{};
 std::string screen_bus_address{};
 std::filesystem::path video_device_directory{"/dev"};
 mmltk::backend::media::capture::CaptureDeviceApi capture_api{};
 std::function<frameworks::gpu::CaptureGraphics()> graphics_session{};
 std::shared_ptr<void> capture_custody{};
 std::uint32_t capture_width = 1920U;
 std::uint32_t capture_height = 1080U;
 std::uint32_t capture_buffers = 4U;
 bool fixture_origin{};
 std::shared_ptr<backend::media::live::LivePolicyCompiler> policies = std::make_shared<backend::media::live::LivePolicyCompiler>();
 std::uint32_t ingress_slots = 3U;
 std::uint32_t raw_history_slots = 3U;
 std::uint32_t analysis_slots = 2U;
 std::uint32_t composite_slots = 3U;
 std::uint32_t manual_overlay_slots = 2U;
 std::uint32_t maximum_manual_instances = 256U;
 std::shared_ptr<backend::media::live::LiveSampleCollector> samples{};
 backend::media::live::LiveDetectionCallback detection_completed{};
};
struct LiveStopResult final {
 backend::media::capture::Status operation{};
 backend::media::capture::Status retirement{};
};
struct LiveAssistClick;
struct LiveAssistClickResult;
class LiveAlgorithm : public mmltk::frameworks::gpu::SystemImageModel {
public:
 // Native receiver capacity includes the next unpublished output.
 static constexpr std::uint32_t kReceiverSlots = 5;
 ~LiveAlgorithm() override = default;
 void Start(const LiveCaptureStart&, std::shared_ptr<const LiveAnalysisConfiguration>, std::stop_token);
 [[nodiscard]] const LiveStopResult& Stop() noexcept;
 virtual void SetRateCap(backend::media::capture::SourceRate) = 0;
 virtual void RenderHeld(frameworks::gpu::SystemImageRuntime&, frameworks::gpu::SystemImageRuntime::OutputCandidate&, const backend::media::live::LiveAnalysisProduct&,
  backend::media::live::LiveAnalysisProduct&, std::shared_ptr<const backend::media::live::LivePolicyRead>, backend::media::live::LiveViewRequest, backend::media::live::LiveDisplaySettings,
  std::stop_token) {
  throw std::invalid_argument("Selected Live source has no retained decision input");
 }
 [[nodiscard]] LiveAssistClickResult PickAssist(const LiveAssistClick&, const backend::media::live::LiveAssistLayer&, const backend::media::live::LiveSpatialBinding&,
  frameworks::gpu::BorrowedImageProductReadView, std::span<const backend::imaging::raster::AssistInstance>, std::stop_token);
 virtual void RefreshFollowing() = 0;
 virtual void ConfigurePolicy(std::shared_ptr<const backend::media::live::LivePolicyRead>, backend::media::live::LiveViewRequest = {}) {}
 virtual void ConfigureModel(bool, backend::media::live::LiveDisplaySettings) = 0;
 virtual void RejectModel(std::uint64_t, std::string) = 0;
 virtual void ReplaceModel(std::shared_ptr<const LiveAnalysisConfiguration>) = 0;
 [[nodiscard]] virtual LiveModelState ModelState() const = 0;
 virtual void SetOutputAvailableSink(std::function<void()>) = 0;
 [[nodiscard]] virtual std::optional<LiveCaptureFacts> CaptureFacts() const = 0;
 [[nodiscard]] virtual backend::media::capture::Status Edit(LiveCropCommand, std::stop_token withdrawn) = 0;
 [[nodiscard]] virtual std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* observed_screen_frame) = 0;
 // Return a settled, unconsumed producer lease after receiver capacity refusal.
 virtual void DiscardOutput() noexcept {}
 [[nodiscard]] bool Capture(frameworks::gpu::SystemImageRuntime&, frameworks::gpu::SystemImageRuntime::OutputCandidate&, const LiveOutputGeometry&, backend::media::live::LiveAnalysisProduct&,
  std::exception_ptr& render_refusal, std::stop_token);
 // Transfer the source credit before its first possible read. Capture owns it through receiver settlement.
 [[nodiscard]] virtual bool EnqueueCapture(frameworks::gpu::ImagePlaneView target, frameworks::gpu::ImagePlaneView semantic, std::uintptr_t stream, backend::media::live::LiveCompositeOutputLease&,
  backend::media::live::LiveAnalysisProduct&, std::stop_token, bool semantic_already_transparent) = 0;
 virtual bool RenderAnalysis(mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t, const mmltk::backend::media::live::LiveAnalysisProduct&, backend::media::live::LiveDisplaySettings) {
  return false;
 }

protected:
 virtual void OpenCapture(const LiveCaptureStart&, std::shared_ptr<const LiveAnalysisConfiguration>, std::stop_token) = 0;
 [[nodiscard]] virtual LiveStopResult CloseCapture() noexcept = 0;
 [[nodiscard]] virtual Release ReleaseReceiverResources() noexcept { return {}; }

private:
 void StopIngress() noexcept final;
 [[nodiscard]] Release ReleaseResources() noexcept final;
 std::unique_ptr<backend::imaging::raster::ImageAssistWorkspace> assist_workspace_;
 std::optional<frameworks::gpu::DeviceContext> assist_context_;
 bool capture_open_ = false;
 LiveStopResult stopped_{};
 bool stopped_by_retirement_ = false;
};
struct LivePublishedSample;
// A read retains the exact image allocation and its immutable native meaning.
// The product cannot escape separately and cannot be recycled while this read lives.
class LiveAnalysisRead final {
public:
 LiveAnalysisRead() noexcept = default;
 LiveAnalysisRead(LiveAnalysisRead&&) noexcept = default;
 LiveAnalysisRead& operator=(LiveAnalysisRead&&) noexcept = default;
 [[nodiscard]] bool valid() const noexcept;
 [[nodiscard]] const VisualFrame& frame() const noexcept;
 [[nodiscard]] const std::optional<LiveReadyModel>& model() const noexcept;
 [[nodiscard]] const std::shared_ptr<const backend::media::live::LiveFrameDecisions>& selection() const noexcept;
 [[nodiscard]] const backend::media::live::LiveAnalysisProduct& analysis() const;
 [[nodiscard]] const mmltk::frameworks::gpu::BorrowedImageProductReadView& image() const noexcept { return image_; }

private:
 [[nodiscard]] VisualDocumentRead TakeDocument() &&;
 LiveAnalysisRead(std::shared_ptr<const LivePublishedSample>, frameworks::gpu::BorrowedImageProductReadView) noexcept;
 std::shared_ptr<const LivePublishedSample> sample_;
 mmltk::frameworks::gpu::BorrowedImageProductReadView image_;
 friend class LiveSystem;
};
using backend::media::live::LivePolicyRead;
enum class LiveSaveGeometryPhase : std::uint8_t { Pending, Ready, Failed };
struct LiveSaveGeometry final {
 LiveSaveGeometryPhase phase = LiveSaveGeometryPhase::Pending;
 contracts::ExploreSourceFact source{};
 bool explicit_bin = false;
 std::optional<VisualExtent> bin_extent{};
 backend::media::live::LiveSaveSize size = backend::media::live::LiveSaveSize::MatchDataset;
 VisualExtent extent{};
 backend::imaging::resample::ImageResizeMode resize = backend::imaging::resample::ImageResizeMode::Letterbox;
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail {};
};
MMLTK_REFLECT_ENUM(LiveSaveGeometryPhase)
MMLTK_REFLECT_FIELDS(LiveSaveGeometry)
struct LiveCatalogFact final {
 std::uint64_t revision{};
 backend::data::catalog::ClassReferenceDomain domain = backend::data::catalog::ClassReferenceDomain::RawOutputSlot;
 std::uint32_t rows{};
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string save_error {};
};
struct LiveCatalogCursor final {
 std::uint64_t revision{};
 std::uint32_t row{}, offset{};
};
struct LiveCatalogPage final {
 LiveCatalogCursor cursor{};
 std::optional<LiveCatalogCursor> next{};
 std::optional<backend::media::live::LiveClassKey> key{};
 std::optional<contracts::AnnotationColor> color{};
 backend::data::catalog::ClassKeypointSchema schema{};
};
enum class LiveHoldPhase : std::uint8_t { Following, Next, Held };
struct LiveHoldRequest final {
 std::optional<VisualFrame> frame;
};
struct LivePreviewRequest final {
 VisualFrame frame{};
 std::uint64_t edit_revision{};
 backend::media::live::LiveAssistPreview preview{};
 backend::media::live::LiveSpatialBinding binding{};
};
MMLTK_REFLECT_FIELDS(LivePreviewRequest)
struct LiveAssistClick final {
 VisualFrame frame{};
 backend::media::live::LiveLayerId layer{};
 std::uint64_t policy_version{}, edit_revision{};
 std::uint32_t x{}, y{};
 std::optional<backend::imaging::AssistSeedOperation> seed;
 backend::imaging::AssistSeedShape shape = backend::imaging::AssistSeedShape::Connected;
 // Live input addresses the current immutable image within this mapping.
 // A nonzero selection retains the exact held source through preview redraws.
 backend::media::live::LiveSpatialBinding binding{};
 std::uint64_t held_selection{};
};
struct LiveAssistClickResult final {
 LiveAssistClick request{};
 std::optional<backend::imaging::AnnotationColor> swatch{};
 bool eligible{};
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail {};
};
MMLTK_REFLECT_FIELDS(LiveCatalogFact)
MMLTK_REFLECT_FIELDS(LiveCatalogCursor)
MMLTK_REFLECT_FIELDS(LiveCatalogPage)
MMLTK_REFLECT_ENUM(LiveHoldPhase)
MMLTK_REFLECT_FIELDS(LiveHoldRequest)
MMLTK_REFLECT_FIELDS(LiveAssistClick)
MMLTK_REFLECT_FIELDS(LiveAssistClickResult)
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Transient}]] LiveTelemetry {
 static constexpr std::uint64_t control_interval_ns = 100'000'000U;
 std::uint64_t revision{}, lifecycle_revision{}, completed_frames{};
 backend::media::live::LivePerformance performance{};
};
MMLTK_REFLECT_FIELDS(LiveTelemetry)
struct LiveOutputObservation : LiveTelemetry {
 VisualFrame frame{};
 VisualDocumentFacts document{};
};
MMLTK_REFLECT_FIELDS(LiveOutputObservation)
using backend::media::live::LivePresentationFeedback;
namespace control {
struct LiveSnapshot : LiveTelemetry {
 bool running = false;
 bool cancellation_requested = false;
 LiveCaptureFacts capture{};
 LiveModelPhase model_phase = LiveModelPhase::Disabled;
 contracts::ModelProgress model_progress{};
 std::optional<LiveReadyModel> admitted_model{};
 LiveCatalogFact catalog{};
 LiveSaveGeometry save_geometry{};
 backend::media::live::LiveCollectionState collection{};
 LiveHoldPhase hold = LiveHoldPhase::Following;
 std::optional<VisualFrame> held_frame;
 std::uint64_t held_selection{};
 std::optional<LiveCatalogFact> held_catalog;
 backend::media::live::LiveViewRequest view{};
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string view_failure;
 bool assist_pending{};
 std::optional<LiveAssistClickResult> assist_result;
 bool crop_pending = false;
 std::uint64_t policy_revision{};
};
MMLTK_REFLECT_FIELDS(LiveSnapshot)
}  // namespace control
struct LiveSnapshot final : control::LiveSnapshot {
 using control_type = control::LiveSnapshot;
 VisualFrame frame{};
 VisualDocumentFacts document{};
 [[nodiscard]] LiveOutputObservation output() const { return {static_cast<const LiveTelemetry&>(*this), frame, document}; }
 void InstallOutput(const LiveOutputObservation& observed) {
  static_cast<LiveTelemetry&>(*this) = observed;
  frame = observed.frame;
  document = observed.document;
 }
};
struct LiveImageMetadata final {
 LiveFrameGeometry capture{};
 VisualFrame frame{};
 VisualDocumentFacts document{};
 bool analyzed = false;
 std::uint64_t model_generation{};
 LiveFrameId capture_frame{};
 std::uint64_t decision_revision{};
 bool preview_applied{};
 backend::media::live::LiveViewRequest view{};
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string assist_failure {};
 MMLTK_MAX_ITEMS(backend::media::live::kLiveRegionCapacity + backend::ml::runtime::kMaximumAnalysisRegions) std::vector<VisualRegion> background {};
 // Preserve the original candidate ordinal even when the following image
 // carries only display-admitted decisions. Held policy edits carry all.
 MMLTK_MAX_ITEMS(backend::ml::runtime::kMaximumAnalysisRegions) std::vector<std::uint32_t> region_candidate_counts {};
 bool complete_decisions{};
 MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity) std::vector<backend::media::live::LiveDecision> decisions {};
 MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity) std::vector<VisualObjectLabel> labels {};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] LiveCollectionChanged final {
 backend::media::live::LiveCollectionState collection{};
};
MMLTK_REFLECT_FIELDS(LiveCollectionChanged)
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] LiveChanged final {
 control::LiveSnapshot snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] LiveFailed final {
 control::LiveSnapshot snapshot{};
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] LiveVideoDevicesChanged final {
 std::uint64_t revision{};
 bool refreshing{};
 backend::media::capture::VideoDeviceInventory inventory{};
};
using LiveRuntimeFactory = std::function<std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime>(
 VisualDeviceSettings, const LiveNativeConfiguration&, std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>)>;
// CLEANUP-IGNORE: Live runtime construction, input endpoint, and source projection are independent canonical domain declarations.
[[nodiscard]] std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime> make_native_live_runtime(
 VisualDeviceSettings, const LiveNativeConfiguration&, std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>);
class LiveSystem final {
public:
 [[= contracts::reflection::direct::InteractionEndpoint{}]] void Input(WorkspaceMouse);
 [[= contracts::reflection::direct::InteractionEndpoint{}]] void ObservePresentation(LivePresentationFeedback);
 void SetInputPeer(std::uint64_t);
 void SettingsChanged() noexcept;
 using visual_source = VisualSourceProjection<LiveSnapshot, PresentationSourceKind::Live, mmltk::frameworks::reflection::member_path<&LiveSnapshot::frame>,
  mmltk::frameworks::reflection::member_path<&LiveSnapshot::frame, &VisualFrame::revision>, LiveImageMetadata>;
 using progress_type = LiveTelemetry;
 using event_type = std::variant<LiveOutputObservation, LiveTelemetry, LiveChanged, LiveFailed, LiveVideoDevicesChanged, LiveCollectionChanged>;
 LiveSystem(VisualDeviceSettings, LiveRuntimeFactory, SystemEventSink<event_type> = {}, VisualDiagnosticSink = {}, SettingsSystem* = nullptr, ModelSystem* = nullptr, LiveNativeConfiguration = {},
  DatasetSystem* = nullptr);
 ~LiveSystem();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveVideoDevicesChanged RefreshVideoDevices();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot Start(LiveStart);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot EditPolicy(backend::media::live::LivePolicyEdit);
 [[nodiscard]] LivePolicyRead EffectivePolicy() const;
 [[nodiscard]] LiveSaveGeometry ResolveSaveGeometry(const contracts::LiveSaveSelection&) const;
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveCatalogPage ReadCatalog(LiveCatalogCursor) const;
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot StartCollection();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot StopCollection();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot Keep(VisualFrame);
 [[nodiscard]] std::optional<backend::media::live::LiveSampleIdentity> SavedIdentity(const LiveAnalysisRead&) const;
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot Hold(LiveHoldRequest);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot Resume();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot PreviewAssist(LivePreviewRequest);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot AssistClick(LiveAssistClick);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot BeginCropEdit();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot ApplyCrop(LiveCrop);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot UndoCrop(backend::media::live::LiveGeometryIdentity);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot CancelCropEdit();
 // CLEANUP-IGNORE: Live Stop is a distinct reflected endpoint with Live-specific cancellation semantics.
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot Stop() noexcept;
 // Called after Stop. The presentation writer can still own borrowed images.
 void WaitForCaptureStop() noexcept;
 void Shutdown() noexcept;
 // CLEANUP-IGNORE: The sealed Live facade exposes ordinary lifecycle observation without sharing implementation.
 [[nodiscard]] bool stopped() const noexcept;
 // CLEANUP-IGNORE: The Live snapshot and adjacent read API belong to this sealed domain, with shared execution in VisualRuntimeOwner.
 [[= contracts::reflection::Snapshot{64U * 1024U}]] [[nodiscard]] LiveSnapshot snapshot() const;
 [[nodiscard]] VisualSourceObservation ObserveSource() const;
 // CLEANUP-IGNORE: Live exposes a sealed image and workspace API; the existing private runtime already supplies shared behavior.
 [[nodiscard]] std::optional<LiveImageMetadata> ImageSnapshot(const VisualFrame&) const;
 [[nodiscard]] bool VisitImageMetadata(const VisualFrame&, std::function_ref<bool(const LiveImageMetadata&)>) const;
 [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;
 [[nodiscard]] VisualTrainingDocumentRead BorrowHeldTrainingDocument(const VisualFrame&) const;
 // CLEANUP-IGNORE: Live exposes raw and display reads through its own public API; shared implementation remains private.
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
 [[nodiscard]] LiveAnalysisRead ReadAnalysis(const VisualFrame&) const;
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const;
 [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const;
 void RequestWorkspace(VisualWorkspaceRequest);

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
MMLTK_REFLECT_FIELDS(LiveVideoDevicesChanged)
MMLTK_REFLECT_FIELDS(LiveStart)
MMLTK_REFLECT_FIELDS(LiveSnapshot)
MMLTK_REFLECT_FIELDS(LiveImageMetadata)
MMLTK_REFLECT_FIELDS(LiveChanged)
MMLTK_REFLECT_FIELDS(LiveFailed)
}  // namespace mmltk::controller
