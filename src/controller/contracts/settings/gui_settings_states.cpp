#include "gui_settings_states.h"
#include <concepts>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include "settings_vocabulary.h"
#include "frameworks/reflection/record_projection.h"

namespace mmltk::controller::contracts {
namespace {
/// Compare opaque values directly, ordered collections elementwise and structured settings through
/// reflected fields.
template <class T>
[[nodiscard]] bool equal_value(const T& left, const T& right) noexcept {
  /// Unqualified type used to select the value, collection or record comparison.
  using Value = std::remove_cvref_t<T>;
  if constexpr (mmltk::frameworks::reflection::kOpaqueRelationStorage<Value>) {
    return left == right;
  } else if constexpr (std::is_arithmetic_v<Value> || std::is_enum_v<Value> ||
                       std::same_as<Value, std::string> ||
                       std::same_as<Value, std::filesystem::path>) {
    return left == right;
  } else if constexpr (settings_vocabulary::is_optional<Value>::value) {
    return left.has_value() == right.has_value() &&
           (!left.has_value() || equal_value(*left, *right));
  } else if constexpr (requires {
                         left.size();
                         left.begin();
                         left.end();
                       }) {
    if (left.size() != right.size())
      return false;
    auto right_item = right.begin();
    for (const auto& left_item : left)
      if (!equal_value(left_item, *right_item++))
        return false;
    return true;
  } else if constexpr (settings_vocabulary::is_leaf_v<Value>) {
    return left == right;
  } else {
    bool equal = true;
    frameworks::reflection::visit_record_fields<Value>([&]<class Field>(const auto&) {
      if (equal)
        equal = equal_value(left.*Field::pointer, right.*Field::pointer);
    });
    return equal;
  }
}
}  // namespace

bool GuiSettingsState::operator==(const GuiSettingsState& other) const noexcept {
  return equal_value(*this, other);
}
}  // namespace mmltk::controller::contracts
