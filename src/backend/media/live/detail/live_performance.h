#pragma once
#include "src/backend/media/live/live_capture.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
namespace mmltk::backend::media::live {
// Product telemetry: fixed storage, constant work per completed frame. Diagnostics
// consume these facts but never determine scheduling or buffer ownership.
class LivePerformanceTracker final {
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

public:
 void reset() {
  std::lock_guard lock(mutex_);
  capture_ = source_ = upload_ = inference_ = total_ = {};
  capture_rate_ = detection_rate_ = {};
  capture_dropped_ = ingress_dropped_ = model_dropped_ = 0;
 }
 void reset_model() {
  std::lock_guard lock(mutex_);
  inference_ = total_ = {};
  detection_rate_ = {};
 }
 void captured(std::uint64_t produced, std::uint64_t received, std::uint64_t ready) {
  std::lock_guard lock(mutex_);
  capture_.add(elapsed(produced, ready));
  source_.add(elapsed(produced, received));
  upload_.add(elapsed(received, ready));
  capture_rate_.add(ready);
 }
 void inferred(std::uint64_t started, std::uint64_t finished) {
  std::lock_guard lock(mutex_);
  inference_.add(elapsed(started, finished));
 }
 void detected(std::uint64_t produced, std::uint64_t decision_ready) {
  std::lock_guard lock(mutex_);
  total_.add(elapsed(produced, decision_ready));
  detection_rate_.add(decision_ready);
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
   .total_samples = total_.count,
   .capture_ms = capture_.milliseconds(),
   .source_ms = source_.milliseconds(),
   .upload_ms = upload_.milliseconds(),
   .inference_ms = inference_.milliseconds(),
   .total_ms = total_.milliseconds(),
   .capture_fps = capture_rate_.fps(),
   .detection_fps = detection_rate_.fps(),
   .capture_dropped = capture_dropped_,
   .ingress_dropped = ingress_dropped_,
   .model_dropped = model_dropped_
  };
 }

private:
 static std::uint64_t elapsed(std::uint64_t from, std::uint64_t to) noexcept { return from && to > from ? to - from : 0; }
 mutable std::mutex mutex_;
 Average capture_, source_, upload_, inference_, total_;
 Rate capture_rate_, detection_rate_;
 std::uint64_t capture_dropped_{}, ingress_dropped_{}, model_dropped_{};
};
}  // namespace mmltk::backend::media::live
