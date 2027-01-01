#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>
#if defined(__AVX2__)
#include <immintrin.h>
#endif
namespace mmltk::common::types {
/// Return the byte length of the first UTF-8 scalar, or zero for an empty or malformed prefix.
/// Later bytes are unchecked.
[[nodiscard]] constexpr std::size_t utf8_prefix_length(const std::string_view text) noexcept {
  if (text.empty())
    return 0U;
  const auto first = static_cast<unsigned char>(text.front());
  if (first < 0x80U)
    return 1U;
  std::size_t length = 0U;
  if (first >= 0xc2U && first <= 0xdfU)
    length = 2U;
  else if (first >= 0xe0U && first <= 0xefU)
    length = 3U;
  else if (first >= 0xf0U && first <= 0xf4U)
    length = 4U;
  if (length == 0U || text.size() < length)
    return 0U;
  for (std::size_t index = 1U; index < length; ++index) {
    const auto next = static_cast<unsigned char>(text[index]);
    if (next < 0x80U || next > 0xbfU)
      return 0U;
    if (index == 1U && ((first == 0xe0U && next < 0xa0U) || (first == 0xedU && next > 0x9fU) ||
                        (first == 0xf0U && next < 0x90U) || (first == 0xf4U && next > 0x8fU)))
      return 0U;
  }
  return length;
}

/// Accept exactly a complete sequence of UTF-8 scalars, including empty text and embedded null
/// bytes.
[[nodiscard]] constexpr bool valid_utf8(std::string_view text) noexcept {
  while (!text.empty()) {
#if defined(__AVX2__)
    if (!std::is_constant_evaluated() && text.size() >= 32U &&
        static_cast<unsigned char>(text.front()) < 0x80U) {
      const auto bytes = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(text.data()));
      const auto high_bits = static_cast<std::uint32_t>(_mm256_movemask_epi8(bytes));
      if (high_bits == 0U) {
        text.remove_prefix(32U);
        continue;
      }
      text.remove_prefix(static_cast<std::size_t>(std::countr_zero(high_bits)));
    }
#endif
    const auto length = utf8_prefix_length(text);
    if (length == 0U)
      return false;
    text.remove_prefix(length);
  }
  return true;
}
}  // namespace mmltk::common::types
