#pragma once
#include "src/backend/media/live/live_performance_window.h"
#include <cstdint>
#include <mutex>
namespace mmltk::backend::media::live {
// Product telemetry: fixed storage, constant work per completed frame. Diagnostics
// consume these facts but never determine scheduling or buffer ownership.
class LivePerformanceTracker final {
public:
 void reset() {
  std::lock_guard lock(mutex_);
  capture_ = source_ = upload_ = inference_ = {};
  decision_ = {};
  capture_rate_ = {};
  capture_dropped_ = ingress_dropped_ = model_dropped_ = 0;
 }
 void reset_model() {
  std::lock_guard lock(mutex_);
  inference_ = {};
  decision_ = {};
 }
 void captured(std::uint64_t produced, std::uint64_t received, std::uint64_t ready) {
  std::lock_guard lock(mutex_);
  capture_.add(performance::elapsed(produced, ready));
  source_.add(performance::elapsed(produced, received));
  upload_.add(performance::elapsed(received, ready));
  capture_rate_.add(ready);
 }
 void inferred(std::uint64_t started, std::uint64_t finished) {
  std::lock_guard lock(mutex_);
  inference_.add(performance::elapsed(started, finished));
 }
 void detected(std::uint64_t produced, std::uint64_t decision_ready) {
  std::lock_guard lock(mutex_);
  decision_.add(produced, decision_ready);
 }
 void capture_dropped(std::uint64_t count) {
  std::lock_guard lock(mutex_);
  capture_dropped_ = count;
 }
 void ingress_dropped() {
  std::lock_guard lock(mutex_);
  ++ingress_dropped_;
 }
 void model_dropped() {
  std::lock_guard lock(mutex_);
  ++model_dropped_;
 }
 [[nodiscard]] LivePerformance snapshot() const {
  std::lock_guard lock(mutex_);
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
   .model_dropped = model_dropped_
  };
 }

private:
 mutable std::mutex mutex_;
 performance::Average capture_, source_, upload_, inference_;
 performance::CompletionWindow decision_;
 performance::Rate capture_rate_;
 std::uint64_t capture_dropped_{}, ingress_dropped_{}, model_dropped_{};
};
}  // namespace mmltk::backend::media::live
