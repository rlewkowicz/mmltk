#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "backend/data/loading/compiled_route.h"
#include "backend/data/loading/data_loading_options.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/media/live/live_sample_settings.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/learning_profile.h"
#include "common/system/dma_storage.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "gui_settings_states.h"
#include "controller/contracts/workflow/live_slot_target.h"
#include "settings_commands.h"
#include "controller/contracts/workflow/view_state.h"
#include "frameworks/gpu/cuda/device_inventory.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/dma_facts.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "mmltk/frameworks/reflection/member_relation.h"

namespace mmltk::controller::contracts {
/// Byte budget for publishing a settings snapshot to the UI.
inline constexpr std::size_t kSettingsUiStateByteBudget = 64U * 1024U;
/// Maximum bytes retained for a setup explanation or refusal.
inline constexpr std::size_t kSetupDetailCapacity = 512U;
/// Current stage or final disposition of a system setup operation.
enum class SetupPhase : std::uint8_t {
  /// No setup operation has been started.
  Idle,
  /// Inspecting local capabilities and recovery information.
  Checking,
  /// Waiting for a capture session suitable for qualification.
  WaitingForCapture,
  /// Waiting for permission to perform a host operation.
  Authorizing,
  /// An admitted setup operation is in progress.
  Running,
  /// The requested setup step finished successfully.
  Complete,
  /// Required permission was withheld.
  Denied,
  /// The setup operation stopped on request.
  Cancelled,
  /// Setup ended with a reported error.
  Failed,
  /// The final host effect or continued validity of the result cannot be established.
  Uncertain
};

/// Observed host setup, graphics, capture and storage facts published together for inspection.
struct SystemInfo final {
  /// Snapshot version required when starting a new setup action.
  std::uint64_t revision{};
  /// Identity used to target cancellation of the active setup operation.
  std::uint64_t operation{};
  /// Setup request responsible for the current report.
  SetupAction action{};
  /// Progress or disposition of that action.
  SetupPhase phase{};
  /// Bounded explanation of setup progress or failure.
  MMLTK_MAX_BYTES(kSetupDetailCapacity) std::string detail;
  /// Reported kernel release string.
  MMLTK_MAX_BYTES(128U) std::string kernel;
  /// Reported graphics driver version.
  MMLTK_MAX_BYTES(128U) std::string driver;
  /// Identity of the selected DMA package.
  MMLTK_MAX_BYTES(64U) std::string package;
  /// Boot identity associated with the observed verification state.
  MMLTK_MAX_BYTES(64U) std::string boot;
  /// Request token correlating this setup transaction with its response.
  MMLTK_MAX_BYTES(64U) std::string nonce;
  /// Graphics session against which capture evidence is evaluated.
  MMLTK_MAX_BYTES(128U) std::string graphics_session;
  /// Whether the package's boot artifacts have been installed.
  bool installed{};
  /// Whether the current running configuration has verified DMA capabilities.
  bool live_verified{};
  /// Whether the selected host configuration requires a reboot.
  bool reboot_required{};
  /// Whether the application must restart after revocation or a mismatch between verified and
  /// running device state.
  bool restart_required{};
  /// Whether the application identity has been enrolled for setup.
  bool application_enrolled{};
  /// Whether the current boot is running a DMA trial.
  bool running_trial{};
  /// Whether a DMA trial has been selected for boot.
  bool armed_trial{};
  /// Whether stock boot selection has been restored.
  bool restored{};
  /// Validity of USB capture evidence for the current session and exporter.
  frameworks::gpu::DmaState usb_proof{};
  /// Validity of desktop capture evidence for the current session and exporter.
  frameworks::gpu::DmaState desktop_proof{};
  /// Number of slots in the shared DMA pool layout.
  std::uint32_t slot_count = frameworks::gpu::kDmaSlots;
  /// Storage capacity of each DMA slot in bytes.
  std::uint32_t slot_bytes = frameworks::gpu::kDmaSlotBytes;
  /// Per-device DMA capabilities within the CUDA inventory bound.
  MMLTK_MAX_ITEMS(frameworks::gpu::kCudaDeviceCapacity)
  std::vector<frameworks::gpu::DmaCapability> devices;
  /// Up to sixteen observed access routes for active compiled source readers.
  MMLTK_MAX_ITEMS(16U) std::vector<backend::data::CompiledRoute> readers;
  /// Whether active readers exceeded the displayed route limit.
  bool readers_truncated{};
  /// Optional launch-time override of compiled input transfer policy.
  std::optional<backend::data::SourceTransfer> source_override;
  /// Persisted Explore loading preferences before applying a launch override.
  backend::data::DataLoadingOptions saved_explore;
  /// Bounded storage volume observations from the setup check.
  MMLTK_MAX_ITEMS(16U) std::vector<common::system::DmaVolume> volumes;
  /// Why storage inspection or admission could not proceed.
  MMLTK_MAX_BYTES(kSetupDetailCapacity) std::string storage_refusal;
  /// Why compiled generation recovery could not be inspected.
  MMLTK_MAX_BYTES(kSetupDetailCapacity) std::string recovery_refusal;
  /// Number of pending tensor generations in the inspected output directory.
  std::uint32_t pending{};
  /// Number of published tensor generations found during inspection.
  std::uint32_t published{};
  /// Number of superseded tensor generations retained for recovery.
  std::uint32_t previous{};
  /// Number of tensor generations classified as damaged.
  std::uint32_t damaged{};
  /// Compare the complete setup snapshot including device, route and recovery evidence.
  bool operator==(const SystemInfo&) const = default;
};
MMLTK_REFLECT_ENUM(SetupPhase)
MMLTK_REFLECT_FIELDS(SystemInfo)

/// Resolved destination and sizing policy for saving live samples.
struct LiveSaveSelection final {
  /// Output size and resize policy applied to captured samples.
  backend::media::live::LiveSaveFormat format{};
  /// Compiled source supplying bin information when a learning crop is absent.
  ExploreSourceFact source{};
  /// Whether an explicit bin override replaced the Explore source.
  bool explicit_bin = false;
  /// Pixel dimensions of the selected capture or learning region.
  backend::imaging::VisualExtent crop{};
  /// Output location requested in live sample settings.
  std::string destination;
  /// Zero-based learning region index when saving a selected crop.
  std::optional<std::uint16_t> learning_crop{};
  /// Compare format, source, crop selection and destination.
  bool operator==(const LiveSaveSelection&) const = default;
};

/// Installed settings plus the catalogs and derived execution facts needed by the UI.
struct SettingsUiState final {
  /// Available learning configurations for training controls.
  backend::models::rfdetr::LearningProfileCatalog learning_profiles{};
  /// Selectable live setups including room for the built-in profile.
  MMLTK_MAX_ITEMS(kLiveProfileCapacity + 1) std::vector<LiveProfileName> live_profiles {};
  /// Maximum number of model slots available to a live session.
  std::uint32_t live_model_capacity = backend::media::live::kLiveModelSlots;
  /// Bounded device inventory used for execution choices.
  MMLTK_MAX_ITEMS(mmltk::frameworks::gpu::kCudaDeviceCapacity)
  std::vector<mmltk::frameworks::gpu::CudaDeviceFact> cuda_devices{};
  /// Version of the installed settings represented by this snapshot.
  std::uint64_t revision = 0U;
  /// Version distinguishing changes to live detection policy.
  std::uint64_t live_policy_version = 0U;
  /// Version protecting edits against changes in live slot membership.
  std::uint64_t live_membership_version{};
  /// Complete native settings currently installed by the service.
  GuiSettingsState settings_state{};
  /// Resolved execution choices for training.
  mmltk::backend::models::rfdetr::ExecutionFacts train_execution{};
  /// Distribution of training batches across participating devices.
  mmltk::backend::models::rfdetr::TrainingBatchDistribution training_batch_distribution{};
  /// Execution facts for validation performed during training.
  mmltk::backend::models::rfdetr::ExecutionFacts training_validation_execution{};
  /// Execution facts for an independent validation run.
  mmltk::backend::models::rfdetr::ExecutionFacts validation_execution{};
  /// Resolved prediction execution settings.
  mmltk::backend::models::rfdetr::ExecutionFacts prediction_execution{};
  /// Selected Explore dataset and its resolved compiled path.
  ExploreSourceFact explore_source{};
  /// Effective compiled validation input after applying fallback rules.
  MMLTK_MAX_PATH_BYTES std::string validation_source;
  /// Compare installed values, catalogs, versions and derived workflow facts.
  bool operator==(const SettingsUiState&) const = default;
};

/// Immutable input to compute request construction that distinguishes installed settings from a
/// default value.
struct SettingsMaterializationFacts final {
  /// Settings captured together at the installed revision.
  GuiSettingsState settings{};
  /// Version used to bind compute work to those settings.
  std::uint64_t revision = 0U;
  /// Whether the service has installed a settings revision.
  bool loaded = false;
  /// Compare both the captured values and their installation status.
  bool operator==(const SettingsMaterializationFacts&) const = default;
};
MMLTK_REFLECT_FIELDS(SettingsUiState)
MMLTK_REFLECT_FIELDS(SettingsMaterializationFacts)
/// Project the selected slot and membership version together from a settings snapshot.
using LiveSlotTargetRelation = frameworks::reflection::StaticMemberRelation<
    SettingsUiState, LiveSlotTarget,
    frameworks::reflection::field_declarations<LiveSlotTarget>().size(),
    frameworks::reflection::MemberRelationEntry<
        frameworks::reflection::member_path<&SettingsUiState::settings_state,
                                            &GuiSettingsState::workflows,
                                            &WorkflowSettingsState::live, &LiveModelSlot::slot>,
        &LiveSlotTarget::slot>,
    frameworks::reflection::MemberRelationEntry<&SettingsUiState::live_membership_version,
                                                &LiveSlotTarget::membership_version>>;
static_assert(LiveSlotTargetRelation::valid());

/// Return a versioned target for edits to the current live model.
[[nodiscard]] inline constexpr LiveSlotTarget live_slot_target(
    const SettingsUiState& settings) noexcept {
  LiveSlotTarget target;
  LiveSlotTargetRelation::Project(settings, target);
  return target;
}
}  // namespace mmltk::controller::contracts
