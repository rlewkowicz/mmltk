#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>
#include "src/backend/data/loading/compiled_route.h"
#include "src/backend/data/loading/data_loading_options.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/media/live/live_sample_settings.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/common/system/dma_storage.h"
#include "src/controller/contracts/explore_filter.h"
#include "src/controller/contracts/gui_settings_states.h"
#include "src/controller/contracts/settings_commands.h"
#include "src/frameworks/gpu/cuda/device_inventory.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
#include "src/frameworks/gpu/memory/dma_facts.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::controller::contracts {
inline constexpr std::size_t kSettingsUiStateByteBudget = 64U * 1024U;
enum class SetupPhase : std::uint8_t { Idle, Checking, WaitingForCapture, Authorizing, Running, Complete, Denied, Cancelled, Failed, Uncertain };
struct SystemInfo final {
 std::uint64_t revision{}, operation{};
 SetupAction action{};
 SetupPhase phase{};
 MMLTK_MAX_BYTES(512U) std::string detail;
 MMLTK_MAX_BYTES(128U) std::string kernel;
 MMLTK_MAX_BYTES(128U) std::string driver;
 MMLTK_MAX_BYTES(64U) std::string package;
 MMLTK_MAX_BYTES(64U) std::string boot;
 MMLTK_MAX_BYTES(64U) std::string nonce;
 MMLTK_MAX_BYTES(128U) std::string graphics_session;
 bool installed{}, live_verified{}, reboot_required{}, restart_required{};
 bool application_enrolled{}, running_trial{}, armed_trial{}, restored{};
 frameworks::gpu::DmaState usb_proof{}, desktop_proof{};
 std::uint32_t slot_count = frameworks::gpu::kDmaSlots, slot_bytes = frameworks::gpu::kDmaSlotBytes;
 MMLTK_MAX_ITEMS(frameworks::gpu::kCudaDeviceCapacity) std::vector<frameworks::gpu::DmaCapability> devices;
 MMLTK_MAX_ITEMS(16U) std::vector<backend::data::CompiledRoute> readers;
 bool readers_truncated{};
 std::optional<backend::data::SourceTransfer> source_override;
 backend::data::DataLoadingOptions saved_explore;
 MMLTK_MAX_ITEMS(16U) std::vector<common::system::DmaVolume> volumes;
 MMLTK_MAX_BYTES(512U) std::string storage_refusal;
 MMLTK_MAX_BYTES(512U) std::string recovery_refusal;
 std::uint32_t pending{}, published{}, previous{}, damaged{};
 bool operator==(const SystemInfo&) const = default;
};
MMLTK_REFLECT_ENUM(SetupPhase)
MMLTK_REFLECT_FIELDS(SystemInfo)
struct LiveSaveSelection final {
 backend::media::live::LiveSaveFormat format{};
 ExploreSourceFact source{};
 bool explicit_bin = false;
 backend::imaging::VisualExtent crop{};
 std::string destination;
 bool operator==(const LiveSaveSelection&) const = default;
};
struct SettingsUiState final {
 MMLTK_MAX_ITEMS(kLiveProfileCapacity) std::vector<LiveProfileName> live_profiles {};
 MMLTK_MAX_ITEMS(mmltk::frameworks::gpu::kCudaDeviceCapacity) std::vector<mmltk::frameworks::gpu::CudaDeviceFact> cuda_devices {};
 std::uint64_t revision = 0U;
 std::uint64_t live_policy_version = 0U;
 GuiSettingsState settings_state{};
 mmltk::backend::models::rfdetr::ExecutionFacts train_execution{};
 mmltk::backend::models::rfdetr::TrainingBatchDistribution training_batch_distribution{};
 mmltk::backend::models::rfdetr::ExecutionFacts training_validation_execution{};
 mmltk::backend::models::rfdetr::ExecutionFacts validation_execution{};
 mmltk::backend::models::rfdetr::ExecutionFacts prediction_execution{};
 ExploreSourceFact explore_source{};
 MMLTK_MAX_PATH_BYTES std::string validation_source;
 bool operator==(const SettingsUiState&) const = default;
};
// This immutable fact separates installed settings from a default-constructed
// value. Compute systems materialize requests from an installed revision.
struct SettingsMaterializationFacts final {
 GuiSettingsState settings{};
 std::uint64_t revision = 0U;
 bool loaded = false;
 bool operator==(const SettingsMaterializationFacts&) const = default;
};
MMLTK_REFLECT_FIELDS(SettingsUiState)
MMLTK_REFLECT_FIELDS(SettingsMaterializationFacts)
}  // namespace mmltk::controller::contracts
