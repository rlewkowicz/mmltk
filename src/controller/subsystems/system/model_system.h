#pragma once
#include "backend/models/rfdetr/core/class_artifact.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <utility>
#include <variant>
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/model/model.h"
#include "controller/services/artifact_store.h"
#include "controller/services/settings/settings_system.h"
#include "controller/runtime/local_run.h"
#include "frameworks/reflection/reflected_field_policy.h"

// CLEANUP-IGNORE: Model events form a canonical reflected vocabulary distinct from Dataset artifact progress and
// terminal facts.
namespace mmltk::controller {
/// Reports model selection progress without transferring private file evidence.
struct MMLTK_EVENT(Transient) ModelProgressChanged final {
  /// Identifies the model selection attempt producing this update.
  std::uint64_t generation = 0U;
  /// Indicates whether the selection worker remains active.
  bool active = false;
  /// Carries the outcome current when progress was sampled.
  contracts::ModelSelectionResult terminal{};
  /// Describes the accepted acquisition or inspection progress.
  contracts::ModelProgress progress{};
};

/// Publishes the settled state of a model selection.
struct MMLTK_EVENT(Critical) ModelChanged final {
  /// Carries the selected model and its public operation result.
  contracts::ModelUiState snapshot{};
};

/// Retains private file evidence alongside the public model selection. Keep the evidence private
/// through workflow settlement.
struct ModelArtifactAdmission final {
  /// Exposes validated model facts to consuming workflows.
  contracts::ModelSelection selection{};
  /// Pins the exact admitted files until the consuming workflow settles.
  backend::models::rfdetr::ArtifactEvidence evidence{};
  /// Installs the selection key and optional inspection device and rejects invalid results.
  void Accept(contracts::ModelSelectionKey, std::optional<std::int32_t> inspection_device);
};

/// Obtains model facts and retained artifact evidence for a selection.
class ModelRuntime {
public:
  /// Allows disposal of the selected model acquisition implementation.
  virtual ~ModelRuntime() = default;
  /// Acquires or inspects a model with cooperative cancellation and progress reporting.
  [[nodiscard]] virtual ModelArtifactAdmission Acquire(
      const contracts::ModelSelectionKey&, const std::filesystem::path&, int inspection_device,
      std::stop_token, const std::function<void(const contracts::ModelProgress&)>&) = 0;
};

/// Resolves preset or custom model artifacts and inspects their class metadata.
class ArtifactModelRuntime final : public ModelRuntime {
public:
  /// Uses the default artifact service for model acquisition.
  ArtifactModelRuntime() = default;

  /// Takes ownership of a configured artifact store.
  explicit ArtifactModelRuntime(services::ArtifactStore store) : store_(std::move(store)) {}

  /// Acquires and inspects pretrained artifacts or resolves scratch encoder weights, deferring
  /// scratch class layout and query sizing to dataset admission.
  [[nodiscard]] ModelArtifactAdmission Acquire(
      const contracts::ModelSelectionKey&, const std::filesystem::path&, int inspection_device,
      std::stop_token, const std::function<void(const contracts::ModelProgress&)>&) override;

private:
  // CLEANUP-IGNORE: The model runtime owns an artifact store, while the dataset runtime additionally owns typed
  // compiler diagnostics; merging the sealed runtimes would erase their domain boundaries.
  /// Provides artifact resolution and acquisition across model selections.
  services::ArtifactStore store_;
};

/// Owns interactive model selection and supplies independent admissions to workflows.
class ModelSystem final {
public:
  /// Distinguishes transient model progress from a critical selection change.
  using event_type = std::variant<ModelProgressChanged, ModelChanged>;
  /// Creates an independently owned model acquisition service.
  using RuntimeFactory = std::function<std::unique_ptr<ModelRuntime>()>;
  // CLEANUP-IGNORE: ModelSystem is a sealed typed selection system; Dataset and compute systems retain their own
  // direct intent and snapshot APIs.
  /// Requires a runtime factory and borrows settings throughout model selection.
  ModelSystem(SettingsSystem&, RuntimeFactory, SystemEventSink<event_type> = {});
  /// Releases the selection worker and retained model evidence.
  ~ModelSystem();
  /// Starts asynchronous selection from the requested workflow and rejects invalid or concurrent
  /// requests.
  /// @return The selection state while the model worker resolves the requested artifact.
  MMLTK_INTENT [[nodiscard]] contracts::ModelUiState Select(contracts::ModelSelectionRequest);
  /// Requests selection cancellation and returns the current model state.
  MMLTK_INTENT [[nodiscard]] contracts::ModelUiState Stop() noexcept;
  /// Stops and joins the model worker before dependent services retire.
  void Shutdown() noexcept;
  /// Copies public model state under the selection lock.
  MMLTK_SNAPSHOT(contracts::kModelUiStateByteBudget)
  [[nodiscard]] contracts::ModelUiState snapshot() const;
  /// Returns the installed selection without its private file custody.
  [[nodiscard]] contracts::ModelSelection selection() const;
  /// Copies the selection and retained evidence together under one lock.
  [[nodiscard]] ModelArtifactAdmission admission() const;
  /// Uses a fresh runtime for a compatible valid projection, then validates the result and records
  /// the requested inspection device when applicable.
  [[nodiscard]] ModelArtifactAdmission Acquire(
      const contracts::ModelSettingsProjection&, int device, std::stop_token,
      const std::function<void(const contracts::ModelProgress&)>&) const;

private:
  /// Publishes progress only while a selection is active.
  void progress(const contracts::ModelProgress&) noexcept;
  /// Installs selection and evidence together and discards the runtime on rejection.
  [[nodiscard]] direct::LocalRun::Notification Settle(contracts::ModelSelectionResult,
                                                      ModelArtifactAdmission);
  /// Provides the current workflow projection used to resolve model inputs.
  SettingsSystem& settings_;
  /// Supplies acquisition runtimes for interactive and independent requests.
  RuntimeFactory factory_;
  /// Receives progress observations and deferred selection results.
  SystemEventSink<event_type> events_;
  /// Keeps selection facts and file evidence consistent across readers.
  mutable std::mutex mutex_;
  /// Stores public selection, generation and operation status.
  contracts::ModelUiState state_{};
  /// Keeps the installed artifact generation alive between requests.
  backend::models::rfdetr::ArtifactEvidence evidence_;
  /// Reuses the interactive acquisition service until rejection.
  std::unique_ptr<ModelRuntime> runtime_;
  /// Owns the asynchronous model selection and its cancellation channel.
  direct::LocalRun run_;
};
MMLTK_REFLECT_FIELDS(ModelProgressChanged)
MMLTK_REFLECT_FIELDS(ModelChanged)
}  // namespace mmltk::controller
