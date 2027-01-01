#pragma once
#include <cstddef>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "binding_writer.h"

namespace mmltk::controller::browser {
/// Keep native spelling for simple identifiers and hex-encode other bytes under a disjoint prefix.
[[nodiscard]] constexpr std::string settings_accessor_segment(const std::string_view name) {
  constexpr auto initial = [](char byte) {
    return byte == '_' || (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z');
  };
  bool identifier = !name.empty() && initial(name.front());
  for (const char byte : name)
    identifier = identifier && (initial(byte) || (byte >= '0' && byte <= '9'));
  if (identifier)
    return "field_" + std::string(name);
  constexpr std::string_view hex = "0123456789abcdef";
  std::string result = "bytes_";
  for (const unsigned char byte : name) {
    result += hex[byte >> 4U];
    result += hex[byte & 15U];
  }
  return result;
}

/// Visit each dotted segment in order with both its native text and generated module name.
template <class Visitor>
void visit_settings_accessor(std::string_view path, Visitor&& visitor) {
  for (;;) {
    const auto separator = path.find('.');
    const auto segment = path.substr(0, separator);
    visitor(segment, settings_accessor_segment(segment));
    if (separator == std::string_view::npos)
      return;
    path.remove_prefix(separator + 1U);
  }
}

/// Return the fully qualified Rust field constant for a native settings path.
[[nodiscard]] inline std::string settings_accessor(const std::string_view path) {
  std::string qualified = "settings_access";
  visit_settings_accessor(
      path, [&](std::string_view, const std::string& module) { qualified += "::" + module; });
  return qualified + "::FIELD";
}

/// Maintain nested Rust modules during depth-first traversal, separating optional-record presence
/// from descendant constants.
class SettingsAccessorModules final {
public:
  /// Borrow the binding writer and start at the settings access root.
  explicit SettingsAccessorModules(ApplicationBindingWriter& writer) : writer_(writer) {}

  /// Reuse the common path prefix, open missing modules and reserve the field. Reject duplicates
  /// and noncontiguous visits.
  void Open(std::string_view path) {
    std::size_t depth = 0;
    std::string scope = "settings_access";
    visit_settings_accessor(path, [&](std::string_view segment, const std::string& module) {
      if (depth == open_.size() || open_[depth] != module) {
        Close(depth);
        if (!writer_.reserve(scope, module, segment))
          throw std::logic_error("noncontiguous settings module in " + scope);
        writer_.output() << "pub mod " << module << " {\n";
        open_.push_back(module);
      }
      scope += "::" + module;
      ++depth;
    });
    Close(depth);
    if (!writer_.reserve(scope, "FIELD", path))
      throw std::logic_error("duplicate settings accessor in " + scope);
  }

  /// Finish modules deeper than the requested depth, closing the whole stack by default.
  void Close(const std::size_t depth = 0) {
    while (open_.size() > depth) {
      writer_.output() << "}\n";
      open_.pop_back();
    }
  }

private:
  /// Shared output and symbol registry for generated accessors.
  ApplicationBindingWriter& writer_;
  /// Currently open module names in root-to-leaf order.
  std::vector<std::string> open_;
};
}  // namespace mmltk::controller::browser
