#pragma once
#include <chrono>
#include <cstdint>
#include <time.h>
#include <sys/resource.h>

namespace mmltk::backend::data::detail {
/// Measure optional elapsed or per-thread CPU time without reading clocks when disabled.
class CompileObservationClock final {
  /// Use a monotonic source for elapsed wall time.
  using Clock = std::chrono::steady_clock;
  /// Skip clock acquisition entirely when measurement is disabled.
  bool enabled_;
  /// Select CPU time charged to the calling thread instead of wall time.
  bool thread_cpu_;
  /// Remember the interval's initial reading in nanoseconds.
  std::uint64_t started_ = 0;
  /// Suppress elapsed values after an unsuccessful clock read.
  mutable bool valid_ = false;
  /// Latch any failure to obtain a thread clock reading.
  mutable bool incomplete_ = false;

  /// Read the chosen clock in nanoseconds, marking unavailable CPU measurements incomplete.
  [[nodiscard]] std::uint64_t now() const noexcept {
    if (!thread_cpu_)
      return static_cast<std::uint64_t>(
          std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
              .count());
    timespec time{};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time) != 0) {
      valid_ = false;
      incomplete_ = true;
      return 0;
    }
    return static_cast<std::uint64_t>(time.tv_sec) * 1000000000ULL +
           static_cast<std::uint64_t>(time.tv_nsec);
  }

public:
  /// Start an enabled interval using wall time or the requested thread CPU clock.
  explicit CompileObservationClock(bool enabled, bool thread_cpu = false) noexcept
      : enabled_(enabled), thread_cpu_(thread_cpu) {
    if (enabled_) {
      valid_ = true;
      started_ = now();
    }
  }

  /// Report whether a clock failure interrupted the measurement.
  [[nodiscard]] bool incomplete() const noexcept { return incomplete_; }

  /// Return nanoseconds since the last start or lap, using zero for disabled or invalid intervals.
  [[nodiscard]] std::uint64_t elapsed() const noexcept {
    if (!enabled_ || !valid_)
      return 0;
    const auto value = now();
    return valid_ && value >= started_ ? value - started_ : 0;
  }

  /// Return elapsed nanoseconds and move the measuring origin to the current reading.
  [[nodiscard]] std::uint64_t lap() noexcept {
    if (!enabled_ || !valid_)
      return 0;
    const auto value = now();
    const auto elapsed = valid_ && value >= started_ ? value - started_ : 0;
    started_ = value;
    return elapsed;
  }
};

/// Report elapsed time, CPU consumption and page faults for one measured task body.
struct CompileObservationUsage {
  /// Record monotonic elapsed time in nanoseconds.
  std::uint64_t wall_ns = 0;
  /// Record the calling thread's processor time in nanoseconds.
  std::uint64_t cpu_ns = 0;
  /// Count additional page faults serviced without backing-store I/O.
  std::uint64_t minor_faults = 0;
  /// Count additional page faults requiring backing-store I/O.
  std::uint64_t major_faults = 0;
  /// Identify unavailable processor or thread-usage measurements.
  bool incomplete = false;
};

/// Construct and sample on the executing thread before callback or grant settlement to measure
/// elapsed time, CPU time and thread fault deltas.
class CompileObservationBody final {
  /// Disable both clock reads and resource sampling unless requested.
  bool enabled_;
  /// Measure elapsed wall time independently of time spent on CPU.
  CompileObservationClock wall_;
  /// Measure processor consumption on this task's thread.
  CompileObservationClock cpu_;
  /// Keep the thread usage counters from the beginning of the interval.
  rusage started_{};
  /// Remember whether the initial usage counters were available.
  bool valid_ = false;

public:
  /// Start optional wall, CPU and thread-usage observations together.
  explicit CompileObservationBody(bool enabled) noexcept
      : enabled_(enabled), wall_(enabled), cpu_(enabled, true) {
    if (enabled_)
      valid_ = ::getrusage(RUSAGE_THREAD, &started_) == 0;
  }

  /// Return interval deltas, flagging unavailable usage measurements and returning zeroes when
  /// disabled.
  [[nodiscard]] CompileObservationUsage elapsed() const noexcept {
    if (!enabled_)
      return {};
    CompileObservationUsage value{.wall_ns = wall_.elapsed(), .cpu_ns = cpu_.elapsed()};
    rusage ended{};
    value.incomplete = cpu_.incomplete() || !valid_ || ::getrusage(RUSAGE_THREAD, &ended) != 0;
    if (!value.incomplete) {
      value.minor_faults = static_cast<std::uint64_t>(ended.ru_minflt - started_.ru_minflt);
      value.major_faults = static_cast<std::uint64_t>(ended.ru_majflt - started_.ru_majflt);
    }
    return value;
  }
};
}  // namespace mmltk::backend::data::detail
