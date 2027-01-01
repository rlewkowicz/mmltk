#pragma once
#include <meta>
#include <string>
#include <string_view>

namespace mmltk::frameworks::reflection {
/// Prefix a member identifier with two hyphens and replace each underscore with a hyphen. The
/// returned view refers to static storage.
[[nodiscard]] consteval std::string_view cli_spelling(std::string_view member) {
  std::string result = "--";
  for (const char value : member)
    result += value == '_' ? '-' : value;
  return std::define_static_string(result);
}
}  // namespace mmltk::frameworks::reflection
