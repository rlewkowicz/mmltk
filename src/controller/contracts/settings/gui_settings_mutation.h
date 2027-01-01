#pragma once
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include "frameworks/serialization/cbor_wire.h"
#include "gui_settings_states.h"
#include "settings.h"
#include "settings_commands.h"

namespace mmltk::controller::contracts {
/// Live persistence budget of 64 KiB, 4096 items and 32 nesting levels.
inline constexpr frameworks::serialization::wire::Limits kLiveSettingsPersistenceLimits{
  .max_bytes = 64U * 1024U, .max_items = 4096, .max_depth = 32};
/// Reason a requested settings edit could not be applied.
enum class SettingsMutationError : std::uint8_t {
  /// Unknown, repeated or otherwise ineligible setting path.
  InvalidPath,
  /// The supplied wire value cannot represent the destination type.
  TypeMismatch,
  /// The value exceeds a declared limit or allowed range.
  OutOfRange,
  /// Individually decoded fields violate a combined settings constraint.
  CrossFieldViolation,
  /// The live edit refers to a superseded slot or membership version.
  StaleLiveSlot,
};

/// Construct the native defaults without loading a persisted document.
[[nodiscard]] inline GuiSettingsState default_gui_settings_state() {
  return {};
}

/// Apply a nonempty batch to a copy and commit only if all edits and combined constraints succeed.
[[nodiscard]] std::expected<void, SettingsMutationError> apply_gui_settings_values(
    GuiSettingsState& state, std::span<const SettingsValueUpdate> updates);

/// Explicit edits that affect how the settings service completes a training update.
struct SettingsEditEffects {
  /// Whether the request selected a training profile.
  bool train_profile_selected{};
  /// Whether the request explicitly supplied the training lane setting.
  bool lanes_supplied{};
};

/// Edit only an isolated candidate. The service must finish session and membership changes and
/// validate before persistence.
[[nodiscard]] std::expected<SettingsEditEffects, SettingsMutationError> prepare_gui_settings_update(
    GuiSettingsState& candidate, const GuiSettingsState& installed,
    const SettingsUpdateRequest& request, std::uint64_t live_membership_version);
/// Return false if the live state cannot be converted into its bounded persisted record.
[[nodiscard]] bool live_settings_fit_persistence(const LiveViewState&) noexcept;
/// Check native field limits and relationships across workflows without propagating exceptions.
[[nodiscard]] bool gui_settings_valid(const GuiSettingsState& state) noexcept;
/// Use the explicit validation input or fall back to the training workflow's effective validation
/// split.
[[nodiscard]] std::filesystem::path resolve_validation_source(const GuiSettingsState& state);
/// A selected learning crop overrides bin settings. If its region is missing, retain the index with
/// an empty extent.
[[nodiscard]] LiveSaveSelection live_save_selection(
    const GuiSettingsState&, backend::imaging::VisualExtent crop,
    std::span<const backend::imaging::VisualRegion> regions = {});
/// Apply one live detection edit atomically, rejecting invalid relationships or oversized persisted
/// policies.
[[nodiscard]] bool apply_live_policy_edit(backend::media::live::LiveDetectionPolicy&,
                                          const backend::media::live::LivePolicyMutation&);
/// Resolve the chosen split or custom path and report availability from path presence alone.
[[nodiscard]] ExploreSourceFact resolve_explore_source(const GuiSettingsState& state);
}  // namespace mmltk::controller::contracts
