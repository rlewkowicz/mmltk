#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "backend/media/live/live_capture_geometry.h"
#include <cstddef>
#include <cstdint>
#include <optional>
#include "backend/models/rfdetr/contract/execution_plan.h"
#include <inplace_vector>
#include <string>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/serialization/serialization.h"

namespace mmltk::controller::contracts {
/// Maximum encoded settings path length in bytes.
inline constexpr std::size_t kMaxSettingsPathBytes = 512U;
/// Byte limit on a single flat settings payload.
inline constexpr std::size_t kMaxSettingsFlatValueBytes = 16U * 1024U;
/// Maximum item count in a flat settings value.
inline constexpr std::size_t kMaxSettingsFlatValueItems = 64U;

/// One typed edit addressed by its reflected settings path.
struct SettingsValueUpdate final {
  /// Bounded path to the mutable setting.
  MMLTK_MAX_BYTES(kMaxSettingsPathBytes) std::string path;
  /// Bounded scalar or collection payload decoded using the destination's field policy.
  MMLTK_MAX_BYTES(kMaxSettingsFlatValueBytes)
  MMLTK_MAX_ITEMS(kMaxSettingsFlatValueItems)
  mmltk::frameworks::serialization::wire::FlatValue value;
};

/// Maximum flat edits carried in one settings request.
inline constexpr std::size_t kMaxSettingsUpdates = 64U;

/// Cross-workflow update combining field edits with optional training and live targeting
/// information.
struct[[= reflection::all_feature_scope()]] SettingsUpdateRequest final {
  /// Zero-based live model slot addressed by the edits, defaulting to the primary slot.
  MMLTK_MAXIMUM(std::uint32_t, backend::media::live::kLiveModelSlots - 1)
  std::optional<std::uint32_t> live_slot;
  /// Membership version observed when preparing live edits.
  std::uint64_t live_membership_version{};
  /// Optional explicit training lane configuration submitted alongside scalar settings.
  std::optional<mmltk::backend::models::rfdetr::TrainLaneConfiguration> lane_configuration;
  /// Requested number of training models, from one through the supported maximum.
  MMLTK_MINIMUM(std::uint32_t, 1)
  MMLTK_MAXIMUM(std::uint32_t, mmltk::backend::models::rfdetr::kMaximumTrainingModels)
  std::optional<std::uint32_t> training_model_count;
  /// Ordered batch of at most 64 reflected field edits.
  MMLTK_MAX_ITEMS(kMaxSettingsUpdates)
  [[= reflection::direct::SettingsUpdateValues{}]] std::inplace_vector<SettingsValueUpdate,
                                                                       kMaxSettingsUpdates>
      updates;
};

/// Request restoration of native settings defaults from any feature.
struct[[= reflection::all_feature_scope()]] SettingsResetRequest final {};
/// Operation available through system setup controls.
enum class SetupAction : std::uint8_t {
  /// Read current system information and refresh local facts when idle.
  Inspect,
  /// Inspect capabilities, storage and recovery state without changing host setup.
  Check,
  /// Request installation of the selected DMA package.
  Install,
  /// Request verification of the running DMA configuration.
  Verify,
  /// Request restoration of stock boot selection.
  Restore,
  /// Ask the identified active setup operation to stop.
  Cancel,
  /// Qualify a capture route against the current presentation session.
  Capture
};

/// System setup command with version and cancellation targeting.
struct[[= reflection::all_feature_scope()]] SetupRequest final {
  /// Select the setup behavior and its authorization requirements.
  SetupAction action{};
  /// Current system information revision required to initiate work.
  std::uint64_t revision{};
  /// Active operation identifier required when cancelling setup.
  std::uint64_t operation{};
};
MMLTK_REFLECT_ENUM(SetupAction)
MMLTK_REFLECT_FIELDS(SetupRequest)
/// Action on a named live configuration.
enum class LiveProfileOperation : std::uint8_t {
  /// Persist the current live configuration under the requested name.
  Save,
  /// Install the selected live profile into settings.
  Load
};
/// Maximum number of stored live profiles excluding the built-in choice.
inline constexpr std::size_t kLiveProfileCapacity = 128;
/// Maximum byte length of a live profile name.
inline constexpr std::size_t kLiveProfileNameBytes = 96;

/// Identify a saved configuration or the application's built-in profile.
struct LiveProfileName final {
  /// Nonempty display name limited to 96 bytes.
  MMLTK_MIN_BYTES(1) MMLTK_MAX_BYTES(kLiveProfileNameBytes) std::string name = "Live setup";
  /// Whether this entry denotes the built-in configuration.
  bool builtin{};
  /// Compare both the name and built-in status.
  bool operator==(const LiveProfileName&) const = default;
};
/// Requested change to live model membership or selection.
enum class LiveSlotOperation : std::uint8_t {
  /// Create an unoccupied slot and select it for editing.
  Add,
  /// Remove a secondary model after its crops have been reassigned.
  Remove,
  /// Make an existing model the editable slot.
  Select
};

/// Edit live model slots only against the settings revision observed by the caller.
struct[[= reflection::feature_scope(FeatureId::Live)]] LiveSlotRequest final {
  /// Membership change or selection to perform.
  LiveSlotOperation operation = LiveSlotOperation::Select;
  /// Zero-based slot within the live model capacity. Slot zero cannot be removed.
  MMLTK_MAXIMUM(std::uint32_t, backend::media::live::kLiveModelSlots - 1) std::uint32_t slot {};
  /// Settings revision checked before modifying the slot set.
  std::uint64_t revision{};
};
MMLTK_REFLECT_ENUM(LiveSlotOperation)
MMLTK_REFLECT_FIELDS(LiveSlotRequest)

/// Save or load a named live profile.
struct[[= reflection::feature_scope(FeatureId::Live)]] LiveProfileRequest final {
  /// Choose whether to persist or install the profile.
  LiveProfileOperation operation = LiveProfileOperation::Save;
  /// Name and built-in status of the requested configuration.
  LiveProfileName profile;
};
MMLTK_REFLECT_ENUM(LiveProfileOperation)
MMLTK_REFLECT_FIELDS(LiveProfileName)
MMLTK_REFLECT_FIELDS(LiveProfileRequest)
MMLTK_REFLECT_FIELDS(SettingsValueUpdate)
MMLTK_REFLECT_FIELDS(SettingsUpdateRequest)
MMLTK_REFLECT_FIELDS(SettingsResetRequest)
}  // namespace mmltk::controller::contracts
