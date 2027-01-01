#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <vector>

namespace mmltk::common {
/// Concatenate one or more arrays of a common element type at compile time, retaining group order.
template <class T, std::size_t... Sizes>
[[nodiscard]] consteval auto join_arrays(const std::array<T, Sizes>&... groups) {
  std::array<T, (Sizes + ...)> result{};
  auto out = result.begin();
  ((out = std::ranges::copy(groups, out).out), ...);
  return result;
}

/// Borrow the first entry whose selected member equals the key or return null if absent.
template <class Range, class Key, class Value, class Owner>
[[nodiscard]] constexpr auto find_by_member(Range& entries, const Key& key, Value Owner::* member) {
  const auto found = std::ranges::find(entries, key, member);
  return found == entries.end() ? nullptr : std::addressof(*found);
}

/// Sort a vector in place and erase adjacent duplicates from the sorted result.
template <class Value, class Allocator>
void sort_unique(std::vector<Value, Allocator>& values) {
  std::ranges::sort(values);
  values.erase(std::unique(values.begin(), values.end()), values.end());
}
}  // namespace mmltk::common
