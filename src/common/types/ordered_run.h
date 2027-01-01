#pragma once
#include <cstdint>
#include <optional>

namespace mmltk::common::types {
/// Return the exclusive end of a nonempty pixel run within bounds that starts at or beyond the
/// previous end, otherwise no value.
[[nodiscard]] constexpr std::optional<std::uint64_t> ordered_run_end(
    std::uint64_t start, std::uint64_t length, std::uint64_t previous_end,
    std::uint64_t pixels) noexcept {
  if (!length || start < previous_end || start > pixels || length > pixels - start)
    return std::nullopt;
  return start + length;
}
}  // namespace mmltk::common::types
