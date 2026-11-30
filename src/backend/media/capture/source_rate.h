#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <numeric>
namespace mmltk::backend::media::capture {
// Zero frames per second leaves cadence with the source. A positive fraction
// is an exact rate, including broadcast rates such as 60000/1001.
struct SourceRate final {
 std::uint32_t numerator{};
 MMLTK_MINIMUM(std::uint32_t, 1U) std::uint32_t denominator = 1;
 constexpr bool operator==(const SourceRate&) const = default;
 [[nodiscard]] static constexpr SourceRate from(std::uint32_t frames, std::uint32_t seconds) noexcept {
  if (!frames || !seconds) return {};
  const auto common = std::gcd(frames, seconds);
  return {frames / common, seconds / common};
 }
 // Keep a zero denominator visible to request validation.
 [[nodiscard]] constexpr SourceRate normalized_cap() const noexcept {
  return denominator ? from(numerator, denominator) : *this;
 }
};
MMLTK_REFLECT_FIELDS(SourceRate)
struct SourceCadence final {
 SourceRate source{}, negotiated{};
 constexpr bool operator==(const SourceCadence&) const = default;
};
MMLTK_REFLECT_FIELDS(SourceCadence)
}  // namespace mmltk::backend::media::capture
