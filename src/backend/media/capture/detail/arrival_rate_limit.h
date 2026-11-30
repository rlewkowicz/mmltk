#pragma once
#include "src/backend/media/capture/source_rate.h"
#include <chrono>
#include <cstdint>
namespace mmltk::backend::media::capture {
[[nodiscard]] constexpr bool faster_rate(SourceRate value, SourceRate limit) noexcept {
 return std::uint64_t{value.numerator} * limit.denominator > std::uint64_t{limit.numerator} * value.denominator;
}
// Some devices can only deliver their fixed cadence. Apply an explicit cap
// at ingress only when the producer cannot negotiate it (or reports no rate).
class ArrivalRateLimit final {
public:
 void configure(SourceRate cap, SourceRate negotiated) noexcept {
  const bool required = cap.numerator && cap.denominator && (!negotiated.numerator || faster_rate(negotiated, cap));
  interval_ = required ? std::chrono::nanoseconds{(1'000'000'000LL * cap.denominator + cap.numerator - 1) / cap.numerator} : std::chrono::nanoseconds::zero();
  next_ = {};
 }
 [[nodiscard]] bool admit() noexcept {
  if (interval_ == std::chrono::nanoseconds::zero()) return true;
  const auto now = std::chrono::steady_clock::now();
  if (now < next_) return false;
  next_ = (now - next_ >= interval_ ? now : next_) + interval_;
  return true;
 }

private:
 std::chrono::steady_clock::time_point next_{};
 std::chrono::nanoseconds interval_{};
};
}  // namespace mmltk::backend::media::capture
