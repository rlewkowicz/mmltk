#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/backend/media/live/live_analysis_product.h"
#include "src/backend/media/live/live_frame_id.h"
#include "src/controller/contracts/workspace_input.h"
#include "src/controller/contracts/model.h"
#include "src/controller/contracts/explore_filter.h"
#include "src/backend/media/live/live_detection_policy.h"
#include "src/backend/media/live/live_sample_settings.h"
#include "live_model_selection.h"
#include "src/controller/presentation/visual_source_projection.h"
#include "src/controller/presentation/visual_document.h"
#include <chrono>
#include <cstdint>
#include <functional>
#include <vector>
#include "src/backend/media/capture/status.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/imaging/resample/image_resize.h"
#include "src/backend/media/live/live_capture.h"
#include "src/backend/media/capture/video_device_inventory.h"
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/presentation/visual_system_types.h"
#include "src/controller/presentation/visual_runtime.h"
#include "src/controller/presentation/visual_diagnostics.h"
#include "src/frameworks/gpu/image/image_types.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/runtime/system_image_model.h"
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
};
struct LiveNativeConfiguration final {
 std::string screen_bus_address{};
 std::filesystem::path video_device_directory{"/dev"};
 mmltk::backend::media::capture::CaptureDeviceApi capture_api{};
 std::shared_ptr<void> capture_custody{};
 std::uint32_t capture_width = 1920U;
 std::uint32_t capture_height = 1080U;
 std::uint32_t capture_buffers = 4U;
 std::uint32_t ingress_slots = 3U;
 std::uint32_t raw_history_slots = 3U;
 std::uint32_t analysis_slots = 2U;
 std::uint32_t composite_slots = 3U;
 std::uint32_t manual_overlay_slots = 2U;
 std::uint32_t maximum_manual_instances = 256U;
};
struct LiveStopResult final {
 backend::media::capture::Status operation{};
 backend::media::capture::Status retirement{};
};
class LiveAlgorithm : public mmltk::frameworks::gpu::SystemImageModel {
public:
 ~LiveAlgorithm() override = default;
 void Start(const LiveCaptureStart&, std::shared_ptr<const LiveAnalysisConfiguration>, std::stop_token);
 [[nodiscard]] const LiveStopResult& Stop() noexcept;
 virtual void SetRateCap(backend::media::capture::SourceRate) = 0;
 virtual void ConfigureModel(bool, backend::media::live::LiveDisplaySettings) = 0;
 virtual void RejectModel(std::uint64_t, std::string) = 0;
 virtual void ReplaceModel(std::shared_ptr<const LiveAnalysisConfiguration>) = 0;
 [[nodiscard]] virtual LiveModelState ModelState() const = 0;
 virtual void SetOutputAvailableSink(std::function<void()>) = 0;
 [[nodiscard]] virtual std::optional<LiveCaptureFacts> CaptureFacts() const = 0;
 [[nodiscard]] virtual backend::media::capture::Status Edit(LiveCropCommand, std::stop_token withdrawn) = 0;
 [[nodiscard]] virtual std::optional<LiveOutputGeometry> AcquireOutput(LiveFrameId* observed_screen_frame) = 0;
 // Success replaces all active pixels and analysis, and settles receiver reads before returning.
 [[nodiscard]] virtual bool Capture(
  mmltk::frameworks::gpu::ImagePlaneView target, mmltk::frameworks::gpu::ImagePlaneView semantic, std::uintptr_t stream, mmltk::backend::media::live::LiveAnalysisProduct&, std::stop_token) = 0;
 virtual void RenderAnalysis(mmltk::frameworks::gpu::ImagePlaneView, std::uintptr_t, const mmltk::backend::media::live::LiveAnalysisProduct&, backend::media::live::LiveDisplaySettings) {}
protected:
 virtual void OpenCapture(const LiveCaptureStart&, std::shared_ptr<const LiveAnalysisConfiguration>, std::stop_token) = 0;
 [[nodiscard]] virtual LiveStopResult CloseCapture() noexcept = 0;
 [[nodiscard]] virtual Release ReleaseReceiverResources() noexcept { return {}; }

private:
 void StopIngress() noexcept final;
 [[nodiscard]] Release ReleaseResources() noexcept final;
 bool capture_open_ = false;
 LiveStopResult stopped_{};
 bool stopped_by_retirement_ = false;
};
// A read retains the exact image allocation and its immutable native meaning.
// The product cannot escape separately and cannot be recycled while this read lives.
class LiveAnalysisRead final {
public:
 LiveAnalysisRead() noexcept = default;
 LiveAnalysisRead(LiveAnalysisRead&&) noexcept = default;
 LiveAnalysisRead& operator=(LiveAnalysisRead&&) noexcept = default;
 [[nodiscard]] bool valid() const noexcept { return image_.valid() && analysis_ && analysis_->ready(); }
 [[nodiscard]] const VisualFrame& frame() const noexcept { return frame_; }
 [[nodiscard]] const mmltk::backend::media::live::LiveAnalysisProduct& analysis() const { return *analysis_; }
 [[nodiscard]] const mmltk::frameworks::gpu::BorrowedImageProductReadView& image() const noexcept { return image_; }

private:
 LiveAnalysisRead(VisualFrame, mmltk::frameworks::gpu::BorrowedImageProductReadView, std::shared_ptr<const mmltk::backend::media::live::LiveAnalysisProduct>) noexcept;
 VisualFrame frame_{};
 std::shared_ptr<const mmltk::backend::media::live::LiveAnalysisProduct> analysis_;
 mmltk::frameworks::gpu::BorrowedImageProductReadView image_;
 friend class LiveSystem;
};
struct LivePolicyRead final {
 std::uint64_t settings_version{}, edit_revision{};
 float inherited_confidence = backend::media::live::kDefaultLiveConfidence;
 backend::media::live::LiveDetectionPolicy policy{};
};
enum class LiveSaveGeometryPhase : std::uint8_t { Pending, Ready, Failed };
struct LiveSaveGeometry final {
 LiveSaveGeometryPhase phase = LiveSaveGeometryPhase::Pending;
 contracts::ExploreSourceFact source{};
 bool explicit_bin = false;
 std::optional<VisualExtent> bin_extent{};
 backend::media::live::LiveSaveSize size = backend::media::live::LiveSaveSize::MatchDataset;
 VisualExtent extent{};
 backend::imaging::resample::ImageResizeMode resize = backend::imaging::resample::ImageResizeMode::Letterbox;
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
};
MMLTK_REFLECT_ENUM(LiveSaveGeometryPhase)
MMLTK_REFLECT_FIELDS(LiveSaveGeometry)
struct LiveSnapshot final {
 std::uint64_t revision = 0U;
 bool running = false;
 bool cancellation_requested = false;
 LiveCaptureFacts capture{};
 backend::media::live::LivePerformance performance{};
 LiveModelPhase model_phase = LiveModelPhase::Disabled;
 contracts::ModelProgress model_progress{};
 std::optional<LiveReadyModel> admitted_model{};
 bool crop_pending = false;
 std::uint64_t policy_revision{};
 std::uint64_t completed_frames = 0U;
 // CLEANUP-IGNORE: Live's frame and typed events are independent declarations, not shared execution.
 VisualFrame frame{};
 VisualDocumentFacts document{};
 // CLEANUP-IGNORE: LiveSnapshot is a distinct reflected snapshot even where its closing shape matches peers.
};
struct LiveImageMetadata final {
 LiveFrameGeometry capture{};
 VisualFrame frame{};
 VisualDocumentFacts document{};
 bool analyzed = false;
 std::uint64_t model_generation{};
 MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity) std::vector<VisualObjectLabel> labels {};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Transient}]] LiveFrameCompleted final {
 // CLEANUP-IGNORE: Frame completion is a distinct transient event in the generated Live vocabulary.
 LiveSnapshot snapshot{};
 // CLEANUP-IGNORE: The transient Live event terminator intentionally mirrors other one-snapshot events.
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] LiveChanged final {
 LiveSnapshot snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] LiveFailed final {
 LiveSnapshot snapshot{};
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] LiveVideoDevicesChanged final {
 std::uint64_t revision{};
 bool refreshing{};
 backend::media::capture::VideoDeviceInventory inventory{};
};
using LiveRuntimeFactory = std::function<std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime>(VisualDeviceSettings, const LiveNativeConfiguration&, std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>)>;
// CLEANUP-IGNORE: Live runtime construction, input endpoint, and source projection are independent canonical domain declarations.
[[nodiscard]] std::unique_ptr<mmltk::frameworks::gpu::SystemImageRuntime> make_native_live_runtime(VisualDeviceSettings, const LiveNativeConfiguration&, std::shared_ptr<mmltk::frameworks::gpu::ImageProductRevisionSequence>);
class LiveSystem final {
public:
 [[= contracts::reflection::direct::InteractionEndpoint{}]] void Input(WorkspaceMouse);
 void SetInputPeer(std::uint64_t);
 void SettingsChanged() noexcept;
 using visual_source = VisualSourceProjection<LiveSnapshot, PresentationSourceKind::Live, mmltk::frameworks::reflection::member_path<&LiveSnapshot::frame>,
  mmltk::frameworks::reflection::member_path<&LiveSnapshot::revision>, LiveImageMetadata>;
 using event_type = std::variant<LiveFrameCompleted, LiveChanged, LiveFailed, LiveVideoDevicesChanged>;
 LiveSystem(VisualDeviceSettings, LiveRuntimeFactory, SystemEventSink<event_type> = {}, VisualDiagnosticSink = {}, SettingsSystem* = nullptr, ModelSystem* = nullptr, LiveNativeConfiguration = {}, DatasetSystem* = nullptr);
 ~LiveSystem();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveVideoDevicesChanged RefreshVideoDevices();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot Start(LiveStart);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot EditPolicy(backend::media::live::LivePolicyEdit);
 [[nodiscard]] LivePolicyRead EffectivePolicy() const;
 [[nodiscard]] LiveSaveGeometry ResolveSaveGeometry(const contracts::LiveSaveSelection&) const;
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot BeginCropEdit();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot ApplyCrop(LiveCrop);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot UndoCrop(backend::media::live::LiveGeometryIdentity);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot CancelCropEdit();
 // CLEANUP-IGNORE: Live Stop is a distinct reflected endpoint with Live-specific cancellation semantics.
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] LiveSnapshot Stop() noexcept;
 void Shutdown() noexcept;
 // CLEANUP-IGNORE: The sealed Live facade exposes ordinary lifecycle observation without sharing implementation.
 [[nodiscard]] bool stopped() const noexcept;
 // CLEANUP-IGNORE: The Live snapshot and adjacent read API belong to this sealed domain, with shared execution in VisualRuntimeOwner.
 [[= contracts::reflection::Snapshot{64U * 1024U}]] [[nodiscard]] LiveSnapshot snapshot() const;
 // CLEANUP-IGNORE: Live exposes a sealed image and workspace API; the existing private runtime already supplies shared behavior.
 [[nodiscard]] std::optional<LiveImageMetadata> ImageSnapshot(const VisualFrame&) const;
 [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;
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
MMLTK_REFLECT_FIELDS(LiveFrameCompleted)
MMLTK_REFLECT_FIELDS(LiveChanged)
MMLTK_REFLECT_FIELDS(LiveFailed)
}  // namespace mmltk::controller
