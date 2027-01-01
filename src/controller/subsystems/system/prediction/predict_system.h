#pragma once
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "mmltk/frameworks/reflection/member_path.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "prediction_run_output.h"
#include "controller/contracts/workflow/prediction_output.h"
#include "controller/contracts/workflow/workflow_output.h"
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include <vector>
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/compute.h"
#include "controller/contracts/workspace/workspace_input.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/presentation/runtime/visual_runtime.h"
#include "controller/presentation/visual/visual_source_projection.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "controller/services/settings/settings_system.h"
#include "controller/subsystems/system/compute_runtime.h"
#include "controller/subsystems/system/dataset_system.h"
#include "controller/subsystems/system/model_system.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/image/image_buffer.h"
#include "frameworks/gpu/image/image_product_pool.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::controller {
/// Limits each prediction snapshot to 3 MiB within the application bootstrap budget. The full
/// application envelope is 32 MiB.
inline constexpr std::size_t kPredictSnapshotByteBudget = 3U * 1024U * 1024U;

namespace detail {
class PredictionPreviewFrame;
}

/// Executes prediction while separating preview delivery, playback scheduling and durable output.
class PredictRuntime {
public:
  /// Carries captured pixels and source identifiers for one prediction preview.
  struct Product final {
    /// Describes the preview image dimensions in pixels.
    VisualExtent extent{};
    /// Pins raw pixels and annotations through visual consumption.
    std::shared_ptr<const detail::PredictionPreviewFrame> raw;
    /// Identifies the original image in the prediction record.
    std::int64_t image_id = 0;
    /// Indexes the delivered input within its source.
    std::int64_t source_index = 0;
  };

  /// Receives either a captured preview or a diagnostic explaining its absence.
  using ProductSink = std::function<void(std::expected<Product, std::string>)>;
  /// Supplies an optional visualization context for sharing preview storage.
  using ContextProvider = std::function<std::optional<mmltk::frameworks::gpu::DeviceContext>()>;
  /// Shares emergency retention across prediction preview operations.
  using PreviewRetirement = std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner>;
  /// Keeps admitted model artifacts alive during inference.
  using Evidence = mmltk::backend::models::rfdetr::ArtifactEvidence;
  /// Receives actual execution capacity and optional deployment artifact facts.
  using ExecutionSink =
      std::function<void(const backend::models::rfdetr::ExecutionFacts&,
                         const std::optional<backend::models::rfdetr::DeploymentArtifactFact>&)>;

  /// Lets the controller suspend admission and pace individual video frames.
  struct PlaybackGate final {
    /// Returns false when input processing should stop before the next frame.
    std::function<bool()> admission;
    /// Gates presentation by optional timestamp in seconds and frames per second.
    std::function<bool(std::optional<double>, double)> frame;
  };

  /// Allows backend destruction through the prediction runtime interface.
  virtual ~PredictRuntime() = default;

  /// Completes backend retirement without throwing and permits repeated successful closure.
  virtual void Close() noexcept {}

  /// Reports unresolved physical ownership that prevents safe runtime reuse.
  [[nodiscard]] virtual bool HasUnsafeCustody() const noexcept { return false; }

  /// Executes a cancellable run within preview bounds and reports progress, optional products and
  /// committed output.
  [[nodiscard]] virtual contracts::ComputeTerminal Run(
      mmltk::backend::models::rfdetr::PredictRequest, std::stop_token, const ComputeProgressSink&,
      const ProductSink&, const PlaybackGate&, VisualExtent maximum, const ContextProvider&,
      const PreviewRetirement&, const ComputeArtifactSink& = {}, const PredictionRunOutput& = {},
      std::uint64_t generation = 0, const ExecutionSink& admitted = {},
      const Evidence& selection = {}) = 0;
};

/// Uses a CUDA prediction session for inference and optional preview and file generation.
class CudaPredictRuntime final : public PredictRuntime {
public:
  /// Creates device resources with optional execution diagnostics.
  explicit CudaPredictRuntime(DirectComputeConfiguration, services::RuntimeDiagnosticTarget = {});
  /// Relinquishes the owned inference session and preview resources.
  ~CudaPredictRuntime() override;
  /// Retires execution resources before dropping preview storage and latches closure failure.
  void Close() noexcept override;
  /// Combines session, execution, preview and closure safety checks.
  [[nodiscard]] bool HasUnsafeCustody() const noexcept override;
  /// Requires open preview retirement and a matching GPU. Finalizes selected output on success,
  /// preserves partial video on cancellation and reports optional preview failures separately.
  [[nodiscard]] contracts::ComputeTerminal Run(
      mmltk::backend::models::rfdetr::PredictRequest, std::stop_token, const ComputeProgressSink&,
      const ProductSink&, const PlaybackGate&, VisualExtent maximum, const ContextProvider&,
      const PreviewRetirement&, const ComputeArtifactSink& = {}, const PredictionRunOutput& = {},
      std::uint64_t generation = 0, const ExecutionSink& admitted = {},
      const Evidence& selection = {}) override;

private:
  /// Receives optional GPU execution facts tagged by prediction generation.
  services::RuntimeDiagnosticTarget diagnostics_;
  class Impl;
  /// Owns backend-specific prediction state and receiver resources.
  std::unique_ptr<Impl> impl_;
};

/// Creates a prediction runtime for the resolved device and worker placement.
using PredictRuntimeFactory =
    std::function<std::unique_ptr<PredictRuntime>(DirectComputeConfiguration)>;

/// Requests a particular pause state for active video playback.
struct PredictPauseIntent final {
  /// Pauses playback when true and resumes it when false.
  bool paused = false;
};

/// Groups the immutable display facts belonging to one prediction image.
struct PredictImageMetadata final {
  /// Identifies the logical source independently of progress or video frame changes.
  std::uint64_t content_identity = 0U;
  /// Identifies the committed pixel generation for this metadata.
  VisualFrame frame{};
  /// Describes the matching visual annotation document.
  VisualDocumentFacts document{};
  /// Carries bounded object labels for the captured predictions.
  MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity) std::vector<VisualObjectLabel> labels {};
  /// Links the displayed image to its original prediction record.
  std::int64_t image_id = 0;
  /// Records rendering controls used for the displayed result.
  contracts::PredictionRunPreview preview{};
};

/// Requests inspection of a compiled prediction source.
struct PredictionSourceQuery final {
  /// Names the compiled dataset artifact to inspect.
  MMLTK_MAX_PATH_BYTES std::string path;
};

/// Tracks asynchronous source population discovery and any refusal.
struct PredictionSourceInspection final {
  /// Identifies the artifact associated with this inspection outcome.
  MMLTK_MAX_PATH_BYTES std::string path;
  /// Number of images reported for the inspected split.
  std::uint64_t count = 0;
  /// Indicates an inspection still owns the operation slot.
  bool active = false;
  /// Contains bounded diagnostic text when inspection could not establish a population.
  MMLTK_MAX_BYTES(contracts::kArtifactErrorCapacity) std::string error;
};
MMLTK_REFLECT_FIELDS(PredictionSourceQuery)
MMLTK_REFLECT_FIELDS(PredictionSourceInspection)

namespace control {
/// Captures prediction controls independently of retained image metadata.
struct PredictSnapshot {
  /// Tracks changes to preview availability and rendering diagnostics.
  std::uint64_t preview_status_revision = 0U;
  /// Reports the current source inspection request and outcome.
  PredictionSourceInspection inspection{};
  /// Orders externally visible changes across this prediction system.
  std::uint64_t revision = 0U;
  /// Carries the inference generation, progress, output paths and terminal state.
  contracts::ComputeUiState operation{};
  /// Describes admitted execution capacity and its settings generation.
  mmltk::backend::models::rfdetr::ExecutionFacts execution{};
  /// Identifies the prepared deployment artifact when one was used.
  std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment;
  /// Shows whether active video playback is suspended.
  bool paused = false;
  /// Indicates a video source eligible for playback control.
  bool video = false;
};
MMLTK_REFLECT_FIELDS(PredictSnapshot)
}  // namespace control

/// Combines operation controls with the most recently committed prediction image.
struct PredictSnapshot final : control::PredictSnapshot {
  /// Selects the control-only projection for notifications without image payloads.
  using control_type = control::PredictSnapshot;
  /// Distinguishes logical input changes from subsequent frames of a video.
  std::uint64_t content_identity = 0U;
  /// Anchors image borrowing to the published visual revision.
  VisualFrame frame{};
  /// Summarizes the immutable prediction document for this frame.
  VisualDocumentFacts document{};
  /// Retains bounded visual labels alongside the published pixels.
  MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity) std::vector<VisualObjectLabel> labels {};
  /// Records the source image identifier represented by this snapshot.
  std::int64_t image_id = 0;
  /// Stores the overlay options corresponding to the committed frame.
  contracts::PredictionRunPreview preview{};
};

/// Reports scalar prediction progress independently of immutable image data.
struct PredictProgressState final {
  /// Orders progress updates relative to other prediction observations.
  std::uint64_t revision = 0U;
  /// Captures current progress and compute operation status.
  contracts::ComputeUiState operation{};
  /// Reports the effective inference execution facts.
  mmltk::backend::models::rfdetr::ExecutionFacts execution{};
  /// Preserves the observed playback pause state during progress updates.
  bool paused = false;
  /// Identifies whether the progress concerns video processing.
  bool video = false;
};

/// Delivers replaceable inference progress without retransmitting image metadata.
struct MMLTK_EVENT(Transient) PredictProgress final {
  /// Contains the scalar status accepted for this progress event.
  PredictProgressState snapshot{};
};

/// Announces a critical prediction control transition.
struct MMLTK_EVENT(Critical) PredictChanged final {
  /// Carries updated controls after inspection, pause or operation changes.
  control::PredictSnapshot snapshot{};
};

/// Reports a prediction execution or preview failure with current controls.
struct MMLTK_EVENT(Critical) PredictFailed final {
  /// Identifies the affected operation and preview status revision.
  control::PredictSnapshot snapshot{};
  // CLEANUP-IGNORE: Predict failure fields and source registration have independent canonical domain identities.
  /// Supplies a bounded description of the worker or rendering failure.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string detail;
  // CLEANUP-IGNORE: Predict direct input and source declarations are not a duplicate input or rendering implementation.
};

/// Coordinates model-backed prediction, cancellable playback and a separately published visual
/// workspace.
class PredictSystem final : public VisualWorkspaceProducer<PredictSystem> {
public:
  /// Admits pointer events for the prediction source unless visualization has stopped.
  MMLTK_INTERACTION() void Input(WorkspaceMouse);
  /// Assigns the presentation peer epoch used to validate incoming interactions.
  void SetInputPeer(std::uint64_t);
  /// Keys image publication to frame revision independently of scalar operation progress.
  using visual_source = VisualSourceProjection<
      PredictSnapshot, PresentationSourceKind::Predict,
      mmltk::frameworks::reflection::member_path<&PredictSnapshot::frame>,
      // Logical progress does not invalidate committed pixels or metadata.
      mmltk::frameworks::reflection::member_path<&PredictSnapshot::frame, &VisualFrame::revision>,
      PredictImageMetadata>;
  /// Defines the scalar payload used for frequent prediction updates.
  using progress_type = PredictProgressState;
  /// Combines progress, critical changes, failures and visual source publication.
  using event_type =
      std::variant<PredictProgress, PredictChanged, PredictFailed, VisualSourceChanged>;
  /// Borrows settings, dataset and model owners and requires usable visual and execution policies.
  PredictSystem(SettingsSystem&, DatasetSystem&, ModelSystem&, VisualDeviceSettings,
                PredictRuntimeFactory, SystemEventSink<event_type> = {},
                DirectComputeResolver = resolve_compute_configuration);
  /// Completes prediction shutdown before releasing the controller implementation.
  ~PredictSystem();
  /// Requires a nonempty compiled path and an idle operation slot. Reports a single split’s
  /// population or an inspection error asynchronously.
  MMLTK_INTENT [[nodiscard]] PredictSnapshot Inspect(PredictionSourceQuery);
  /// Freezes model evidence and workflow settings with the requested preview and saving choices.
  /// Rejects a busy system or unresolved CUDA custody.
  /// @return The current prediction state. Observe subsequent progress for output completion.
  MMLTK_INTENT [[nodiscard]] PredictSnapshot Start(contracts::PredictWorkflowIntent);
  /// Pauses or resumes active video playback, returning the existing snapshot unchanged for other
  /// sources or absent revision capacity.
  MMLTK_INTENT [[nodiscard]] PredictSnapshot Pause(PredictPauseIntent);
  /// Requests cancellation of active inference without affecting inspection. Repeated requests
  /// consume no additional revision.
  MMLTK_INTENT [[nodiscard]] PredictSnapshot Stop(contracts::PredictWorkflowIntent) noexcept;
  // CLEANUP-IGNORE: Predict shutdown is ordinary facade forwarding for this sealed system.
  /// Drains inspection, prediction and visual workers before completing GPU retirement.
  void Shutdown() noexcept;
  // CLEANUP-IGNORE: Predict owns its reflected snapshot and public read surface independently of Live and Annotation.
  /// Returns a coherent copy of prediction controls and image metadata.
  MMLTK_SNAPSHOT(kPredictSnapshotByteBudget) [[nodiscard]] PredictSnapshot snapshot() const;
  /// Returns image metadata only when the requested frame still matches publication.
  [[nodiscard]] std::optional<PredictImageMetadata> ImageSnapshot(const VisualFrame&) const;
  /// Snapshots the prediction visual source identity for presentation.
  [[nodiscard]] VisualSourceObservation ObserveSource() const;
  /// Pins matching committed pixels or returns empty if publication changed.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const;
  /// Borrows matching document and pixels together or returns empty on mismatch.
  [[nodiscard]] VisualDocumentRead BorrowDocument(const VisualFrame&) const;

private:
  friend class VisualWorkspaceProducer<PredictSystem>;
  /// Provides the visual runtime that owns prediction workspace operations.
  [[nodiscard]] detail::VisualRuntimeOwner& WorkspaceOwner() const noexcept;
  class Impl;
  /// Retains private scheduling, execution and publication state.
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
