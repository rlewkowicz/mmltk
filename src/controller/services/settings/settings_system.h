#pragma once
#include <span>
#include <optional>
#include "backend/data/loading/data_loading_options.h"
#include <cstdint>
#include <filesystem>
#include <functional>
#include <condition_variable>
#include <thread>
#include <stop_token>
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include <mutex>
#include <memory>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include "backend/media/live/live_capture_geometry.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/provider.h"
#include "controller/contracts/settings/settings.h"
#include "controller/contracts/settings/settings_commands.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "settings_location.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller::services {
/// Outcome of applying a settings candidate.
enum class SettingsTerminal : std::uint8_t {
  /// The settings owner installed the requested state.
  Applied,
  /// The proposed change did not satisfy admission requirements.
  Rejected,
  /// Loading or committing the candidate failed without installing a new version.
  PersistenceFailed,
  /// Settings have yet to become available for mutation.
  NotLoaded,
};

/// Terminal decision and installed revision returned by settings operations.
struct SettingsMutationResult final {
  /// Indicates whether the operation installed its candidate.
  SettingsTerminal terminal = SettingsTerminal::NotLoaded;
  /// Installed version associated with this decision.
  std::uint64_t revision = 0U;
  /// Explanation of rejection, unavailability or persistence failure.
  std::string detail{};

  /// Return true only when the candidate was applied.
  [[nodiscard]] bool applied() const noexcept { return terminal == SettingsTerminal::Applied; }
};
}  // namespace mmltk::controller::services

namespace mmltk::controller {
/// Critical application notification of an installed settings change.
struct MMLTK_EVENT(Critical) SettingsChanged final {
  /// Projected state including effective execution and loading choices.
  contracts::SettingsUiState snapshot{};
};

/// Critical notification of hardware setup progress or completion.
struct MMLTK_EVENT(Critical) SetupChanged final {
  /// System information associated with the observed setup revision.
  contracts::SystemInfo info{};
};

/// Versioned live detection policy prepared for conditional editing.
struct LivePolicyCandidate final {
  /// Installed policy version required for committing changes.
  std::uint64_t version{};
  /// Display confidence used by rules that inherit their threshold.
  float inherited_confidence = backend::media::live::kDefaultLiveConfidence;
  /// Detection configuration captured at this version.
  backend::media::live::LiveDetectionPolicy policy{};
};

/// Versioned Explore preferences and effective execution inputs for a domain edit.
struct ExploreSettingsCandidate final {
  /// Candidate lifetime used to reject stale Explore requests.
  std::uint64_t version = 0U;
  /// Effective data access options including any transfer override.
  mmltk::backend::data::DataLoadingOptions loading;
  /// GPU ordinal selected for gallery execution.
  int device_id = 0;
  /// Current filtering options for visible samples.
  ExploreFilterPreferences preferences{};
  /// Selected output configuration for Explore.
  contracts::WorkflowOutputSelection output{};
  /// Training augmentation configuration used by the preview.
  mmltk::backend::models::rfdetr::GpuAugmentationConfig augmentation{};
  /// Display augmented examples while browsing training data.
  bool augmentation_preview_enabled = false;
  /// Include original image dimensions in the gallery view.
  bool show_original_dimensions = false;
};

/// Explicit edit inputs validated and applied exclusively by the settings owner.
struct ExploreSettingsEdit final {
  /// Optional replacement or adjustment of gallery filters.
  std::optional<ExploreFilterUpdate> preferences{};
  /// Optional change to training augmentation preview.
  std::optional<bool> augmentation_enabled{};
  /// Optional change to source-dimension visibility.
  std::optional<bool> show_original_dimensions{};
  /// Catalog identity accompanying a filter edit, invalid without preferences.
  std::optional<ExploreClassCatalogIdentity> class_catalog_identity{};
};

/// Persisted named profile containing a complete live view.
struct LiveProfileRecord final {
  /// Profile schema version restricted to one.
  MMLTK_MINIMUM(std::uint32_t, 1) MMLTK_MAXIMUM(std::uint32_t, 1) std::uint32_t version = 1;
  /// Live configuration to restore with capture geometry revalidated.
  contracts::LiveViewState live;
};
MMLTK_REFLECT_FIELDS(LiveProfileRecord)

/// Serializes settings admission, durable mutation, workflow selection and hardware setup.
class SettingsSystem final {
public:
  /// Require calibration input type to remain unchanged while the picker is open.
  struct CalibrationSourcePrecondition {
    /// Borrowed settings path identifying the calibration source field.
    std::string_view path;
    /// Input category observed when opening the picker.
    backend::models::rfdetr::CalibrationSource expected;
  };

  /// Critical settings and setup observations delivered to application listeners.
  using event_type = std::variant<SettingsChanged, SetupChanged>;
  /// Reflected settings subtree paired with its native defaults.
  using settings_surface = SettingsSurface<&contracts::SettingsUiState::settings_state,
                                           &contracts::default_gui_settings_state>;
  /// Retain event and graphics callbacks and borrow the optional DMA session through setup
  /// shutdown, rejecting oversized device inventories.
  explicit SettingsSystem(SystemEventSink<event_type> events = {},
                          std::vector<mmltk::frameworks::gpu::CudaDeviceFact> devices = {},
                          const frameworks::gpu::DeviceDmaSession* memory = nullptr,
                          std::function<frameworks::gpu::CaptureGraphics()> graphics = {});
  /// Cancel and join setup work before releasing settings resources.
  ~SettingsSystem();
  /// With loaded settings, inspect local status, cancel a matching operation or start one worker
  /// request at the current nonzero revision, throwing on stale or conflicting work.
  MMLTK_INTENT [[nodiscard]] contracts::SystemInfo Setup(contracts::SetupRequest);
  /// Close setup admission and request cancellation without joining.
  void StopSetup() noexcept;
  /// Join the setup thread after the caller requests shutdown.
  void JoinSetup() noexcept;
  /// Load validated preferences with an optional runtime-only transfer override, rejecting reload
  /// while training or a live crop session holds settings.
  [[nodiscard]] services::SettingsMutationResult Load(
      services::SettingsLocation,
      std::optional<mmltk::backend::data::SourceTransfer> source_transfer_override = std::nullopt);
  /// Validate and persist a batch before returning the projected state, allowing one to sixteen
  /// training models and rejecting conflicting lane edits.
  MMLTK_INTENT [[nodiscard]] contracts::SettingsUiState Update(contracts::SettingsUpdateRequest);
  /// Apply the batch only if the calibration field still matches the optional precondition,
  /// throwing on changed input type.
  [[nodiscard]] contracts::SettingsUiState Update(contracts::SettingsUpdateRequest,
                                                  std::optional<CalibrationSourcePrecondition>);
  /// Persist all GUI defaults as a full replacement, rejecting reset during training or when
  /// protected live slots would be displaced.
  MMLTK_INTENT [[nodiscard]] contracts::SettingsUiState Reset(contracts::SettingsResetRequest);
  /// Save a named live profile or restore one outside an active capture session, keeping built-in
  /// profiles read-only and revalidating geometry on restore.
  MMLTK_INTENT [[nodiscard]] contracts::SettingsUiState LiveProfile(contracts::LiveProfileRequest);
  /// Apply a versioned live slot operation while protecting referenced occupants.
  MMLTK_INTENT [[nodiscard]] contracts::SettingsUiState LiveSlot(contracts::LiveSlotRequest);
  /// Resubmit the retained persistence candidate or return the previous decision if unavailable.
  [[nodiscard]] services::SettingsMutationResult Retry();
  /// Copy installed settings with effective loading choices and derived execution facts.
  MMLTK_SNAPSHOT(contracts::kSettingsUiStateByteBudget)
  [[nodiscard]] contracts::SettingsUiState snapshot() const;
  /// Copy the display preferences currently installed for validation.
  [[nodiscard]] contracts::ValidationDisplaySettings validation_display_settings() const;
  /// Throw an availability error before successful settings load.
  void require_loaded() const;
  /// Freeze an exact training configuration revision and reject stale or overlapping admissions.
  void LockTrainingConfiguration(std::uint64_t revision);
  /// Release the training lock and optionally select a published checkpoint while preserving
  /// unrelated edits.
  void UnlockTrainingConfiguration(const std::filesystem::path& published_session = {});
  /// Copy installed preferences, effective transfer policy, revision and load status.
  [[nodiscard]] contracts::SettingsMaterializationFacts materialization_facts() const;
  /// Require loaded settings and capture one coherent set of workflow inputs.
  [[nodiscard]] contracts::SettingsMaterializationFacts capture_workflow() const;
  /// Return configured provider image, launch template and enabled GPU families or defaults before
  /// load.
  [[nodiscard]] contracts::ProviderPreferences provider_preferences() const;
  /// Restore and persist a reusable training session unless training configuration is locked.
  void RestoreTrainingCheckpoint(mmltk::backend::models::rfdetr::TrainRequest,
                                 const std::filesystem::path&,
                                 const std::filesystem::path& selected_artifact = {});
  /// Copy installed detection policy, confidence and edit version.
  [[nodiscard]] LivePolicyCandidate live_policy_candidate() const;
  /// Apply a versioned detection edit, rejecting stale edits and conflicts with a pending model or
  /// policy change.
  [[nodiscard]] LivePolicyCandidate CommitLivePolicy(
      std::uint64_t version, const backend::media::live::LivePolicyMutation&);
  /// Capture pending or installed gallery preferences with their edit version and effective loading
  /// policy.
  [[nodiscard]] ExploreSettingsCandidate explore_settings_candidate() const;
  /// Validate a domain edit against the supplied candidate version and return refreshed Explore
  /// inputs.
  [[nodiscard]] ExploreSettingsCandidate Update(const ExploreSettingsCandidate&,
                                                const ExploreSettingsEdit&);

private:
  friend class LiveSystem;

  /// Tracks live slot occupants protected by active and pending crop routes.
  struct CropSession {
    /// Slots referenced by current capture, edit or retained crop history.
    backend::media::live::LiveProtectedSlots retained{};
    /// An admitted crop change awaits final settlement.
    bool pending{};
  };

  /// Start a single crop session at the installed settings revision and retain its protected slots
  /// until the caller releases the session.
  [[nodiscard]] std::shared_ptr<CropSession> StartCrops(std::uint64_t revision,
                                                        backend::media::live::LiveProtectedSlots);
  /// Reserve occupied route slots through algorithm admission and persistence, rejecting a missing
  /// session, absent slots or a stale supplied membership version.
  void ReserveCrops(std::span<const backend::media::live::LiveCropRoute>,
                    std::optional<std::uint64_t> version);
  /// Replace temporary reservations with the final retained occupant set.
  void SettleCrops(backend::media::live::LiveProtectedSlots);
  /// Weak access to reservations owned by the active capture session.
  std::weak_ptr<CropSession> crop_session_;
  /// Consume an armed qualification once, returning empty when idle and throwing on stale graphics
  /// or unsettled verification.
  [[nodiscard]] std::shared_ptr<frameworks::gpu::CaptureQualification> BeginCapture();
  /// Invoke the callback under the installation lock only if policy version, display and enablement
  /// still match, returning false on mismatch.
  [[nodiscard]] bool PublishForLiveSettings(std::uint64_t version,
                                            const backend::media::live::LiveDisplaySettings&,
                                            bool enabled, std::function_ref<void()> publish) const;
  /// Submit an already prepared live policy through versioned persistence.
  [[nodiscard]] LivePolicyCandidate PublishLivePolicy(const LivePolicyCandidate&);
  /// Check edit validity and installed policy ordering before saving the candidate.
  [[nodiscard]] LivePolicyCandidate PersistLivePolicy(const LivePolicyCandidate&, bool valid);
  /// Save only crop routes protected by the pending session, rejecting expired assignments and
  /// invalid geometry.
  void SaveLiveCrops(std::vector<backend::media::live::LiveCropPlacement>);
  /// Bind reusable profile recipes to a new session only for matching source kind, source extent
  /// and sampled geometry.
  void BindLiveProfile(const backend::media::live::LiveSpatialBinding&);
  /// Require loaded state under the settings lock or throw the supplied explanation.
  void RequireLoadedLocked(const char* detail = "settings are not loaded") const;
  /// Capture installed workflow facts with the effective transfer override while locked.
  [[nodiscard]] contracts::SettingsMaterializationFacts materialization_locked() const;
  /// Borrow a failed pending candidate when retryable, otherwise the installed preferences.
  [[nodiscard]] const contracts::GuiSettingsState& pending_or_installed_locked() const noexcept;
  /// Copy installed settings after checking that loading succeeded.
  [[nodiscard]] contracts::GuiSettingsState mutation_candidate() const;
  /// Stage bounded state, enforce admission constraints and install only after successful durable
  /// publication.
  [[nodiscard]] services::SettingsMutationResult persist(
      contracts::GuiSettingsState, bool preserve_retry_on_failure = false,
      std::optional<std::vector<contracts::LiveProfileName>> profiles = {},
      bool replace_live = false);
  /// Persist the candidate and unlock mutation before notifying listeners.
  void persist_and_publish(std::unique_lock<std::mutex>&, contracts::GuiSettingsState&&);
  /// Publish applied state or throw with the failed mutation detail.
  void publish_applied(const services::SettingsMutationResult&);
  /// Notify listeners on success and return the original decision.
  [[nodiscard]] services::SettingsMutationResult publish_result(services::SettingsMutationResult);
  /// Deliver a fresh settings snapshot through the nonthrowing event path.
  void publish() noexcept;
  /// Run admitted hardware operations and publish progress until shutdown.
  void setup_worker(std::stop_token);
  /// Refresh local device, data reader and transfer facts and evaluate restart requirements.
  void inspect_local(contracts::SystemInfo&) const;
  /// Recheck USB and desktop receipts against current graphics and exporter identities.
  void inspect_confirmations(contracts::SystemInfo&) const;
  /// Publish versioned setup observations for the active operation.
  void setup_progress(contracts::SystemInfo&);
  /// Serializes candidate derivation and persistence against competing mutations.
  std::mutex mutation_mutex_;
  /// Protects installed preferences, versions and pending retry state.
  mutable std::mutex mutex_;
  /// Receives installed settings and setup observations.
  SystemEventSink<event_type> events_;
  /// Last successfully installed UI snapshot.
  contracts::SettingsUiState state_{};
  /// Private candidate retained after a failed durable write.
  contracts::GuiSettingsState retry_snapshot_{};
  /// Runtime transfer choice applied without rewriting saved preferences.
  std::optional<mmltk::backend::data::SourceTransfer> source_transfer_override_{};
  /// Owned path bytes for loading and saving settings.
  services::SettingsLocation location_{std::string_view{}};
  /// Edit version tracking changes to both installed and retryable candidates.
  std::uint64_t candidate_version_ = 0U;
  /// Durable state has been admitted for workflow use.
  bool loaded_ = false;
  /// An admitted training run protects its request and model selection.
  bool training_locked_ = false;
  /// A failed candidate remains available for resubmission.
  bool retryable_ = false;
  /// Retry must invalidate live slot identities as a complete replacement.
  bool retry_replaces_live_ = false;
  /// Most recent mutation disposition reused when no retry is pending.
  services::SettingsMutationResult terminal_{};
  /// Optional borrowed GPU DMA session used for setup inspection and capture.
  const frameworks::gpu::DeviceDmaSession* memory_{};
  /// Callback resolving the active graphics binding for qualification.
  std::function<frameworks::gpu::CaptureGraphics()> graphics_;
  /// Serializes setup commands, cancellation and receipt updates.
  std::mutex setup_mutex_;
  /// Signals queued setup work to the waiting worker.
  std::condition_variable_any setup_ready_;
  /// Current setup snapshot including revision and operation progress.
  contracts::SystemInfo info_;
  /// Shared confirmation state for the active capture verification.
  std::shared_ptr<frameworks::gpu::CaptureQualification> qualification_;
  /// Most recent USB capture proof subject to revalidation.
  std::optional<frameworks::gpu::CaptureReceipt> usb_;
  /// Most recent desktop capture proof subject to revalidation.
  std::optional<frameworks::gpu::CaptureReceipt> desktop_;
  /// The next capture may claim the waiting qualification.
  bool armed_{};
  /// Cooperative cancellation source for the current setup operation.
  std::stop_source cancel_setup_;
  /// An admitted operation awaits worker pickup.
  bool setup_pending_{};
  /// Setup is occupied by an outstanding request.
  bool setup_busy_{};
  /// Shutdown prevents further setup commands.
  bool setup_closed_{};
  /// Lazily started worker servicing hardware setup operations.
  std::jthread setup_thread_;
};
MMLTK_REFLECT_FIELDS(SettingsChanged)
MMLTK_REFLECT_FIELDS(SetupChanged)
}  // namespace mmltk::controller
