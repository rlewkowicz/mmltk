#pragma once
#include "src/backend/media/live/live_performance_window.h"
#include <cstdint>
#include <mutex>
#include "../live_measurement.h"
#include <optional>
#include "src/common/system/time_utils.h"
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/ml/runtime/detector_execution.h"
namespace mmltk::backend::media::live {
// Product telemetry: fixed storage, constant work per completed frame. Diagnostics
// consume these facts but never determine scheduling or buffer ownership.
class LivePerformanceTracker final {
public:
 void reset() {
  std::lock_guard lock(mutex_);
  capture_ = source_ = upload_ = inference_ = {};
  interval_sum_ = interval_count_ = 0;
  arrival_ = {};
  between_ = {};
  reset_detector();
  decision_ = {};
  capture_rate_ = {};
  capture_dropped_ = ingress_dropped_ = model_dropped_ = 0;
 }
 void reset_model() {
  std::lock_guard lock(mutex_);
  inference_ = {};
  between_ = {};
  interval_sum_ = interval_count_ = 0;
  arrival_.monotonic_ns = 0;
  decision_ = {};
  reset_detector();
 }
 void available(capture::SourceArrival arrival) {
  std::lock_guard lock(mutex_);
  if (arrival.session != arrival_.session) {
   interval_sum_ = interval_count_ = 0;
   arrival_ = {};
   between_ = {};
   reset_detector();
  }
  if (arrival.ordinal <= arrival_.ordinal || !arrival.monotonic_ns) return;
  if (arrival_.monotonic_ns && arrival_.ordinal + 1 == arrival.ordinal && arrival.monotonic_ns >= arrival_.monotonic_ns) {
   between_.observe(arrival_.monotonic_ns, arrival.monotonic_ns, common::system::steady_clock_now_ns());
   interval_sum_ += arrival.monotonic_ns - arrival_.monotonic_ns;
   ++interval_count_;
  }
  arrival_ = arrival;
 }
 void detector(capture::SourceArrival arrival, ml::runtime::DetectorExecution span) {
  if (!span.valid() || !arrival.monotonic_ns || span.begin_ns < arrival.monotonic_ns) return;
  std::lock_guard lock(mutex_);
  if (arrival.session != arrival_.session || arrival.ordinal <= detector_ordinal_) return;
  detector_ordinal_ = arrival.ordinal;
  if (probe_) {
   if (auto* window = probe_->at(span.end_ns)) window->durations[performance::DurationMetric::physical_detector_span].add(span.end_ns - span.begin_ns);
  }
  const auto available = common::system::steady_clock_now_ns();
  before_.observe(arrival.monotonic_ns, span.begin_ns, available, span.begin_estimated());
  detector_.observe(span.begin_ns, span.end_ns, available, span.duration_estimated());
  source_to_detector_.observe(arrival.monotonic_ns, span.end_ns, available, span.end_estimated());
 }
 void captured(std::uint64_t produced, std::uint64_t received, std::uint64_t ready) {
  std::lock_guard lock(mutex_);
  if (probe_) {
   if (auto* window = probe_->at(ready)) {
    if (produced && ready >= produced)
     window->durations[performance::DurationMetric::source_timestamp_to_gpu].add(ready - produced);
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
 void inferred(std::uint64_t started, std::uint64_t finished) {
  std::lock_guard lock(mutex_);
  if (probe_) {
   if (auto* window = probe_->at(finished)) {
    if (started && finished >= started)
     window->durations[performance::DurationMetric::complete_provider_wall].add(finished - started);
    else
     ++window->counters[performance::CounterMetric::invalid_provider_clocks];
   }
  }
  inference_.add(performance::elapsed(started, finished));
 }
 void detected(std::uint64_t produced, std::uint64_t decision_ready) {
  std::lock_guard lock(mutex_);
  decision_.add(produced, decision_ready);
 }
 void capture_dropped(std::uint64_t count) {
  std::lock_guard lock(mutex_);
  if (probe_ && count > capture_dropped_) {
   if (auto* window = performance::LiveMeasurement::active()) window->counters[performance::CounterMetric::capture_drops_observed] += count - capture_dropped_;
  }
  capture_dropped_ = count;
 }
 void ingress_dropped() {
  std::lock_guard lock(mutex_);
  if (probe_) {
   if (auto* window = performance::LiveMeasurement::active()) ++window->counters[performance::CounterMetric::ingress_drops];
  }
  ++ingress_dropped_;
 }
 void model_dropped() {
  std::lock_guard lock(mutex_);
  if (probe_) {
   if (auto* window = performance::LiveMeasurement::active()) ++window->counters[performance::CounterMetric::model_drops];
  }
  ++model_dropped_;
 }
 [[nodiscard]] LivePerformance snapshot() const {
  std::lock_guard lock(mutex_);
  const auto end = arrival_.session ? performance::window_end(common::system::steady_clock_now_ns()) : 0;
  return {
   .capture_samples = capture_.count,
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
   .timing = {
    .between = between_.snapshot(end),
    .before = before_.snapshot(end),
    .detector = detector_.snapshot(end),
    .source_to_detector = source_to_detector_.snapshot(end),
    .window_end_ns = end,
    .source_session = arrival_.session,
    .newest_ordinal = arrival_.ordinal,
    .mean_interval_ms = interval_count_ ? std::optional{static_cast<double>(interval_sum_) / static_cast<double>(interval_count_) / 1'000'000.0} : std::nullopt
   }
  };
 }

private:
 void reset_detector() noexcept {
  before_ = detector_ = source_to_detector_ = {};
  detector_ordinal_ = 0;
 }
 performance::LiveMeasurement* const probe_ = performance::LiveMeasurement::configured();
 mutable std::mutex mutex_;
 capture::SourceArrival arrival_{};
 performance::TimedMeasurement between_, before_, detector_, source_to_detector_;
 std::uint64_t detector_ordinal_{}, interval_sum_{}, interval_count_{};
 performance::Average capture_, source_, upload_, inference_;
 performance::CompletionWindow decision_;
 performance::Rate capture_rate_;
 std::uint64_t capture_dropped_{}, ingress_dropped_{}, model_dropped_{};
};
}  // namespace mmltk::backend::media::live
