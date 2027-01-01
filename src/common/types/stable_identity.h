#pragma once
#include <cstdint>
#include <string_view>

namespace mmltk::common::types {
/// Initial 64-bit FNV-1a state, also the identity for empty text.
inline constexpr std::uint64_t kOffset = 14695981039346656037ULL;
/// FNV-1a multiplier used after mixing each byte into the running identity.
inline constexpr std::uint64_t kPrime = 1099511628211ULL;

/// Mix one byte into the supplied state with 64-bit wraparound.
[[nodiscard]] constexpr std::uint64_t append_byte(std::uint64_t value,
                                                  const unsigned char byte) noexcept {
  value ^= byte;
  return value * kPrime;
}

/// Continue a running identity with all bytes of the view, without adding a delimiter.
[[nodiscard]] constexpr std::uint64_t append(std::uint64_t value,
                                             const std::string_view bytes) noexcept {
  for (const unsigned char byte : bytes) {
    value = append_byte(value, byte);
  }
  return value;
}

/// Compute a deterministic 64-bit FNV-1a identity over the original text bytes.
[[nodiscard]] constexpr std::uint64_t from_text(const std::string_view text) noexcept {
  return append(kOffset, text);
}

/// Map zero to one for callers reserving zero as an absent identity, leaving every other value
/// unchanged.
[[nodiscard]] constexpr std::uint64_t nonzero(const std::uint64_t value) noexcept {
  return value == 0U ? 1U : value;
}
}  // namespace mmltk::common::types
