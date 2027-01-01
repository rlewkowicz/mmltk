#pragma once
#include "backend/media/live/ingress/live_capture.h"
#include <array>
#include <cstddef>
#include <cstdint>

namespace mmltk::backend::media::live::performance {
/// Refresh visible timing averages on two-second monotonic boundaries expressed in nanoseconds.
inline constexpr std::uint64_t kTimingPeriodNs = 2'000'000'000;

/// Round a monotonic nanosecond timestamp down to the last complete period boundary.
constexpr std::uint64_t window_end(std::uint64_t now) noexcept {
  return now - now % kTimingPeriodNs;
}

/// Assign durations to two-second periods when their collector accepts them while preserving the
/// original endpoints.
class TimedMeasurement final {
  /// Accumulate a single period's duration total, sample count and timing quality.
  struct Bucket {
    /// Identify the monotonic period currently occupying this reused bucket.
    std::uint64_t epoch{};
    /// Count observations accepted into this period including zero-duration spans.
    std::uint64_t count{};
    /// Accumulate elapsed nanoseconds with extended precision for averaging.
    long double sum_ns{};
    /// Flag the average if any contributing observation used estimated timing.
    bool estimated{};
  };

  /// Alternate storage between two periods and guard newer buckets against late observations.
  std::array<Bucket, 2> buckets_{};
  /// Order the latest individual sample by collector completion time in nanoseconds.
  std::uint64_t latest_at_{};
  /// Retain the duration in nanoseconds of the latest accepted observation.
  std::uint64_t latest_ns_{};
  /// Preserve whether the latest sample's timing was inferred.
  bool latest_estimated_{};

public:
  /// Record an ordered nanosecond span with nonzero start and completion, ignoring stale bucket
  /// collisions.
  void observe(std::uint64_t start, std::uint64_t end, std::uint64_t completed,
               bool estimated = false) noexcept {
    if (!start || end < start || !completed)
      return;
    const auto duration = end - start;
    if (completed >= latest_at_) {
      latest_at_ = completed;
      latest_ns_ = duration;
      latest_estimated_ = estimated;
    }
    const auto epoch = completed / kTimingPeriodNs;
    auto& bucket = buckets_[epoch % buckets_.size()];
    if (bucket.count && bucket.epoch > epoch)
      return;
    if (bucket.epoch != epoch)
      bucket = {.epoch = epoch};
    ++bucket.count;
    bucket.sum_ns += duration;
    bucket.estimated |= estimated;
  }

  /// Return latest milliseconds and any available average for the period immediately preceding the
  /// supplied boundary.
  [[nodiscard]] LiveTimingValue snapshot(std::uint64_t end) const noexcept {
    LiveTimingValue value{};
    value.latest_estimated = latest_estimated_;
    if (latest_at_)
      value.latest_ms = static_cast<double>(latest_ns_) / 1'000'000.0;
    if (end < kTimingPeriodNs)
      return value;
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

/// Compute a rolling mean over nonzero durations in a fixed observation window.
struct Average {
  /// Store recent nanosecond durations with zero representing an unavailable sample.
  std::array<std::uint64_t, LivePerformance{}.window_size> values{};
  /// Select the observation replaced by the next rolling update.
  std::size_t next{};
  /// Maintain the sum in nanoseconds without rescanning the window.
  std::uint64_t sum{};
  /// Count nonzero durations still present in the rolling window.
  std::uint32_t count{};

  /// Replace one observation, removing its contribution and including the new duration when
  /// nonzero.
  void add(std::uint64_t ns) noexcept {
    auto& old = values[next];
    sum -= old;
    count -= old != 0;
    old = ns;
    sum += ns;
    count += ns != 0;
    next = (next + 1) % values.size();
  }

  /// Return mean elapsed milliseconds or zero without usable durations.
  double milliseconds() const noexcept {
    return count ? static_cast<double>(sum) / count / 1'000'000.0 : 0.0;
  }
};

/// Estimate frame cadence from a bounded series of strictly increasing completion timestamps.
struct Rate {
  /// Keep accepted monotonic completion times in nanoseconds.
  std::array<std::uint64_t, LivePerformance{}.window_size> completions{};
  /// Locate the next timestamp slot and the oldest entry when full.
  std::size_t next{};
  /// Count retained completion timestamps up to the fixed window size.
  std::uint32_t count{};
  /// Keep the newest accepted completion for ordering and rate calculation.
  std::uint64_t latest{};

  /// Append a timestamp in nanoseconds only if it advances the completion clock.
  void add(std::uint64_t completed) noexcept {
    if (completed <= latest)
      return;
    completions[next] = latest = completed;
    next = (next + 1) % completions.size();
    if (count < completions.size())
      ++count;
  }

  /// Divide elapsed completion intervals by their span in seconds or return zero before two
  /// timestamps.
  double fps() const noexcept {
    if (count < 2)
      return 0.0;
    const auto first = completions[count == completions.size() ? next : 0];
    return static_cast<double>(count - 1) * 1'000'000'000.0 / static_cast<double>(latest - first);
  }
};

/// Return positive elapsed nanoseconds or zero for absent, equal or reversed clocks.
constexpr std::uint64_t elapsed(std::uint64_t from, std::uint64_t to) noexcept {
  return from && to > from ? to - from : 0;
}

/// Separate producer age from completion throughput when production timing is unavailable.
struct CompletionWindow final {
  /// Average valid production-to-completion durations in the rolling window.
  Average age;
  /// Track increasing completion times independently of source clock quality.
  Rate cadence;

  /// Record producer age and completion cadence from the same nanosecond endpoints.
  void add(std::uint64_t produced, std::uint64_t completed) noexcept {
    age.add(elapsed(produced, completed));
    cadence.add(completed);
  }

  /// Populate producer throughput, mean age in milliseconds and valid age sample count.
  void merge_producer(LivePerformance& facts) const noexcept {
    facts.producer_fps = cadence.fps();
    facts.producer_ms = age.milliseconds();
    facts.producer_samples = age.count;
  }
};
}  // namespace mmltk::backend::media::live::performance
