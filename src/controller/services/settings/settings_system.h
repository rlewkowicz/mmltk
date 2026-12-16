#pragma once
#include <optional>
#include "src/backend/data/loading/data_loading_options.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <condition_variable>
#include <thread>
#include <stop_token>
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
#include <mutex>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include "src/backend/media/live/live_capture_geometry.h"
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/contracts/compute.h"
#include "src/controller/contracts/explore_filter.h"
#include "src/controller/contracts/gui_settings_mutation.h"
#include "src/controller/contracts/provider.h"
#include "src/controller/contracts/settings.h"
#include "src/controller/contracts/settings_commands.h"
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/services/settings/settings_location.h"
namespace mmltk::controller::services {
enum class SettingsTerminal : std::uint8_t {
 Applied,
 Rejected,
 PersistenceFailed,
 NotLoaded,
};
struct SettingsMutationResult final {
 SettingsTerminal terminal = SettingsTerminal::NotLoaded;
 std::uint64_t revision = 0U;
 std::string detail{};
 [[nodiscard]] bool applied() const noexcept { return terminal == SettingsTerminal::Applied; }
};
}  // namespace mmltk::controller::services
namespace mmltk::controller {
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] SettingsChanged final {
 contracts::SettingsUiState snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] SetupChanged final {
 contracts::SystemInfo info{};
};
struct LivePolicyCandidate final {
 std::uint64_t version{};
 float inherited_confidence = backend::media::live::kDefaultLiveConfidence;
 backend::media::live::LiveDetectionPolicy policy{};
};
struct ExploreSettingsCandidate final {
 std::uint64_t version = 0U;
 mmltk::backend::data::DataLoadingOptions loading;
 int device_id = 0;
 ExploreFilterPreferences preferences{};
 contracts::WorkflowOutputSelection output{};
 mmltk::backend::models::rfdetr::GpuAugmentationConfig augmentation{};
 bool augmentation_preview_enabled = false;
 bool show_original_dimensions = false;
};
// Explicit domain edit data; SettingsSystem alone admits and mutates the candidate.
struct ExploreSettingsEdit final {
 std::optional<ExploreFilterUpdate> preferences{};
 std::optional<bool> augmentation_enabled{};
 std::optional<bool> show_original_dimensions{};
 std::optional<ExploreClassCatalogIdentity> class_catalog_identity{};
};
struct LiveProfileRecord final {
 MMLTK_MINIMUM(std::uint32_t, 1) MMLTK_MAXIMUM(std::uint32_t, 1) std::uint32_t version = 1;
 contracts::LiveViewState live;
};
MMLTK_REFLECT_FIELDS(LiveProfileRecord)
class SettingsSystem final {
public:
 struct CalibrationSourcePrecondition {
  std::string_view path;
  backend::models::rfdetr::CalibrationSource expected;
 };
 using event_type = std::variant<SettingsChanged, SetupChanged>;
 using settings_surface = SettingsSurface<&contracts::SettingsUiState::settings_state, &contracts::default_gui_settings_state>;
 explicit SettingsSystem(SystemEventSink<event_type> events = {}, std::vector<mmltk::frameworks::gpu::CudaDeviceFact> devices = {}, const frameworks::gpu::DeviceDmaSession* memory = nullptr,
  std::function<frameworks::gpu::CaptureGraphics()> graphics = {});
 ~SettingsSystem();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] contracts::SystemInfo Setup(contracts::SetupRequest);
 void StopSetup() noexcept;
 void JoinSetup() noexcept;
 [[nodiscard]] services::SettingsMutationResult Load(services::SettingsLocation, std::optional<mmltk::backend::data::SourceTransfer> source_transfer_override = std::nullopt);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] contracts::SettingsUiState Update(contracts::SettingsUpdateRequest);
 [[nodiscard]] contracts::SettingsUiState Update(contracts::SettingsUpdateRequest, std::optional<CalibrationSourcePrecondition>);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] contracts::SettingsUiState Reset(contracts::SettingsResetRequest);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] contracts::SettingsUiState LiveProfile(contracts::LiveProfileRequest);
 [[nodiscard]] services::SettingsMutationResult Retry();
 [[= contracts::reflection::Snapshot{contracts::kSettingsUiStateByteBudget}]] [[nodiscard]] contracts::SettingsUiState snapshot() const;
 [[nodiscard]] contracts::ValidationDisplaySettings validation_display_settings() const;
 void require_loaded() const;
 void LockTrainingConfiguration(std::uint64_t revision);
 void UnlockTrainingConfiguration() noexcept;
 [[nodiscard]] contracts::SettingsMaterializationFacts materialization_facts() const;
 [[nodiscard]] contracts::ProviderPreferences provider_preferences() const;
 void RestoreTrainingCheckpoint(mmltk::backend::models::rfdetr::TrainRequest, const std::filesystem::path&);
 [[nodiscard]] LivePolicyCandidate live_policy_candidate() const;
 [[nodiscard]] LivePolicyCandidate CommitLivePolicy(std::uint64_t version, const backend::media::live::LivePolicyMutation&);
 [[nodiscard]] ExploreSettingsCandidate explore_settings_candidate() const;
 [[nodiscard]] ExploreSettingsCandidate Update(const ExploreSettingsCandidate&, const ExploreSettingsEdit&);

private:
 friend class LiveSystem;
 [[nodiscard]] std::shared_ptr<frameworks::gpu::CaptureQualification> BeginCapture();
 // Installation and receiver selection share the same linearization point.
 [[nodiscard]] bool PublishForLiveSettings(std::uint64_t version, const backend::media::live::LiveDisplaySettings&, bool enabled, std::function_ref<void()> publish) const;
 [[nodiscard]] LivePolicyCandidate PublishLivePolicy(const LivePolicyCandidate&);
 [[nodiscard]] LivePolicyCandidate PersistLivePolicy(const LivePolicyCandidate&, bool valid);
 void SaveLiveCrops(std::vector<backend::media::live::LiveCropPlacement>);
 void BindLiveProfile(const backend::media::live::LiveSpatialBinding&);
 [[nodiscard]] contracts::GuiSettingsState mutation_candidate() const;
 [[nodiscard]] services::SettingsMutationResult persist(contracts::GuiSettingsState, bool preserve_retry_on_failure = false, std::optional<std::vector<contracts::LiveProfileName>> profiles = {});
 void publish(const services::SettingsMutationResult&) noexcept;
 void setup_worker(std::stop_token);
 void inspect_local(contracts::SystemInfo&) const;
 void inspect_confirmations(contracts::SystemInfo&) const;
 void setup_progress(contracts::SystemInfo&);
 std::mutex mutation_mutex_;
 mutable std::mutex mutex_;
 SystemEventSink<event_type> events_;
 contracts::SettingsUiState state_{};
 contracts::GuiSettingsState retry_snapshot_{};
 std::optional<mmltk::backend::data::SourceTransfer> source_transfer_override_{};
 services::SettingsLocation location_{std::string_view{}};
 std::uint64_t candidate_version_ = 0U;
 bool loaded_ = false;
 bool training_locked_ = false;
 bool retryable_ = false;
 services::SettingsMutationResult terminal_{};
 const frameworks::gpu::DeviceDmaSession* memory_{};
 std::function<frameworks::gpu::CaptureGraphics()> graphics_;
 std::mutex setup_mutex_;
 std::condition_variable_any setup_ready_;
 contracts::SystemInfo info_;
 std::shared_ptr<frameworks::gpu::CaptureQualification> qualification_;
 std::optional<frameworks::gpu::CaptureReceipt> usb_, desktop_;
 bool armed_{};
 std::stop_source cancel_setup_;
 bool setup_pending_{}, setup_busy_{}, setup_closed_{};
 std::jthread setup_thread_;
};
MMLTK_REFLECT_FIELDS(SettingsChanged)
MMLTK_REFLECT_FIELDS(SetupChanged)
}  // namespace mmltk::controller
