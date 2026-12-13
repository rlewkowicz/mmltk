#pragma once
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/controller/services/diagnostics/runtime_diagnostics.h"
#include "prediction_run_output.h"
#include "src/controller/contracts/prediction_output.h"
#include "src/controller/contracts/workflow_output.h"
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/contracts/annotation.h"
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/contracts/compute.h"
#include "src/controller/contracts/workspace_input.h"
#include "src/controller/presentation/visual_diagnostics.h"
#include "src/controller/presentation/visual_runtime.h"
#include "src/controller/presentation/visual_source_projection.h"
#include "src/controller/presentation/visual_document.h"
#include "src/controller/presentation/visual_system_types.h"
#include "src/controller/services/settings/settings_system.h"
#include "src/controller/subsystems/system/compute_runtime.h"
#include "src/controller/subsystems/system/dataset_system.h"
#include "src/controller/subsystems/system/model_system.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/image/image_product_pool.h"
#include "src/frameworks/gpu/image/image_workspace.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
namespace mmltk::controller {
// Preserve the complete application's existing 32 MiB bootstrap envelope.
inline constexpr std::size_t kPredictSnapshotByteBudget = 3U * 1024U * 1024U;
namespace detail {
class PredictionPreviewFrame;
}
class PredictRuntime {
public:
 struct Product final {
  VisualExtent extent{};
  std::shared_ptr<const detail::PredictionPreviewFrame> raw;
  std::int64_t image_id = 0;
  std::int64_t source_index = 0;
 };
 using ProductSink = std::function<void(std::expected<Product, std::string>)>;
 using ContextProvider = std::function<std::optional<mmltk::frameworks::gpu::DeviceContext>()>;
 using PreviewRetirement = std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>;
 using Evidence = mmltk::backend::models::rfdetr::ArtifactEvidence;
 using ExecutionSink = std::function<void(const backend::models::rfdetr::ExecutionFacts&, const std::optional<backend::models::rfdetr::DeploymentArtifactFact>&)>;
 struct PlaybackGate final {
  std::function<bool()> admission;
  std::function<bool(std::optional<double>, double)> frame;
 };
 virtual ~PredictRuntime() = default;
 // Complete physical retirement; successful repeated Close is inert.
 virtual void Close() noexcept {}
 [[nodiscard]] virtual bool HasUnsafeCustody() const noexcept { return false; }
 [[nodiscard]] virtual contracts::ComputeTerminal Run(mmltk::backend::models::rfdetr::PredictRequest, std::stop_token, const ComputeProgressSink&, const ProductSink&, const PlaybackGate&,
  VisualExtent maximum, const ContextProvider&, const PreviewRetirement&, const ComputeArtifactSink& = {}, const PredictionRunOutput& = {}, std::uint64_t generation = 0,
  const ExecutionSink& admitted = {}, const Evidence& selection = {}) = 0;
};
class CudaPredictRuntime final : public PredictRuntime {
public:
 explicit CudaPredictRuntime(DirectComputeConfiguration, services::RuntimeDiagnosticTarget = {});
 ~CudaPredictRuntime() override;
 void Close() noexcept override;
 [[nodiscard]] bool HasUnsafeCustody() const noexcept override;
 [[nodiscard]] contracts::ComputeTerminal Run(mmltk::backend::models::rfdetr::PredictRequest, std::stop_token, const ComputeProgressSink&, const ProductSink&, const PlaybackGate&,
  VisualExtent maximum, const ContextProvider&, const PreviewRetirement&, const ComputeArtifactSink& = {}, const PredictionRunOutput& = {}, std::uint64_t generation = 0,
  const ExecutionSink& admitted = {}, const Evidence& selection = {}) override;

private:
 services::RuntimeDiagnosticTarget diagnostics_;
 class Impl;
 std::unique_ptr<Impl> impl_;
};
using PredictRuntimeFactory = std::function<std::unique_ptr<PredictRuntime>(DirectComputeConfiguration)>;
struct PredictPauseIntent final {
 bool paused = false;
};
struct PredictImageMetadata final {
 std::uint64_t content_identity = 0U;
 VisualFrame frame{};
 VisualDocumentFacts document{};
 MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity) std::vector<VisualObjectLabel> labels {};
 std::int64_t image_id = 0;
 contracts::PredictionRunPreview preview{};
};
struct PredictionSourceQuery final {
 MMLTK_MAX_PATH_BYTES std::string path;
};
struct PredictionSourceInspection final {
 MMLTK_MAX_PATH_BYTES std::string path;
 std::uint64_t count = 0;
 bool active = false;
 MMLTK_MAX_BYTES(contracts::kArtifactErrorCapacity) std::string error;
};
MMLTK_REFLECT_FIELDS(PredictionSourceQuery)
MMLTK_REFLECT_FIELDS(PredictionSourceInspection)
namespace control {
struct PredictSnapshot {
 std::uint64_t preview_status_revision = 0U;
 PredictionSourceInspection inspection{};
 std::uint64_t revision = 0U;
 contracts::ComputeUiState operation{};
 mmltk::backend::models::rfdetr::ExecutionFacts execution{};
 std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment;
 bool paused = false;
 bool video = false;
};
MMLTK_REFLECT_FIELDS(PredictSnapshot)
}  // namespace control
struct PredictSnapshot final : control::PredictSnapshot {
 using control_type = control::PredictSnapshot;
 std::uint64_t content_identity = 0U;
 VisualFrame frame{};
 VisualDocumentFacts document{};
 MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity) std::vector<VisualObjectLabel> labels {};
 std::int64_t image_id = 0;
 contracts::PredictionRunPreview preview{};
};
// Scalar observation excludes immutable image labels and metadata.
struct PredictProgressState final {
 std::uint64_t revision = 0U;
 contracts::ComputeUiState operation{};
 mmltk::backend::models::rfdetr::ExecutionFacts execution{};
 bool paused = false;
 bool video = false;
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Transient}]] PredictProgress final {
 PredictProgressState snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] PredictChanged final {
 control::PredictSnapshot snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] PredictFailed final {
 control::PredictSnapshot snapshot{};
 // CLEANUP-IGNORE: Predict failure fields and source registration have independent canonical domain identities.
 MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
 // CLEANUP-IGNORE: Predict direct input and source declarations are not a duplicate input or rendering implementation.
};
class PredictSystem final {
public:
 [[= contracts::reflection::direct::InteractionEndpoint{}]] void Input(WorkspaceMouse);
 void SetInputPeer(std::uint64_t);
 using visual_source = VisualSourceProjection<PredictSnapshot, PresentationSourceKind::Predict, mmltk::frameworks::reflection::member_path<&PredictSnapshot::frame>,
  // Logical progress does not invalidate committed pixels or metadata.
  mmltk::frameworks::reflection::member_path<&PredictSnapshot::frame, &VisualFrame::revision>, PredictImageMetadata>;
 using progress_type = PredictProgressState;
 using event_type = std::variant<PredictProgress, PredictChanged, PredictFailed, VisualSourceChanged>;
 PredictSystem(SettingsSystem&, DatasetSystem&, ModelSystem&, VisualDeviceSettings, PredictRuntimeFactory, SystemEventSink<event_type> = {}, DirectComputeResolver = resolve_compute_configuration);
 ~PredictSystem();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] PredictSnapshot Inspect(PredictionSourceQuery);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] PredictSnapshot Start(contracts::PredictWorkflowIntent);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] PredictSnapshot Pause(PredictPauseIntent);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] PredictSnapshot Stop(contracts::PredictWorkflowIntent) noexcept;
 // CLEANUP-IGNORE: Predict shutdown is ordinary facade forwarding for this sealed system.
 void Shutdown() noexcept;
 // CLEANUP-IGNORE: Predict owns its reflected snapshot and public read surface independently of Live and Annotation.
 [[= contracts::reflection::Snapshot{kPredictSnapshotByteBudget}]] [[nodiscard]] PredictSnapshot snapshot() const;
 // CLEANUP-IGNORE: Predict exposes its sealed image and workspace API through the existing private shared runtime.
 [[nodiscard]] std::optional<PredictImageMetadata> ImageSnapshot(const VisualFrame&) const;
 [[nodiscard]] VisualSourceObservation ObserveSource() const;
 // CLEANUP-IGNORE: Predict retains a sealed raw/display read API backed by the shared private VisualRuntimeOwner.
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
 [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;
 [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageWorkspace BorrowWorkspace() const;
 [[nodiscard]] mmltk::frameworks::gpu::ImageWorkspaceObservation ObserveWorkspace() const;
 void RequestWorkspace(VisualWorkspaceRequest);

private:
 class Impl;
 std::unique_ptr<Impl> impl_;
};
MMLTK_REFLECT_FIELDS(PredictPauseIntent)
MMLTK_REFLECT_FIELDS(PredictImageMetadata)
MMLTK_REFLECT_FIELDS(PredictSnapshot)
MMLTK_REFLECT_FIELDS(PredictProgressState)
MMLTK_REFLECT_FIELDS(PredictProgress)
MMLTK_REFLECT_FIELDS(PredictChanged)
MMLTK_REFLECT_FIELDS(PredictFailed)
}  // namespace mmltk::controller
