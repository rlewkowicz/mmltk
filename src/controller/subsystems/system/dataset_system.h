#pragma once
#include <array>
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/imaging/resample/image_resize.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/contracts/artifact.h"
#include "src/controller/services/artifact_store.h"
#include "src/controller/services/diagnostics/runtime_diagnostics.h"
#include "src/controller/services/settings/settings_system.h"
#include "src/controller/runtime/local_run.h"
namespace mmltk::controller {
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::LatestState}]] DatasetProgress final {
 contracts::ArtifactCompileState snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] DatasetChanged final {
 contracts::ArtifactUiState snapshot{};
};
class DatasetRuntime {
public:
 virtual ~DatasetRuntime() = default;
 [[nodiscard]] virtual services::ArtifactCompileResult Compile(const services::ArtifactCompileRequest&, std::stop_token, const std::function<void(const contracts::ArtifactProgress&)>&) = 0;
 [[nodiscard]] virtual contracts::ArtifactInspection Inspect(const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>&, std::string_view, std::uint32_t, std::stop_token) = 0;
};
class ArtifactDatasetRuntime final : public DatasetRuntime {
public:
 ArtifactDatasetRuntime();
 explicit ArtifactDatasetRuntime(services::ArtifactStore, services::RuntimeDiagnosticTarget = {});
 [[nodiscard]] services::ArtifactCompileResult Compile(const services::ArtifactCompileRequest&, std::stop_token, const std::function<void(const contracts::ArtifactProgress&)>&) override;
 [[nodiscard]] contracts::ArtifactInspection Inspect(const std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>&, std::string_view, std::uint32_t, std::stop_token) override;

private:
 services::ArtifactStore store_;
 services::RuntimeDiagnosticTarget diagnostics_{};
};
struct CompiledImageGeometry final {
 backend::imaging::VisualExtent extent{};
 backend::imaging::resample::ImageResizeMode resize{};
 bool operator==(const CompiledImageGeometry&) const = default;
};
class DatasetSystem final {
public:
 using event_type = std::variant<DatasetProgress, DatasetChanged>;
 using progress_type = contracts::ArtifactCompileState;
 using RuntimeFactory = std::function<std::unique_ptr<DatasetRuntime>()>;
 DatasetSystem(SettingsSystem&, RuntimeFactory, SystemEventSink<event_type> = {});
 ~DatasetSystem();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] contracts::ArtifactUiState Compile(contracts::WorkflowIntent<contracts::FeatureId::Train>);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] contracts::ArtifactUiState Stop() noexcept;
 void Shutdown() noexcept;
 // A fresh descriptor pins one artifact throughout header and section validation.
 // A missing path returns no geometry; malformed and inaccessible artifacts report the cause.
 [[nodiscard]] std::optional<CompiledImageGeometry> ReadImageGeometry(const std::filesystem::path&) const;
 [[nodiscard]] contracts::ArtifactInspection Inspect(std::array<std::filesystem::path, contracts::kArtifactSplitCapacity>, std::string, std::uint32_t, std::stop_token = {});
 [[= contracts::reflection::Snapshot{contracts::kArtifactUiStateByteBudget}]] [[nodiscard]] contracts::ArtifactUiState snapshot() const;

private:
 enum class DatasetActivity : std::uint8_t {
  None,
  Inspect,
  Compile,
 };
 void progress(const contracts::ArtifactProgress&) noexcept;
 [[nodiscard]] direct::LocalRun::Notification changed(std::optional<contracts::ArtifactUiState>);
 SettingsSystem& settings_;
 RuntimeFactory factory_;
 SystemEventSink<event_type> events_;
 mutable std::mutex mutex_;
 DatasetActivity activity_ = DatasetActivity::None;
 contracts::ArtifactUiState state_{};
 std::unique_ptr<DatasetRuntime> runtime_;
 direct::LocalRun run_;
};
MMLTK_REFLECT_FIELDS(DatasetProgress)
MMLTK_REFLECT_FIELDS(DatasetChanged)
}  // namespace mmltk::controller
