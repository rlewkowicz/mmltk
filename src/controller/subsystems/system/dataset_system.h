#pragma once
#include <array>
#include "backend/data/compiled/compiled_image_geometry.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/artifact.h"
#include "controller/services/artifact_store.h"
#include "controller/services/diagnostics/runtime_diagnostics.h"
#include "controller/services/settings/settings_system.h"
#include "controller/runtime/local_run.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::controller {
/// Publishes the latest accepted compiler progress for a dataset generation.
struct MMLTK_EVENT(LatestState) DatasetProgress final {
  /// Captures compilation activity and progress at the reported revision.
  contracts::ArtifactCompileState snapshot{};
};

/// Announces a critical dataset operation result.
struct MMLTK_EVENT(Critical) DatasetChanged final {
  /// Includes compilation outcome and the available artifact inspection.
  contracts::ArtifactUiState snapshot{};
};

/// Provides cancellable dataset compilation and inspection for the controller.
class DatasetRuntime {
public:
  /// Supports destruction through the dataset runtime interface.
  virtual ~DatasetRuntime() = default;
  /// Compiles the selected dataset while reporting progress and honoring cancellation.
  [[nodiscard]] virtual services::ArtifactCompileResult Compile(
      const services::ArtifactCompileRequest&, std::stop_token,
      const std::function<void(const contracts::ArtifactProgress&)>&) = 0;
  /// Checks split artifacts against the preset and pixel resolution under the supplied stop token.
  [[nodiscard]] virtual contracts::ArtifactInspection Inspect(
      const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>&, std::string_view,
      std::uint32_t, std::stop_token) = 0;
};

/// Uses the artifact store for dataset compilation and split inspection.
class ArtifactDatasetRuntime final : public DatasetRuntime {
public:
  /// Initializes dataset operations with the default artifact store.
  ArtifactDatasetRuntime();
  /// Adopts a store and optional runtime diagnostics destination.
  explicit ArtifactDatasetRuntime(services::ArtifactStore, services::RuntimeDiagnosticTarget = {});
  /// Builds a compiled dataset through the store with cancellation and progress forwarding.
  [[nodiscard]] services::ArtifactCompileResult Compile(
      const services::ArtifactCompileRequest&, std::stop_token,
      const std::function<void(const contracts::ArtifactProgress&)>&) override;
  /// Obtains compatibility facts for the requested artifact paths and model geometry.
  [[nodiscard]] contracts::ArtifactInspection Inspect(
      const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>&, std::string_view,
      std::uint32_t, std::stop_token) override;

private:
  /// Owns the artifact service reused across dataset requests.
  services::ArtifactStore store_;
  /// Routes optional compiler observations to the configured diagnostics target.
  services::RuntimeDiagnosticTarget diagnostics_{};
};

/// Serializes dataset compilation and inspection while publishing current artifact status.
class DatasetSystem final {
public:
  /// Combines replaceable compiler progress with critical dataset changes.
  using event_type = std::variant<DatasetProgress, DatasetChanged>;
  /// Defines the compilation-only snapshot delivered during progress.
  using progress_type = contracts::ArtifactCompileState;
  /// Creates a runtime when dataset work needs a new service instance.
  using RuntimeFactory = std::function<std::unique_ptr<DatasetRuntime>()>;
  /// Borrows settings, requires a runtime factory and accepts an optional event sink.
  DatasetSystem(SettingsSystem&, RuntimeFactory, SystemEventSink<event_type> = {});
  /// Releases dataset job control and the cached runtime.
  ~DatasetSystem();
  /// Starts compilation from training settings and refuses invalid or conflicting work.
  MMLTK_INTENT [[nodiscard]] contracts::ArtifactUiState Compile(
      contracts::WorkflowIntent<contracts::FeatureId::Train>);
  /// Requests cancellation and returns the latest dataset state without waiting.
  MMLTK_INTENT [[nodiscard]] contracts::ArtifactUiState Stop() noexcept;
  /// Cancels compilation and joins its worker before teardown.
  void Shutdown() noexcept;
  /// Validates geometry through one pinned descriptor, returning empty for missing paths and
  /// reporting malformed or inaccessible input.
  [[nodiscard]] std::optional<backend::data::CompiledImageGeometry> ReadImageGeometry(
      const std::filesystem::path&) const;
  /// Inspects distinct normalized splits exclusively, returns empty on observed cancellation and
  /// throws for unavailable or invalid results.
  [[nodiscard]] contracts::ArtifactInspection Inspect(
      std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>, std::string,
      std::uint32_t, std::stop_token = {});
  /// Returns a synchronized copy of compilation status and inspection results.
  MMLTK_SNAPSHOT(contracts::kArtifactUiStateByteBudget)
  [[nodiscard]] contracts::ArtifactUiState snapshot() const;

private:
  /// Identifies which operation currently owns the shared dataset runtime.
  enum class DatasetActivity : std::uint8_t {
    /// Allows either inspection or compilation to claim the runtime.
    None,
    /// Reserves the service for synchronous compatibility inspection.
    Inspect,
    /// Reserves the service until the compilation worker settles.
    Compile,
  };
  /// Publishes admitted compiler progress without propagating observer failures.
  void progress(const contracts::ArtifactProgress&) noexcept;
  /// Lazily creates the dataset runtime and rejects an unavailable factory result.
  [[nodiscard]] DatasetRuntime& runtime();
  /// Supplies the training settings captured for compilation.
  SettingsSystem& settings_;
  /// Creates replacement services after invalid results or runtime failures.
  RuntimeFactory factory_;
  /// Receives the latest compiler progress and settled dataset changes.
  SystemEventSink<event_type> events_;
  /// Protects activity admission and shared artifact state.
  mutable std::mutex mutex_;
  /// Excludes simultaneous inspection and compilation.
  DatasetActivity activity_ = DatasetActivity::None;
  /// Holds the latest dataset revision, progress and compatible artifact facts.
  contracts::ArtifactUiState state_{};
  /// Caches the service while its outputs remain valid.
  std::unique_ptr<DatasetRuntime> runtime_;
  /// Owns compilation scheduling, stop signaling and worker lifetime.
  direct::LocalRun run_;
};
MMLTK_REFLECT_FIELDS(DatasetProgress)
MMLTK_REFLECT_FIELDS(DatasetChanged)
}  // namespace mmltk::controller
