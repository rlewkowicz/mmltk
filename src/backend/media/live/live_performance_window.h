#pragma once
#include "live_capture.h"
#include <array>
#include <cstddef>
#include <cstdint>
namespace mmltk::backend::media::live::performance {
inline constexpr std::uint64_t kTimingPeriodNs = 2'000'000'000;
constexpr std::uint64_t window_end(std::uint64_t now) noexcept { return now - now % kTimingPeriodNs; }
// Visible averages refresh on monotonic two-second boundaries. Samples are assigned
// when the owning collector accepts the completed observation. Endpoints retain their original clock times.
class TimedMeasurement final {
 struct Bucket {
  std::uint64_t epoch{}, count{};
  long double sum_ns{};
  bool estimated{};
 };
 std::array<Bucket, 2> buckets_{};
 std::uint64_t latest_at_{};
 std::uint64_t latest_ns_{};
 bool latest_estimated_{};

public:
 void observe(std::uint64_t start, std::uint64_t end, std::uint64_t completed, bool estimated = false) noexcept {
  if (!start || end < start || !completed) return;
  const auto duration = end - start;
  if (completed >= latest_at_) {
   latest_at_ = completed;
   latest_ns_ = duration;
   latest_estimated_ = estimated;
  }
  const auto epoch = completed / kTimingPeriodNs;
  auto& bucket = buckets_[epoch % buckets_.size()];
  if (bucket.count && bucket.epoch > epoch) return;
  if (bucket.epoch != epoch) bucket = {.epoch = epoch};
  ++bucket.count;
  bucket.sum_ns += duration;
  bucket.estimated |= estimated;
 }
 [[nodiscard]] LiveTimingValue snapshot(std::uint64_t end) const noexcept {
  LiveTimingValue value{};
  value.latest_estimated = latest_estimated_;
  if (latest_at_) value.latest_ms = static_cast<double>(latest_ns_) / 1'000'000.0;
  if (end < kTimingPeriodNs) return value;
  const auto epoch = end / kTimingPeriodNs - 1;
  const auto& bucket = buckets_[epoch % buckets_.size()];
  if (bucket.epoch == epoch && bucket.count) {
   value.samples = bucket.count;
   value.average_estimated = bucket.estimated;
   value.average_ms = static_cast<double>(bucket.sum_ns / bucket.count / 1'000'000.0L);
  }
  return value;
 }
};
struct Average {
 std::array<std::uint64_t, LivePerformance{}.window_size> values{};
 std::size_t next{};
 std::uint64_t sum{};
 std::uint32_t count{};
 void add(std::uint64_t ns) noexcept {
  auto& old = values[next];
  sum -= old;
  count -= old != 0;
  old = ns;
  sum += ns;
  count += ns != 0;
  next = (next + 1) % values.size();
 }
 double milliseconds() const noexcept { return count ? static_cast<double>(sum) / count / 1'000'000.0 : 0.0; }
};
struct Rate {
 std::array<std::uint64_t, LivePerformance{}.window_size> completions{};
 std::size_t next{};
 std::uint32_t count{};
 std::uint64_t latest{};
 void add(std::uint64_t completed) noexcept {
  if (completed <= latest) return;
  completions[next] = latest = completed;
  next = (next + 1) % completions.size();
  if (count < completions.size()) ++count;
 }
 double fps() const noexcept {
  if (count < 2) return 0.0;
  const auto first = completions[count == completions.size() ? next : 0];
  return static_cast<double>(count - 1) * 1'000'000'000.0 / static_cast<double>(latest - first);
 }
};
constexpr std::uint64_t elapsed(std::uint64_t from, std::uint64_t to) noexcept { return from && to > from ? to - from : 0; }
struct CompletionWindow final {
 Average age;
 Rate cadence;
 void add(std::uint64_t produced, std::uint64_t completed) noexcept {
  age.add(elapsed(produced, completed));
  cadence.add(completed);
 }
 void merge_producer(LivePerformance& facts) const noexcept {
  facts.producer_fps = cadence.fps();
  facts.producer_ms = age.milliseconds();
  facts.producer_samples = age.count;
 }
};
}  // namespace mmltk::backend::media::live::performance
