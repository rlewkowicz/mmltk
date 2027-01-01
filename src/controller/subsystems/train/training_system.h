#pragma once
#include "frameworks/gpu/memory/device_dma_session.h"
#include <cstdint>
#include <filesystem>
#include "backend/models/rfdetr/training/checkpoint.h"
#include "common/system/execution_policy.h"
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/compute.h"
#include "controller/contracts/provider.h"
#include "controller/services/settings/settings_system.h"
#include "controller/services/vast/vast_client.h"
#include "controller/services/training/train_process_client.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "controller/subsystems/system/dataset_system.h"
#include "controller/runtime/local_run.h"
#include "controller/subsystems/system/model_system.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller {
/// Supplies checkpoint inspection, local process execution and remote provider operations.
class TrainingRuntime {
public:
  /// Supports destruction through the training service interface.
  virtual ~TrainingRuntime() = default;
  /// Reads checkpoint metadata and retains the inspected files with cooperative cancellation.
  [[nodiscard]] virtual mmltk::backend::models::rfdetr::TrainingCheckpointAdmission
  InspectCheckpoint(const std::filesystem::path&, std::stop_token);
  /// Executes a local request and forwards process progress until terminal settlement.
  [[nodiscard]] virtual contracts::ComputeTerminal Train(
      mmltk::backend::models::rfdetr::TrainRequest, std::stop_token,
      const std::function<void(const services::TrainProcessProgress&)>&,
      std::uint64_t generation = 0) = 0;
  /// Looks up provider offers under the supplied preferences and stop token.
  [[nodiscard]] virtual contracts::ProviderQueryResult Query(const contracts::ProviderPreferences&,
                                                             std::stop_token) = 0;
  /// Requests a remote action and reports whether its effect is known.
  [[nodiscard]] virtual contracts::ProviderEffectResult Mutate(
      contracts::ProviderMutation, const contracts::ProviderPreferences&,
      contracts::ProviderOfferIdentity, int instance_id, std::string_view launch_token,
      std::stop_token) = 0;
  /// Determines the effect of an earlier provider request without repeating the mutation.
  [[nodiscard]] virtual contracts::ProviderEffectResult Reconcile(
      const services::VastReconciliationRequest&, std::stop_token) = 0;

protected:
  /// Reports local failures to stderr when the enclosing owner delegates reporting.
  void ReportFailure(std::string_view detail,
                     std::optional<int> status = std::nullopt) const noexcept;

private:
  /// Set once by the enclosing operation before use. Controls stderr reporting without changing
  /// results, cancellation or lifetime.
  bool report_failures_ = true;
  friend class TrainingSystem;
};

/// Configures local training process launch and remote provider access.
struct NativeTrainingConfiguration final {
  /// Supplies the client used to obtain offers and manage instances.
  services::VastProviderClient provider{};
  /// Names the executable required to launch a local training worker.
  std::filesystem::path training_executable;
  /// Accepts optional process and per-rank execution observations.
  services::RuntimeDiagnosticTarget diagnostics{};
  /// Borrows the application DMA session through child launch and retirement.
  const mmltk::frameworks::gpu::DeviceDmaSession* source_memory{};
};

/// Runs native training children and manages remote instances through the configured provider.
class NativeTrainingRuntime final : public TrainingRuntime {
public:
  /// Retains launch options and provider access for subsequent operations.
  explicit NativeTrainingRuntime(NativeTrainingConfiguration);
  /// Supervises the child and preserves a completed model selection despite late cancellation.
  [[nodiscard]] contracts::ComputeTerminal Train(
      mmltk::backend::models::rfdetr::TrainRequest, std::stop_token,
      const std::function<void(const services::TrainProcessProgress&)>&,
      std::uint64_t generation = 0) override;
  /// Converts returned offers to a bounded query result. Provider access or transport exceptions
  /// propagate to the operation owner.
  [[nodiscard]] contracts::ProviderQueryResult Query(const contracts::ProviderPreferences&,
                                                     std::stop_token) override;
  /// Requires provider access. Creates must supply a positive instance ID and existing-instance
  /// mutations are reconciled. Attempted calls that throw have uncertain effects.
  [[nodiscard]] contracts::ProviderEffectResult Mutate(contracts::ProviderMutation,
                                                       const contracts::ProviderPreferences&,
                                                       contracts::ProviderOfferIdentity, int,
                                                       std::string_view, std::stop_token) override;
  /// Queries remote state to resolve an earlier uncertain operation.
  [[nodiscard]] contracts::ProviderEffectResult Reconcile(
      const services::VastReconciliationRequest&, std::stop_token) override;

private:
  /// Keeps process launch and provider dependencies together for the runtime lifetime.
  NativeTrainingConfiguration config_;
};
/// Identifies the operation occupying the training controller's exclusive worker.
enum class TrainingActivity : std::uint8_t {
  /// Permits admission of local or remote work.
  Idle,
  /// A local training process is running or settling.
  Local,
  /// The provider is resolving candidate offers.
  ProviderQuery,
  /// An instance action or reconciliation owns the worker.
  Remote,
};
MMLTK_REFLECT_ENUM(TrainingActivity)

/// Captures training execution, provider state and independent checkpoint inspection.
struct TrainingSnapshot final {
  /// Orders published training observations across operations.
  std::uint64_t revision = 0U;
  /// Reports the active exclusive worker role.
  TrainingActivity activity = TrainingActivity::Idle;
  /// Contains local progress, output paths and terminal status.
  contracts::ComputeUiState local{};
  /// Holds available provider offers and the current selection.
  contracts::ProviderOfferState offers{};
  /// Tracks instance lifecycle and unresolved provider effects.
  contracts::RemoteSessionState remote{};
  /// Contains the latest observed training record when available.
  std::optional<mmltk::backend::models::rfdetr::TrainingRecord> metrics;
  /// Identifies selected training and deployment artifacts.
  mmltk::backend::models::rfdetr::TrainingSources sources;
  /// Reports session persistence health and any degraded-state diagnostic.
  mmltk::backend::models::rfdetr::TrainingPersistence persistence{};
  /// Describes the current checkpoint inspection generation and outcome.
  mmltk::backend::models::rfdetr::TrainingCheckpointInspection inspection;
  /// Checks all public training observations for equality.
  bool operator==(const TrainingSnapshot&) const = default;
};

/// Carries replaceable local progress independently of provider and inspection data.
struct MMLTK_EVENT(Transient) TrainingProgress final {
  /// Orders this progress update against critical training changes.
  std::uint64_t revision = 0U;
  /// Identifies the worker responsible for the reported progress.
  TrainingActivity activity = TrainingActivity::Idle;
  /// Snapshots current local compute progress and output facts.
  contracts::ComputeUiState local{};
  /// Includes the most recently delivered metrics when present.
  std::optional<mmltk::backend::models::rfdetr::TrainingRecord> metrics;
  /// Reports model artifacts available at this point in training.
  mmltk::backend::models::rfdetr::TrainingSources sources;
  /// Carries updated persistence diagnostics alongside process progress.
  mmltk::backend::models::rfdetr::TrainingPersistence persistence{};
};

/// Signals a critical transition in training or provider state.
struct MMLTK_EVENT(Critical) TrainingChanged final {
  /// Contains the full training observation after the transition.
  TrainingSnapshot snapshot{};
};

/// Signals the current inspection worker’s completion. Explicit cancellation returns a new
/// generation directly to the caller.
struct MMLTK_EVENT(Critical) TrainingInspectionChanged final {
  /// Identifies the inspected path, generation and accepted checkpoint or error.
  mmltk::backend::models::rfdetr::TrainingCheckpointInspection inspection;
};
MMLTK_REFLECT_FIELDS(TrainingInspectionChanged)

/// Controls local training, checkpoint restoration, recorded runs and remote provider operations.
class TrainingSystem final {
public:
  /// Distinguishes progress, full state changes and inspection-specific notifications.
  using event_type = std::variant<TrainingProgress, TrainingChanged, TrainingInspectionChanged>;
  /// Selects the payload delivered for frequent training updates.
  using progress_type = TrainingProgress;
  /// Creates a runtime for training, inspection or provider access.
  using RuntimeFactory = std::function<std::unique_ptr<TrainingRuntime>()>;
  /// Borrows workflow services and starts a checkpoint worker under the optional placement policy.
  TrainingSystem(SettingsSystem&, DatasetSystem&, ModelSystem&,
                 std::optional<mmltk::common::system::ExecutionPolicyRequest>, RuntimeFactory,
                 SystemEventSink<event_type> = {}, services::RuntimeDiagnosticTarget = {});
  /// Releases training control and stops the independent inspection worker.
  ~TrainingSystem();
  /// Schedules fresh local training from a settings snapshot with the resume path cleared. Input
  /// validation continues on the worker.
  /// @return The admitted run state. Worker validation and training progress arrive separately.
  MMLTK_INTENT
  [[nodiscard]] TrainingSnapshot Start(contracts::WorkflowIntent<contracts::FeatureId::Train>);
  /// Opens a persisted run directory for synchronized history access.
  MMLTK_INTENT [[nodiscard]] mmltk::backend::models::rfdetr::TrainingOpenedRun OpenRun(
      mmltk::backend::models::rfdetr::TrainingDirectoryQuery);
  /// Reads a requested page from the training run store.
  MMLTK_INTENT [[nodiscard]] mmltk::backend::models::rfdetr::TrainingHistoryPage History(
      mmltk::backend::models::rfdetr::TrainingHistoryQuery);
  /// Queues a nonempty checkpoint path and supersedes any prior inspection.
  MMLTK_INTENT
  [[nodiscard]] mmltk::backend::models::rfdetr::TrainingCheckpointInspection InspectCheckpoint(
      mmltk::backend::models::rfdetr::TrainingCheckpointQuery);
  /// Invalidates checkpoint admissions and cancels queued or ongoing inspection.
  MMLTK_INTENT [[nodiscard]] mmltk::backend::models::rfdetr::TrainingCheckpointInspection
  CancelCheckpointInspection();
  /// Requires idle training and unchanged inspected files. Restores full session settings and
  /// returns a nontransferable capability even for a weights selection.
  MMLTK_INTENT
  [[nodiscard]] mmltk::backend::models::rfdetr::TrainingCheckpointCapability PrepareResume(
      mmltk::backend::models::rfdetr::TrainingCheckpointQuery);
  /// Consumes the prepared resume selection. Rejects changed files, a superseded inspection or
  /// settings pointing to a different checkpoint.
  MMLTK_INTENT [[nodiscard]] TrainingSnapshot Resume(
      mmltk::backend::models::rfdetr::TrainingCheckpointQuery);
  /// Requests cancellation only for active local work and ignores repeated requests.
  MMLTK_INTENT [[nodiscard]] TrainingSnapshot Stop(
      contracts::WorkflowIntent<contracts::FeatureId::Train>) noexcept;
  /// Cancels local training, stops inspection and joins the operation worker.
  void Shutdown() noexcept;
  /// Starts a provider offer search with the current preferences.
  MMLTK_INTENT [[nodiscard]] TrainingSnapshot Query(contracts::ProviderQueryIntent);
  /// Requires an idle worker and a valid offer ID present in the current results.
  MMLTK_INTENT [[nodiscard]] TrainingSnapshot Select(contracts::ProviderOfferIdentity);
  /// Clears idle offers or cancels a running query and removes its selection. Repeated cancellation
  /// and competing operations are busy.
  MMLTK_INTENT [[nodiscard]] TrainingSnapshot Clear(
      // CLEANUP-IGNORE: Provider controls remain explicit reflected intent endpoints with distinct request types.
      contracts::ProviderClearIntent);
  /// Restarts a stopped instance or creates one with current preferences and a selected offer.
  /// Pending reconciliation blocks both actions.
  MMLTK_INTENT [[nodiscard]] TrainingSnapshot StartRemote(contracts::ProviderStartIntent);
  /// Requests shutdown of the known running provider instance.
  MMLTK_INTENT [[nodiscard]] TrainingSnapshot StopRemote(contracts::ProviderStopIntent);
  /// Rechecks the pending provider action and rejects retries without unresolved work.
  MMLTK_INTENT [[nodiscard]] TrainingSnapshot RetryReconciliation();
  /// Returns a coherent copy of training, provider and inspection state.
  MMLTK_SNAPSHOT(mmltk::backend::models::rfdetr::kTrainingProgressWireBytes)
  [[nodiscard]] TrainingSnapshot snapshot() const;

private:
  class Impl;
  /// Owns worker coordination and private checkpoint and provider evidence.
  std::unique_ptr<Impl> impl_;
};
MMLTK_REFLECT_FIELDS(TrainingSnapshot)
MMLTK_REFLECT_FIELDS(TrainingProgress)
MMLTK_REFLECT_FIELDS(TrainingChanged)
}  // namespace mmltk::controller
