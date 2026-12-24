#pragma once
#include <cstddef>
#include <ostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
namespace mmltk::controller::browser {
// Studio references preserve native member spelling. The separate byte prefix
// keeps escaped segments disjoint from every ordinary Rust identifier.
[[nodiscard]] constexpr std::string settings_accessor_segment(const std::string_view name) {
 constexpr auto initial = [](char byte) { return byte == '_' || (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z'); };
 bool identifier = !name.empty() && initial(name.front());
 for (const char byte : name) identifier = identifier && (initial(byte) || (byte >= '0' && byte <= '9'));
 if (identifier) return "field_" + std::string(name);
 constexpr std::string_view hex = "0123456789abcdef";
 std::string result = "bytes_";
 for (const unsigned char byte : name) {
  result += hex[byte >> 4U];
  result += hex[byte & 15U];
 }
 return result;
}
template <class Visitor>
void visit_settings_accessor(std::string_view path, Visitor&& visitor) {
 for (;;) {
  const auto separator = path.find('.');
  const auto segment = path.substr(0, separator);
  visitor(segment, settings_accessor_segment(segment));
  if (separator == std::string_view::npos) return;
  path.remove_prefix(separator + 1U);
 }
}
[[nodiscard]] inline std::string settings_accessor(const std::string_view path) {
 std::string qualified = "settings_access";
 visit_settings_accessor(path, [&](std::string_view, const std::string& module) { qualified += "::" + module; });
 return qualified + "::FIELD";
}
// The reflected visitor is depth first. Keep an optional record's presence
// constant in its own module and its descendants in distinct child modules.
class SettingsAccessorModules final {
public:
 explicit SettingsAccessorModules(std::ostream& output) : output_(output) {}
 template <class Registry>
 void Open(std::string_view path, Registry& symbols) {
  std::size_t depth = 0;
  std::string scope = "settings_access";
  visit_settings_accessor(path, [&](std::string_view segment, const std::string& module) {
   if (depth == open_.size() || open_[depth] != module) {
    Close(depth);
    if (!symbols.Reserve(scope, module, segment)) throw std::logic_error("noncontiguous settings module in " + scope);
    output_ << "pub mod " << module << " {\n";
    open_.push_back(module);
   }
   scope += "::" + module;
   ++depth;
  });
  Close(depth);
  if (!symbols.Reserve(scope, "FIELD", path)) throw std::logic_error("duplicate settings accessor in " + scope);
 }
 void Close(const std::size_t depth = 0) {
  while (open_.size() > depth) {
   output_ << "}\n";
   open_.pop_back();
  }
 }

private:
 std::ostream& output_;
 std::vector<std::string> open_;
};
}  // namespace mmltk::controller::browser
