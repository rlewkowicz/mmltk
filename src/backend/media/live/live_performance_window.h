#pragma once
#include "live_capture.h"
#include "src/backend/media/capture/capture_types.h"
#include <algorithm>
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
// Scalar observations only. No image or lease survives the receiver commit here.
class DisplayTiming final {
public:
 struct Product {
  capture::SourceArrival arrival{};
  std::uint64_t revision{}, product_ns{};
  bool measured{};
  std::uint64_t model_generation{}, generation{};
 };
 void reset_processing() noexcept {
  post_ = source_to_product_ = screen_ = source_to_display_ = {};
  analyzed_windows_ = {};
  last_post_ordinal_ = 0;
  ++generation_;
 }
 bool retire_peer(std::uint64_t now) noexcept {
  const bool changed = current_.ordinal || status_ != LivePresentationStatus::Waiting;
  current_ = {};
  current_surface_ = hidden_surface_ = 0;
  barrier_ns_ = now;
  last_display_ns_ = 0;
  last_failure_texture_ = uncertain_after_texture_ = 0;
  status_ = LivePresentationStatus::Waiting;
  return changed;
 }
 void committed(Product product, std::uint64_t detector_end) noexcept {
  product.generation = generation_;
  products_[product.revision % products_.size()] = product;
  if (!product.arrival.monotonic_ns || product.product_ns < product.arrival.monotonic_ns) return;
  auto& source = sources_[product.arrival.ordinal % sources_.size()];
  if (source.ordinal < product.arrival.ordinal) source = {.ordinal = product.arrival.ordinal};
  if (product.measured && detector_end && product.arrival.ordinal > last_post_ordinal_) {
   last_post_ordinal_ = product.arrival.ordinal;
   post_.observe(detector_end, product.product_ns, product.product_ns);
  }
  if (product.arrival.ordinal <= last_product_ordinal_) return;
  last_product_ordinal_ = product.arrival.ordinal;
  source_to_product_.observe(product.arrival.monotonic_ns, product.product_ns, product.product_ns);
 }
 bool presented(const LiveTiming& timing, const LivePresentationFeedback& feedback, std::uint64_t now) noexcept {
  if (!feedback.capture_session || feedback.capture_session != timing.source_session || !feedback.surface) return false;
  if (feedback.surface > current_surface_) {
   current_surface_ = feedback.surface;
   last_display_ns_ = 0;
   current_ = {};
   last_failure_texture_ = uncertain_after_texture_ = 0;
   status_ = LivePresentationStatus::Waiting;
  }
  const auto& product = products_[feedback.product_revision % products_.size()];
  auto& source = sources_[product.arrival.ordinal % sources_.size()];
  const bool matched = product.revision == feedback.product_revision && product.arrival.session == feedback.capture_session &&
                       product.arrival.ordinal && source.ordinal == product.arrival.ordinal;
  auto status = feedback.status;
  const bool confirmed = status == LivePresentationStatus::Presented || status == LivePresentationStatus::Estimated;
  if (confirmed && (!matched || !product.product_ns || feedback.monotonic_ns < product.product_ns || feedback.monotonic_ns > now)) status = LivePresentationStatus::Lost;
  if (status == LivePresentationStatus::Lost || status == LivePresentationStatus::Unmatched) {
   mark_loss(feedback.first_observed_ns, feedback.last_observed_ns, now);
  }
  const bool active = feedback.surface == current_surface_;
  if (status != LivePresentationStatus::Presented && status != LivePresentationStatus::Estimated) {
   const bool lost = status == LivePresentationStatus::Lost || status == LivePresentationStatus::Unmatched;
   if (!active || hidden_surface_ == feedback.surface) return lost;
   // An expired physical observation can still establish ordering even though
   // its product is unknown. Untimed discard/loss uses the submitted texture.
   const bool timed_loss = lost && feedback.monotonic_ns && feedback.monotonic_ns <= now;
   if (timed_loss) {
    if (feedback.monotonic_ns <= barrier_ns_ || feedback.monotonic_ns < last_display_ns_ ||
        (feedback.monotonic_ns == last_display_ns_ && feedback.texture < current_.texture)) return true;
    last_display_ns_ = feedback.monotonic_ns;
   } else if (feedback.texture && (feedback.texture < last_failure_texture_ || feedback.texture < current_.texture)) {
    return lost;
   }
   const bool changed = status_ != status;
   last_failure_texture_ = std::max(last_failure_texture_, feedback.texture);
   // A discarded commit leaves the preceding image on screen.
   if (status == LivePresentationStatus::Hidden) hidden_surface_ = feedback.surface;
   if (status != LivePresentationStatus::Discarded) {
    current_ = {};
    if (!timed_loss) uncertain_after_texture_ = std::max(uncertain_after_texture_, feedback.texture);
   }
   status_ = status;
   return changed || lost;
  }
  const bool estimated = status == LivePresentationStatus::Estimated;
  const bool current_generation = product.generation == generation_;
  bool sampled = false;
  if (current_generation && source.generation != generation_) {
   source.generation = generation_;
   source.screen_ms = static_cast<double>(feedback.monotonic_ns - product.product_ns) / 1'000'000.0;
   source.age_ms = static_cast<double>(feedback.monotonic_ns - product.arrival.monotonic_ns) / 1'000'000.0;
   source.estimated = estimated;
   screen_.observe(product.product_ns, feedback.monotonic_ns, now, estimated);
   source_to_display_.observe(product.arrival.monotonic_ns, feedback.monotonic_ns, now, estimated);
   sampled = true;
  }
  if (sampled && product.measured && product.model_generation) {
   const auto epoch = now / kTimingPeriodNs;
   analyzed_windows_[epoch % analyzed_windows_.size()] = {epoch, product.model_generation};
  }
  if (!active || hidden_surface_ == feedback.surface || feedback.monotonic_ns <= barrier_ns_ ||
      feedback.monotonic_ns < last_display_ns_ || (feedback.monotonic_ns == last_display_ns_ && feedback.texture < current_.texture) ||
      feedback.texture < uncertain_after_texture_) return sampled;
  last_display_ns_ = feedback.monotonic_ns;
  const bool changed = current_.ordinal != product.arrival.ordinal || status_ != status;
  current_ = {product.arrival.ordinal, feedback.texture, source};
  if (!current_generation) current_.observation.generation = 0;
  status_ = status;
  return changed || sampled;
 }
 void merge(LivePerformance& result) const noexcept {
  auto& timing = result.timing;
  const auto end = timing.window_end_ns;
  timing.post = post_.snapshot(end);
  timing.source_to_product = source_to_product_.snapshot(end);
  timing.screen = screen_.snapshot(end);
  timing.source_to_display = source_to_display_.snapshot(end);
  timing.displayed_model_generation = 0;
  timing.screen_window_incomplete = false;
  if (end >= kTimingPeriodNs) {
   const auto epoch = end / kTimingPeriodNs - 1;
   timing.screen_window_incomplete = lost_[epoch % lost_.size()] == epoch + 1;
   const auto& analyzed = analyzed_windows_[epoch % analyzed_windows_.size()];
   if (analyzed.epoch == epoch) timing.displayed_model_generation = analyzed.model;
  }
  if (timing.screen_window_incomplete) timing.source_to_display.samples = timing.screen.samples = 0;
  timing.presentation = status_;
  timing.screen.latest_ms.reset();
  timing.source_to_display.latest_ms.reset();
  timing.display_frames_behind.reset();
  if (!current_.ordinal || current_.ordinal > timing.newest_ordinal) return;
  timing.display_frames_behind = timing.newest_ordinal - current_.ordinal;
  if (current_.observation.generation == generation_) {
   timing.screen.latest_ms = current_.observation.screen_ms;
   timing.source_to_display.latest_ms = current_.observation.age_ms;
   timing.screen.latest_estimated = timing.source_to_display.latest_estimated = current_.observation.estimated;
  }
 }
private:
 struct Source {
  std::uint64_t ordinal{}, generation{};
  double screen_ms{}, age_ms{};
  bool estimated{};
 };
 struct Display {
  std::uint64_t ordinal{}, texture{};
  Source observation{};
 } current_;
 struct AnalyzedWindow { std::uint64_t epoch{}, model{}; };
 void mark_loss(std::uint64_t first, std::uint64_t last, std::uint64_t now) noexcept {
  // The loss is accepted in this native interval. Also invalidate any still
  // visible interval overlapping the actual missing compositor observations.
  const auto epoch = now / kTimingPeriodNs;
  lost_[epoch % lost_.size()] = epoch + 1;
  if (epoch && first && first <= last && first / kTimingPeriodNs < epoch && last / kTimingPeriodNs >= epoch - 1)
   lost_[(epoch - 1) % lost_.size()] = epoch;
 }
 std::array<Product, 128> products_{};
 std::array<Source, 128> sources_{};
 std::array<AnalyzedWindow, 2> analyzed_windows_{};
 std::array<std::uint64_t, 2> lost_{};
 TimedMeasurement post_, source_to_product_, screen_, source_to_display_;
 std::uint64_t last_failure_texture_{}, uncertain_after_texture_{}, last_product_ordinal_{}, last_post_ordinal_{}, generation_{1}, barrier_ns_{}, last_display_ns_{};
 std::uint32_t current_surface_{}, hidden_surface_{};
 LivePresentationStatus status_ = LivePresentationStatus::Waiting;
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
