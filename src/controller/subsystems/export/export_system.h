#pragma once
#include "backend/models/rfdetr/contract/deployment.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include <cstdint>
#include <functional>
#include "controller/subsystems/system/export_request.h"
#include "controller/subsystems/system/admitted_model_artifact.h"
#include "backend/ml/runtime/backend_factory.h"
#include <memory>
#include <optional>
#include <variant>
#include "controller/contracts/application_boundary.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include <stop_token>
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "controller/contracts/compute.h"
#include "controller/subsystems/system/compute_runtime.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::controller {
class SettingsSystem;
class ModelSystem;

/// Executes a prepared export request and owns retirement of execution resources.
class ExportRuntime {
public:
  /// Allows factory-created runtimes to be destroyed through the export interface.
  virtual ~ExportRuntime() = default;

  /// Completes physical retirement and permits repeated calls after success.
  virtual void Close() {}

  /// Reports whether unproved resource release prevents safe reuse, defaulting to false.
  [[nodiscard]] virtual bool HasUnsafeCustody() const noexcept { return false; }

  /// Consumes one run and reports progress and committed paths until success, cancellation or
  /// failure.
  [[nodiscard]] virtual contracts::ComputeTerminal Run(ExportRunRequest, std::stop_token,
                                                       const ComputeProgressSink&,
                                                       const ComputeArtifactSink& = {},
                                                       std::uint64_t generation = 0) = 0;
};

/// Runs graph and engine publication on an admitted CUDA device.
class CudaExportRuntime final : public ExportRuntime {
public:
  /// Binds the runtime to a resolved compute configuration and optional diagnostics destination.
  explicit CudaExportRuntime(DirectComputeConfiguration, services::RuntimeDiagnosticTarget = {});
  /// Attempts retirement during destruction and preserves unsafe CUDA resources when completion
  /// cannot be established.
  ~CudaExportRuntime() override;
  /// Retires export resources on their owning execution context.
  void Close() override;
  /// Checks the CUDA resource owner's unresolved custody state.
  [[nodiscard]] bool HasUnsafeCustody() const noexcept override;
  /// Rejects device mismatch and revalidates model evidence before publishing requested artifacts.
  [[nodiscard]] contracts::ComputeTerminal Run(ExportRunRequest, std::stop_token,
                                               const ComputeProgressSink&,
                                               const ComputeArtifactSink& = {},
                                               std::uint64_t generation = 0) override;

private:
  /// Receives optional execution observations tagged with the operation generation.
  services::RuntimeDiagnosticTarget diagnostics_;
  class Impl;
  /// Owns private CUDA session state across compatible export calls.
  std::unique_ptr<Impl> impl_;
};

/// Delivers replaceable progress updates during an active export.
struct MMLTK_EVENT(Transient) ComputeProgressEvent final {
  /// Captures compute status at the accepted progress update.
  contracts::ComputeUiState snapshot{};
};

/// Reports a critical export state transition or committed artifact.
struct MMLTK_EVENT(Critical) ComputeChanged final {
  /// Carries the operation state after the reported change.
  contracts::ComputeUiState snapshot{};
};

/// Distinguishes transient export progress from critical state publication.
using ComputeSystemEvent = std::variant<ComputeProgressEvent, ComputeChanged>;
/// Creates a uniquely owned export runtime for the resolved device placement.
using ExportRuntimeFactory =
    std::function<std::unique_ptr<ExportRuntime>(DirectComputeConfiguration)>;

/// Owns interactive export jobs and independent inference artifact preparation.
class ExportSystem final {
public:
  /// Specifies the progress and change notifications accepted by export observers.
  using event_type = ComputeSystemEvent;
  /// Borrows settings and model services for its lifetime and installs runtime and placement
  /// policies.
  ExportSystem(SettingsSystem&, ModelSystem&, ExportRuntimeFactory,
               SystemEventSink<event_type> = {},
               DirectComputeResolver = resolve_compute_configuration);
  /// Stops export work before relinquishing its implementation.
  ~ExportSystem();
  /// Checks admitted sources and prepares a compatible inference artifact on the caller’s bound
  /// device and stream. Serialized TensorRT engines cannot be reconverted.
  [[nodiscard]] static AdmittedModelArtifact Prepare(
      AdmittedModelArtifact, backend::models::rfdetr::InferenceArtifactKind, int device,
      backend::ml::runtime::BorrowedCommandStream, std::stop_token, const ComputeProgressSink& = {},
      std::optional<backend::models::rfdetr::DeploymentBuild> deployment = {});
  /// Starts export from current settings and model admission or rejects a busy or invalid request.
  /// @return The export state at admission. Artifact publication is reported separately.
  MMLTK_INTENT [[nodiscard]] contracts::ComputeUiState Start(contracts::ExportWorkflowIntent);
  // CLEANUP-IGNORE: Export exposes its own reflected typed action surface; Validation remains an independently sealed
  // system.
  /// Requests an orderly stop and returns a snapshot while cancellation proceeds.
  MMLTK_INTENT [[nodiscard]] contracts::ComputeUiState Stop() noexcept;
  /// Stops the export worker and retires runtime resources without propagating exceptions.
  void Shutdown() noexcept;
  /// Returns a synchronized copy of export progress, output paths and outcome.
  MMLTK_SNAPSHOT(64U * 1024U) [[nodiscard]] contracts::ComputeUiState snapshot() const;

private:
  class Impl;
  /// Keeps job control and mutable export resources private to this system.
  std::unique_ptr<Impl> impl_;
};
MMLTK_REFLECT_FIELDS(ComputeProgressEvent)
MMLTK_REFLECT_FIELDS(ComputeChanged)
}  // namespace mmltk::controller
