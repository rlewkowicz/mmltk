#pragma once
#include <cstdint>
#include <expected>
#include <filesystem>
#include <span>
#include "src/frameworks/serialization/cbor_wire.h"
#include "src/controller/contracts/gui_settings_states.h"
#include "src/controller/contracts/settings.h"
#include "src/controller/contracts/settings_commands.h"
namespace mmltk::controller::contracts {
inline constexpr frameworks::serialization::wire::Limits kLiveSettingsPersistenceLimits{.max_bytes = 64U * 1024U, .max_items = 4096, .max_depth = 32};
enum class SettingsMutationError : std::uint8_t {
 InvalidPath,
 TypeMismatch,
 OutOfRange,
 CrossFieldViolation,
};
[[nodiscard]] inline GuiSettingsState default_gui_settings_state() {
 GuiSettingsState state{};
 state.apply_defaults();
 return state;
}
[[nodiscard]] std::expected<void, SettingsMutationError> apply_gui_settings_values(GuiSettingsState& state, std::span<const SettingsValueUpdate> updates, bool validate = true);
[[nodiscard]] bool live_settings_fit_persistence(const LiveViewState&) noexcept;
[[nodiscard]] bool gui_settings_valid(const GuiSettingsState& state) noexcept;
[[nodiscard]] std::filesystem::path resolve_validation_source(const GuiSettingsState& state);
[[nodiscard]] LiveSaveSelection live_save_selection(const GuiSettingsState&, backend::imaging::VisualExtent crop);
[[nodiscard]] bool apply_live_policy_edit(backend::media::live::LiveDetectionPolicy&, const backend::media::live::LivePolicyMutation&);
[[nodiscard]] ExploreSourceFact resolve_explore_source(const GuiSettingsState& state);
}  // namespace mmltk::controller::contracts
