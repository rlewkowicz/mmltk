#pragma once
#include <nlohmann/json.hpp>
#include <concepts>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <string>
#include <string_view>
#include "gui_settings_states.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::controller::contracts {
/// Version tag required in the persisted GUI settings document.
inline constexpr std::uint32_t kGuiSettingsSchemaVersion = 9U;

/// Implementation of typed conversions between native settings and external JSON.
namespace settings_json_detail {
/// Derive adapter membership from the persisted aggregate, its workflow states and their sources
/// independently of JSON keys.
template <class T>
consteval bool adapter_type() {
  bool supported = std::same_as<T, GuiSettingsState>;
  mmltk::frameworks::reflection::visit_materialized_members<GuiSettingsState>(
      [&]<class Declaration>(const auto&) {
        /// Type of a top-level setting checked for direct conversion support.
        using Member = typename Declaration::member_type;
        if constexpr (std::is_class_v<Member> && !std::same_as<Member, WorkflowSettingsState>)
          supported = supported || std::same_as<T, Member>;
      });
  mmltk::frameworks::reflection::visit_materialized_members<WorkflowSettingsState>(
      [&]<class Declaration>(const auto&) {
        /// Workflow type whose source selection may also need a JSON adapter.
        using Workflow = typename Declaration::member_type;
        supported = supported || std::same_as<T, Workflow>;
        if constexpr (requires(Workflow value) { value.source; })
          supported = supported || std::same_as<T, decltype(Workflow::source)>;
      });
  return supported;
}
}  // namespace settings_json_detail
/// Types with native settings persistence adapters discovered from the aggregate.
template <class T>
concept GuiSettingsJsonAdapter = settings_json_detail::adapter_type<T>();

namespace settings_json_detail {
// Each canonical type instantiates ordinary external-format conversion
// declarations. Hidden-friend lookup avoids a second handwritten type inventory.
// The overloads are intentionally non-template functions defined in gui_settings.cpp.
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wnon-template-friend"
#endif
/// Borrow a state and destination to select the concrete writer by argument-dependent lookup.
template <GuiSettingsJsonAdapter State>
struct JsonWrite final {
  /// JSON destination modified during conversion.
  nlohmann::json& json;
  /// Read-only settings value retained by the caller throughout the write.
  const State& state;
  friend void convert(JsonWrite);
};

/// Borrow a document and destination to select the concrete reader by argument-dependent lookup.
template <GuiSettingsJsonAdapter State>
struct JsonRead final {
  /// Caller-owned document read during conversion.
  const nlohmann::json& json;
  /// Native destination populated by the selected reader.
  State& state;
  friend void convert(JsonRead);
};
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif
}  // namespace settings_json_detail

/// Write a supported settings value through its concrete external-format adapter.
template <GuiSettingsJsonAdapter State>
void to_json(nlohmann::json& json, const State& state) {
  convert(settings_json_detail::JsonWrite<State>{json, state});
}

/// Decode a supported settings type into the supplied destination, propagating conversion errors.
template <GuiSettingsJsonAdapter State>
void from_json(const nlohmann::json& json, State& state) {
  convert(settings_json_detail::JsonRead<State>{json, state});
}

/// Encode the current view, UI and workflows with the supported schema version.
[[nodiscard]] nlohmann::json snapshot_gui_settings(const GuiSettingsState& state);
/// Normalize and apply a document to a copy. Conversion errors leave the original settings intact.
void apply_gui_settings(const nlohmann::json& j, GuiSettingsState& state);
/// Return the normalized document for freshly initialized settings.
[[nodiscard]] nlohmann::json default_gui_settings_document();

/// Conversion result for the raw object whose durable revision the store checks before conversion.
struct GuiSettingsConversion final {
  /// Document after schema checks and normalization, before any model repairs.
  nlohmann::json normalized;
  /// Reserialized settings when available. Migration or repair can defer serialization until the
  /// store writes.
  std::optional<nlohmann::json> canonical{};
  /// Whether the stored document needs rewriting after normalization, repair or comparison.
  bool repair_required{};
};

/// Parse a settings file or return no document when opening or decoding fails.
[[nodiscard]] std::optional<nlohmann::json> read_gui_settings_document(const std::string& path);
/// Convert and repair the raw document into a candidate. On error report the path and leave state
/// unchanged.
[[nodiscard]] std::optional<GuiSettingsConversion> convert_gui_settings_document(
    const std::string& path, const nlohmann::json& raw, GuiSettingsState& state);
/// Return false on read or conversion failure. On success optionally return the normalized document
/// and rewrite flag.
[[nodiscard]] bool load_gui_settings_file(const std::string& path, GuiSettingsState& state,
                                          nlohmann::json* normalized_document = nullptr,
                                          bool* repair_required = nullptr);
}  // namespace mmltk::controller::contracts
