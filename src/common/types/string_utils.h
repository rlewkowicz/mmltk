#pragma once
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace mmltk::common::types {
/// Require a nonempty sequence containing only the ten ASCII decimal digits.
[[nodiscard]] constexpr bool is_ascii_digits(const std::string_view value) noexcept {
  return !value.empty() && value.find_first_not_of("0123456789") == value.npos;
}

/// Parse a complete decimal integer, returning no value on empty input, overflow or unconsumed
/// characters.
template <class Integer>
[[nodiscard]] std::optional<Integer> parse_integer(const std::string_view text) noexcept {
  if (text.empty())
    return {};
  Integer value{};
  const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
  if (error != std::errc{} || end != text.data() + text.size())
    return {};
  return value;
}

/// Borrow the field value without leading spaces or tabs and without trailing spaces, tabs or line
/// endings.
[[nodiscard]] inline std::string_view trim_http_field_value(std::string_view value) noexcept {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1U);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t' || value.back() == '\r' ||
                            value.back() == '\n')) {
    value.remove_suffix(1U);
  }
  return value;
}

/// Copy the view and lowercase individual bytes using the current C locale.
[[nodiscard]] inline std::string to_lower(const std::string_view value) {
  std::string result(value);
  std::ranges::transform(result, result.begin(), [](const unsigned char character) {
    return static_cast<char>(std::tolower(character));
  });
  return result;
}

/// Compare lengths and all bytes up to the longer input's length without stopping at the first
/// differing byte.
[[nodiscard]] inline bool constant_time_equal(const std::string_view left,
                                              const std::string_view right) noexcept {
  std::size_t difference = left.size() ^ right.size();
  const std::size_t width = std::max(left.size(), right.size());
  for (std::size_t index = 0U; index < width; ++index) {
    const unsigned char lhs = index < left.size() ? static_cast<unsigned char>(left[index]) : 0U;
    const unsigned char rhs = index < right.size() ? static_cast<unsigned char>(right[index]) : 0U;
    difference |= static_cast<std::size_t>(lhs ^ rhs);
  }
  return difference == 0U;
}
}  // namespace mmltk::common::types
