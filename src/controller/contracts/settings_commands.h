#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <optional>
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include <inplace_vector>
#include <string>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/contracts/workflows.h"
#include "src/frameworks/serialization/serialization.h"
namespace mmltk::controller::contracts {
inline constexpr std::size_t kMaxSettingsPathBytes = 512U;
inline constexpr std::size_t kMaxSettingsFlatValueBytes = 16U * 1024U;
inline constexpr std::size_t kMaxSettingsFlatValueItems = 64U;
struct SettingsValueUpdate final {
 MMLTK_MAX_BYTES(kMaxSettingsPathBytes) std::string path;
 MMLTK_MAX_BYTES(kMaxSettingsFlatValueBytes) MMLTK_MAX_ITEMS(kMaxSettingsFlatValueItems) mmltk::frameworks::serialization::wire::FlatValue value;
};
inline constexpr std::size_t kMaxSettingsUpdates = 64U;
struct[[= reflection::all_feature_scope()]] SettingsUpdateRequest final {
 std::optional<mmltk::backend::models::rfdetr::TrainLaneConfiguration> lane_configuration;
 MMLTK_MINIMUM(std::uint32_t, 1) MMLTK_MAXIMUM(std::uint32_t, mmltk::backend::models::rfdetr::kMaximumTrainingModels) std::optional<std::uint32_t> training_model_count;
 MMLTK_MAX_ITEMS(kMaxSettingsUpdates)[[= reflection::direct::SettingsUpdateValues{}]] std::inplace_vector<SettingsValueUpdate, kMaxSettingsUpdates> updates;
};
struct[[= reflection::all_feature_scope()]] SettingsResetRequest final {};
enum class SetupAction : std::uint8_t { Inspect, Check, Install, Verify, Restore, Cancel, Capture };
struct[[= reflection::all_feature_scope()]] SetupRequest final {
 SetupAction action{};
 std::uint64_t revision{};
 std::uint64_t operation{};
};
MMLTK_REFLECT_ENUM(SetupAction)
MMLTK_REFLECT_FIELDS(SetupRequest)
enum class LiveProfileOperation : std::uint8_t { Save, Load };
inline constexpr std::size_t kLiveProfileCapacity = 128, kLiveProfileNameBytes = 96;
struct LiveProfileName final {
 MMLTK_MIN_BYTES(1) MMLTK_MAX_BYTES(kLiveProfileNameBytes) std::string name = "Live setup";
 bool operator==(const LiveProfileName&) const = default;
};
struct[[= reflection::feature_scope(FeatureId::Live)]] LiveProfileRequest final {
 LiveProfileOperation operation = LiveProfileOperation::Save;
 LiveProfileName profile;
};
MMLTK_REFLECT_ENUM(LiveProfileOperation)
MMLTK_REFLECT_FIELDS(LiveProfileName)
MMLTK_REFLECT_FIELDS(LiveProfileRequest)
MMLTK_REFLECT_FIELDS(SettingsValueUpdate)
MMLTK_REFLECT_FIELDS(SettingsUpdateRequest)
MMLTK_REFLECT_FIELDS(SettingsResetRequest)
}  // namespace mmltk::controller::contracts
