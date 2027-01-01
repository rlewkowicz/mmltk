#pragma once
#include "backend/media/capture/source_rate.h"
#include <chrono>
#include <cstdint>

namespace mmltk::backend::media::capture {
/// Compare rational frame rates by cross multiplication without floating-point rounding.
[[nodiscard]] constexpr bool faster_rate(SourceRate value, SourceRate limit) noexcept {
  return std::uint64_t{value.numerator} * limit.denominator >
         std::uint64_t{limit.numerator} * value.denominator;
}

/// Filters arrivals when the source cannot negotiate the requested frame rate ceiling. A source
/// reporting no rate also needs ingress filtering.
class ArrivalRateLimit final {
public:
  /// Reset the schedule, enabling filtering only for a positive cap with faster or unknown input.
  void configure(SourceRate cap, SourceRate negotiated) noexcept {
    const bool required =
        cap.numerator && cap.denominator && (!negotiated.numerator || faster_rate(negotiated, cap));
    interval_ =
        required
            ? std::chrono::nanoseconds{(1'000'000'000LL * cap.denominator + cap.numerator - 1) /
                                       cap.numerator}
            : std::chrono::nanoseconds::zero();
    next_ = {};
  }

  /// Accept arrivals at or beyond the next deadline and resynchronize after long gaps.
  [[nodiscard]] bool admit() noexcept {
    if (interval_ == std::chrono::nanoseconds::zero())
      return true;
    const auto now = std::chrono::steady_clock::now();
    if (now < next_)
      return false;
    next_ = (now - next_ >= interval_ ? now : next_) + interval_;
    return true;
  }

private:
  /// Earliest steady-clock instant eligible for the next image.
  std::chrono::steady_clock::time_point next_{};
  /// Minimum scheduling interval rounded up to whole nanoseconds, zero when disabled.
  std::chrono::nanoseconds interval_{};
};
}  // namespace mmltk::backend::media::capture
