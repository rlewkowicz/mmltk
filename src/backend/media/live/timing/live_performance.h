#pragma once
#include "live_performance_window.h"
#include <cstdint>
#include <mutex>
#include "live_measurement.h"
#include <optional>
#include "common/system/time_utils.h"
#include "backend/media/capture/capture_types.h"
#include "backend/ml/runtime/detector_execution.h"

namespace mmltk::backend::media::live {
/// Collect fixed-storage performance facts in constant work per completed frame independently of
/// scheduling and buffer ownership.
class LivePerformanceTracker final {
public:
  /// Clear capture, model, timing and drop measurements for a fresh run.
  void reset() {
    std::lock_guard lock(mutex_);
    capture_ = source_ = upload_ = inference_ = {};
    arrival_ = {};
    reset_intervals();
    decision_ = {};
    capture_rate_ = {};
    capture_dropped_ = ingress_dropped_ = model_dropped_ = 0;
  }

  /// Reset analysis, decision and interarrival timing while preserving capture averages and drop
  /// totals.
  void reset_model() {
    std::lock_guard lock(mutex_);
    inference_ = {};
    arrival_.monotonic_ns = 0;
    reset_intervals();
    decision_ = {};
  }

  /// Accept newer timed arrivals and measure intervals only for consecutive ordinals within one
  /// session.
  void available(capture::SourceArrival arrival) {
    std::lock_guard lock(mutex_);
    if (arrival.session != arrival_.session) {
      arrival_ = {};
      reset_intervals();
    }
    if (arrival.ordinal <= arrival_.ordinal || !arrival.monotonic_ns)
      return;
    if (arrival_.monotonic_ns && arrival_.ordinal + 1 == arrival.ordinal &&
        arrival.monotonic_ns >= arrival_.monotonic_ns) {
      between_.observe(arrival_.monotonic_ns, arrival.monotonic_ns,
                       common::system::steady_clock_now_ns());
      interval_sum_ += arrival.monotonic_ns - arrival_.monotonic_ns;
      ++interval_count_;
    }
    arrival_ = arrival;
  }

  /// Observe a valid detector span once per increasing source ordinal in the current session.
  void detector(capture::SourceArrival arrival, ml::runtime::DetectorExecution span) {
    if (!span.valid() || !arrival.monotonic_ns || span.begin_ns < arrival.monotonic_ns)
      return;
    std::lock_guard lock(mutex_);
    if (arrival.session != arrival_.session || arrival.ordinal <= detector_ordinal_)
      return;
    detector_ordinal_ = arrival.ordinal;
    if (probe_) {
      if (auto* window = probe_->at(span.end_ns))
        window->durations[performance::DurationMetric::physical_detector_span].add(span.end_ns -
                                                                                   span.begin_ns);
    }
    const auto available = common::system::steady_clock_now_ns();
    before_.observe(arrival.monotonic_ns, span.begin_ns, available, span.begin_estimated());
    detector_.observe(span.begin_ns, span.end_ns, available, span.duration_estimated());
    source_to_detector_.observe(arrival.monotonic_ns, span.end_ns, available, span.end_estimated());
  }

  /// Record production, receipt and GPU readiness in nanoseconds and distinguish missing from
  /// reversed producer clocks.
  void captured(std::uint64_t produced, std::uint64_t received, std::uint64_t ready) {
    std::lock_guard lock(mutex_);
    if (probe_) {
      if (auto* window = probe_->at(ready)) {
        if (produced && ready >= produced)
          window->durations[performance::DurationMetric::source_timestamp_to_gpu].add(ready -
                                                                                      produced);
        else if (!produced)
          ++window->counters[performance::CounterMetric::unavailable_source_timestamps];
        else
          ++window->counters[performance::CounterMetric::invalid_source_clocks];
      }
    }
    capture_.add(performance::elapsed(produced, ready));
    source_.add(performance::elapsed(produced, received));
    upload_.add(performance::elapsed(received, ready));
    capture_rate_.add(ready);
  }

  /// Measure provider wall time in nanoseconds and count invalid start times in instrumented
  /// windows.
  void inferred(std::uint64_t started, std::uint64_t finished) {
    std::lock_guard lock(mutex_);
    if (probe_) {
      if (auto* window = probe_->at(finished)) {
        if (started && finished >= started)
          window->durations[performance::DurationMetric::complete_provider_wall].add(finished -
                                                                                     started);
        else
          ++window->counters[performance::CounterMetric::invalid_provider_clocks];
      }
    }
    inference_.add(performance::elapsed(started, finished));
  }

  /// Record decision readiness cadence and valid producer-to-decision ages from nanosecond
  /// timestamps.
  void detected(std::uint64_t produced, std::uint64_t decision_ready) {
    std::lock_guard lock(mutex_);
    decision_.add(produced, decision_ready);
  }

  /// Replace the cumulative capture drop count and charge only positive increments to active
  /// instrumentation.
  void capture_dropped(std::uint64_t count) {
    std::lock_guard lock(mutex_);
    if (probe_ && count > capture_dropped_) {
      if (auto* window = performance::LiveMeasurement::active())
        window->counters[performance::CounterMetric::capture_drops_observed] +=
            count - capture_dropped_;
    }
    capture_dropped_ = count;
  }

  /// Count one dropped ingress frame in the run and any active instrumented window.
  void ingress_dropped() {
    std::lock_guard lock(mutex_);
    if (probe_) {
      if (auto* window = performance::LiveMeasurement::active())
        ++window->counters[performance::CounterMetric::ingress_drops];
    }
    ++ingress_dropped_;
  }

  /// Count one dropped analysis candidate in the run and any active instrumented window.
  void model_dropped() {
    std::lock_guard lock(mutex_);
    if (probe_) {
      if (auto* window = performance::LiveMeasurement::active())
        ++window->counters[performance::CounterMetric::model_drops];
    }
    ++model_dropped_;
  }

  /// Copy rolling averages, frame rates, loss counts and the latest completed timing interval under
  /// lock.
  [[nodiscard]] LivePerformance snapshot() const {
    std::lock_guard lock(mutex_);
    const auto end =
        arrival_.session ? performance::window_end(common::system::steady_clock_now_ns()) : 0;
    return {.capture_samples = capture_.count,
            .source_samples = source_.count,
            .upload_samples = upload_.count,
            .inference_samples = inference_.count,
            .total_samples = decision_.age.count,
            .capture_ms = capture_.milliseconds(),
            .source_ms = source_.milliseconds(),
            .upload_ms = upload_.milliseconds(),
            .inference_ms = inference_.milliseconds(),
            .total_ms = decision_.age.milliseconds(),
            .capture_fps = capture_rate_.fps(),
            .detection_fps = decision_.cadence.fps(),
            .capture_dropped = capture_dropped_,
            .ingress_dropped = ingress_dropped_,
            .model_dropped = model_dropped_,
            .timing = {.between = between_.snapshot(end),
                       .before = before_.snapshot(end),
                       .detector = detector_.snapshot(end),
                       .source_to_detector = source_to_detector_.snapshot(end),
                       .window_end_ns = end,
                       .source_session = arrival_.session,
                       .newest_ordinal = arrival_.ordinal,
                       .mean_interval_ms =
                           interval_count_
                               ? std::optional{static_cast<double>(interval_sum_) /
                                               static_cast<double>(interval_count_) / 1'000'000.0}
                               : std::nullopt}};
  }

private:
  /// Clear interval aggregates and detector deduplication state without clearing capture
  /// throughput.
  void reset_intervals() noexcept {
    interval_sum_ = interval_count_ = 0;
    between_ = {};
    before_ = detector_ = source_to_detector_ = {};
    detector_ordinal_ = 0;
  }

  /// Borrow the process measurement mapping if available when tracking begins.
  performance::LiveMeasurement* const probe_ = performance::LiveMeasurement::configured();
  /// Protect updates and coherent performance snapshots across worker threads.
  mutable std::mutex mutex_;
  /// Retain the newest accepted source identity and timing baseline.
  capture::SourceArrival arrival_{};
  /// Measure monotonic spacing between consecutive arrivals.
  performance::TimedMeasurement between_;
  /// Measure source arrival to detector start, preserving estimated start status.
  performance::TimedMeasurement before_;
  /// Aggregate detector execution intervals with their timing quality.
  performance::TimedMeasurement detector_;
  /// Measure arrival to detector completion including pre-execution delay.
  performance::TimedMeasurement source_to_detector_;
  /// Exclude duplicate or older detector observations after accepting this source ordinal.
  std::uint64_t detector_ordinal_{};
  /// Accumulate nanoseconds across valid consecutive source intervals since reset.
  std::uint64_t interval_sum_{};
  /// Count intervals contributing to the session's mean source spacing.
  std::uint64_t interval_count_{};
  /// Average producer timestamp to GPU readiness over recent valid observations.
  performance::Average capture_;
  /// Average source production to host receipt when both timestamps are usable.
  performance::Average source_;
  /// Average host receipt to GPU readiness for frames with a receipt timestamp.
  performance::Average upload_;
  /// Average provider start to finish over recent valid durations.
  performance::Average inference_;
  /// Track decision completion rate separately from valid producer-to-decision ages.
  performance::CompletionWindow decision_;
  /// Estimate capture throughput from increasing GPU readiness timestamps.
  performance::Rate capture_rate_;
  /// Retain the latest cumulative loss count supplied by capture.
  std::uint64_t capture_dropped_{};
  /// Accumulate ingress losses since the last full reset.
  std::uint64_t ingress_dropped_{};
  /// Accumulate analysis drops across model-only resets.
  std::uint64_t model_dropped_{};
};
}  // namespace mmltk::backend::media::live
