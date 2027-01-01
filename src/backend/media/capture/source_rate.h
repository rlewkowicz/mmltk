#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <numeric>

namespace mmltk::backend::media::capture {
/// Exact rational frame frequency, with zero leaving cadence to the source.
struct SourceRate final {
  /// Number of frames per denominator interval.
  std::uint32_t numerator{};
  /// Positive duration of the rate interval in seconds.
  MMLTK_MINIMUM(std::uint32_t, 1U) std::uint32_t denominator = 1;
  /// Compare the stored numerator and denominator without cross multiplication.
  constexpr bool operator==(const SourceRate&) const = default;

  /// Reduce the frame and second counts by their common divisor, returning an unspecified rate if
  /// either is zero.
  [[nodiscard]] static constexpr SourceRate from(std::uint32_t frames,
                                                 std::uint32_t seconds) noexcept {
    if (!frames || !seconds)
      return {};
    const auto common = std::gcd(frames, seconds);
    return {frames / common, seconds / common};
  }

  /// Reduce a valid rate ceiling while preserving an invalid zero denominator for validation.
  [[nodiscard]] constexpr SourceRate normalized_cap() const noexcept {
    return denominator ? from(numerator, denominator) : *this;
  }
};
MMLTK_REFLECT_FIELDS(SourceRate)

/// Pairs the source’s reported frequency with the rate negotiated for capture.
struct SourceCadence final {
  /// Native frame rate observed before applying the request ceiling.
  SourceRate source{};
  /// Frame rate agreed with the producer, independent of subsequent arrival filtering.
  SourceRate negotiated{};
  /// Compare both source and negotiated rate representations.
  constexpr bool operator==(const SourceCadence&) const = default;
};
MMLTK_REFLECT_FIELDS(SourceCadence)
}  // namespace mmltk::backend::media::capture
