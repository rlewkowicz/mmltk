#pragma once
#include "live_capture.h"
#include <array>
#include <cstddef>
#include <cstdint>
namespace mmltk::backend::media::live::performance {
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
