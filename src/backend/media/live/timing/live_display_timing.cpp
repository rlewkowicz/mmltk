#include "live_display_timing.h"
#include "live_analysis_measurement.h"
#include <algorithm>

namespace mmltk::backend::media::live::performance {
void DisplayTiming::reset_processing() noexcept {
  post_ = source_to_product_ = screen_ = source_to_display_ = {};
  analyzed_windows_ = {};
  ++generation_;
}

bool DisplayTiming::retire_peer(std::uint64_t now) noexcept {
  const bool changed = current_.ordinal || status_ != LivePresentationStatus::Waiting;
  current_ = {};
  current_surface_ = hidden_surface_ = 0;
  barrier_ns_ = now;
  last_display_ns_ = 0;
  last_failure_texture_ = uncertain_after_texture_ = 0;
  status_ = LivePresentationStatus::Waiting;
  return changed;
}

void DisplayTiming::committed(Product product, DetectorEnd detector, bool following) noexcept {
  const auto detector_end = detector.ns;
  auto& commit = products_[product.revision % products_.size()];
  commit = {};
  const auto arrival = product.arrival;
  if (!arrival.session || !arrival.ordinal || !arrival.monotonic_ns ||
      product.product_ns < arrival.monotonic_ns)
    return;
  // The first product is counted once during capture, even across processing resets.
  // A newer arrival sharing this slot expires the older identity.
  auto& source = sources_[arrival.ordinal % sources_.size()];
  if (source.arrival.ordinal < arrival.ordinal) {
    source = {.arrival = arrival};
    source_to_product_.observe(arrival.monotonic_ns, product.product_ns, product.product_ns);
  }
  if (source.arrival != arrival)
    return;
  commit = {product, generation_, detector_end};
  if (!following || source.post_generation == generation_ || detector_end < arrival.monotonic_ns ||
      detector_end > product.product_ns)
    return;
  source.post_generation = generation_;
  post_.observe(detector_end, product.product_ns, product.product_ns, detector.estimated);
  commit.pending_model_proof = product.model_generation != 0;
}

bool DisplayTiming::presented(const LiveTiming& timing, const LivePresentationFeedback& feedback,
                              std::uint64_t now) noexcept {
  if (!feedback.capture_session || feedback.capture_session != timing.source_session ||
      !feedback.surface)
    return false;
  if (feedback.surface > current_surface_) {
    current_surface_ = feedback.surface;
    last_display_ns_ = 0;
    current_ = {};
    last_failure_texture_ = uncertain_after_texture_ = 0;
    status_ = LivePresentationStatus::Waiting;
  }
  auto& commit = products_[feedback.product_revision % products_.size()];
  const auto& product = commit.product;
  auto& source = sources_[product.arrival.ordinal % sources_.size()];
  const bool matched = product.revision == feedback.product_revision &&
                       product.arrival.session == feedback.capture_session &&
                       source.arrival == product.arrival;
  auto status = feedback.status;
  const bool confirmed =
      status == LivePresentationStatus::Presented || status == LivePresentationStatus::Estimated;
  if (confirmed &&
      (!matched || feedback.monotonic_ns < product.product_ns || feedback.monotonic_ns > now))
    status = LivePresentationStatus::Lost;
  if (status == LivePresentationStatus::Lost || status == LivePresentationStatus::Unmatched) {
    mark_loss(feedback.first_observed_ns, feedback.last_observed_ns, now);
  }
  const bool active = feedback.surface == current_surface_;
  if (status != LivePresentationStatus::Presented && status != LivePresentationStatus::Estimated) {
    if (auto* probe = LiveMeasurement::configured()) {
      const bool timed = feedback.monotonic_ns && feedback.monotonic_ns <= now;
      if (status == LivePresentationStatus::Lost || status == LivePresentationStatus::Unmatched)
        probe->lost(feedback.first_observed_ns, feedback.last_observed_ns);
      if (auto* window = probe->at(timed ? feedback.monotonic_ns : now)) {
        if (!timed)
          ++window->counters[CounterMetric::untimed_feedback_at_notice];
        if ((status == LivePresentationStatus::Lost ||
             status == LivePresentationStatus::Unmatched) &&
            (!feedback.first_observed_ns || feedback.first_observed_ns > feedback.last_observed_ns))
          ++window->counters[CounterMetric::overlapping_loss_reports];
        if (confirmed && matched &&
            (feedback.monotonic_ns < product.product_ns || feedback.monotonic_ns > now))
          ++window->counters[CounterMetric::invalid_display_clocks];
        if (status == LivePresentationStatus::Discarded)
          ++window->counters[CounterMetric::discarded];
        else if (status == LivePresentationStatus::Hidden)
          ++window->counters[CounterMetric::hidden];
        else
          ++window->counters[CounterMetric::unavailable_feedback];
      }
    }
    const bool lost =
        status == LivePresentationStatus::Lost || status == LivePresentationStatus::Unmatched;
    if (!active || hidden_surface_ == feedback.surface)
      return lost;
    // An expired physical observation can still establish ordering even though
    // its product is unknown. Untimed discard/loss uses the submitted texture.
    const bool timed_loss = lost && feedback.monotonic_ns && feedback.monotonic_ns <= now;
    if (timed_loss) {
      if (feedback.monotonic_ns <= barrier_ns_ || feedback.monotonic_ns < last_display_ns_ ||
          (feedback.monotonic_ns == last_display_ns_ && feedback.texture < current_.texture))
        return true;
      last_display_ns_ = feedback.monotonic_ns;
    } else if (feedback.texture &&
               (feedback.texture < last_failure_texture_ || feedback.texture < current_.texture)) {
      return lost;
    }
    const bool changed = status_ != status;
    last_failure_texture_ = std::max(last_failure_texture_, feedback.texture);
    // A discarded commit leaves the preceding image on screen.
    if (status == LivePresentationStatus::Hidden)
      hidden_surface_ = feedback.surface;
    if (status != LivePresentationStatus::Discarded) {
      current_ = {};
      if (!timed_loss)
        uncertain_after_texture_ = std::max(uncertain_after_texture_, feedback.texture);
    }
    status_ = status;
    return changed || lost;
  }
  const bool estimated = status == LivePresentationStatus::Estimated;
  const bool current_generation = commit.generation == generation_;
  if (current_generation)
    if (auto* sample = AnalysisMeasurement::source(product.arrival))
      sample->physical.add({product.arrival, product.product_ns, product.revision,
                            commit.detector_end, feedback.monotonic_ns, feedback.texture, estimated,
                            product.model_generation,
                            feedback.peer_epoch == product.peer ? product.peer : 0U,
                            feedback.surface, feedback.publication});
  const bool first_screen = current_generation && source.screen.generation != generation_;
  const bool analyzed = product.model_generation && commit.detector_end;
  if (current_generation && (first_screen || commit.pending_model_proof || analyzed)) {
    if (auto* probe = LiveMeasurement::configured()) {
      if (auto* window = probe->at(feedback.monotonic_ns)) {
        if (first_screen) {
          window
              ->durations[estimated ? DurationMetric::estimated_arrival_to_visible_commit
                                    : DurationMetric::arrival_to_visible_commit]
              .add(feedback.monotonic_ns - product.arrival.monotonic_ns);
          if (product.produced_ns && product.produced_ns <= product.product_ns)
            window
                ->durations[estimated ? DurationMetric::estimated_source_timestamp_to_visible_commit
                                      : DurationMetric::source_timestamp_to_visible_commit]
                .add(feedback.monotonic_ns - product.produced_ns);
          else if (!product.produced_ns)
            ++window->counters[CounterMetric::missing_display_source];
          else
            ++window->counters[CounterMetric::invalid_display_clocks];
        }
        if (commit.pending_model_proof)
          ++window->counters[estimated ? CounterMetric::estimated_analyzed_products
                                       : CounterMetric::presented_analyzed_products];
        if (analyzed) {
          if (auto* analysis = AnalysisMeasurement::at(window))
            analysis->presented({product.arrival, product.model_generation, commit.detector_end},
                                product.produced_ns, product.product_ns, feedback.monotonic_ns,
                                estimated);
        }
      }
    }
  }
  bool sampled = false;
  if (first_screen) {
    source.screen = {
      generation_, static_cast<double>(feedback.monotonic_ns - product.product_ns) / 1'000'000.0,
      static_cast<double>(feedback.monotonic_ns - product.arrival.monotonic_ns) / 1'000'000.0,
      estimated};
    screen_.observe(product.product_ns, feedback.monotonic_ns, now, estimated);
    source_to_display_.observe(product.arrival.monotonic_ns, feedback.monotonic_ns, now, estimated);
    sampled = true;
  }
  if (current_generation && commit.pending_model_proof) {
    const auto epoch = now / kTimingPeriodNs;
    analyzed_windows_[epoch % analyzed_windows_.size()] = {epoch, product.model_generation};
    commit.pending_model_proof = false;
    sampled = true;
  }
  if (!active || hidden_surface_ == feedback.surface || feedback.monotonic_ns <= barrier_ns_ ||
      feedback.monotonic_ns < last_display_ns_ ||
      (feedback.monotonic_ns == last_display_ns_ && feedback.texture < current_.texture) ||
      feedback.texture < uncertain_after_texture_)
    return sampled;
  last_display_ns_ = feedback.monotonic_ns;
  const bool changed = current_.ordinal != product.arrival.ordinal || status_ != status;
  current_ = {product.arrival.ordinal, feedback.texture,
              current_generation ? source.screen : Screen{},
              current_generation ? product.pacing : LivePacing{}};
  status_ = status;
  return changed || sampled;
}

void DisplayTiming::merge(LivePerformance& result) const noexcept {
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
    if (analyzed.epoch == epoch)
      timing.displayed_model_generation = analyzed.model;
  }
  if (timing.screen_window_incomplete)
    timing.source_to_display.samples = timing.screen.samples = 0;
  timing.presentation = status_;
  timing.screen.latest_ms.reset();
  timing.source_to_display.latest_ms.reset();
  timing.display_frames_behind.reset();
  timing.pacing = {};
  if (!current_.ordinal || current_.ordinal > timing.newest_ordinal)
    return;
  timing.display_frames_behind = timing.newest_ordinal - current_.ordinal;
  if (current_.observation.generation == generation_) {
    timing.pacing = current_.pacing;
    timing.screen.latest_ms = current_.observation.screen_ms;
    timing.source_to_display.latest_ms = current_.observation.age_ms;
    timing.screen.latest_estimated = timing.source_to_display.latest_estimated =
        current_.observation.estimated;
  }
}

void DisplayTiming::mark_loss(std::uint64_t first, std::uint64_t last, std::uint64_t now) noexcept {
  // The loss is accepted in this native interval. Also invalidate any still
  // visible interval overlapping the actual missing compositor observations.
  const auto epoch = now / kTimingPeriodNs;
  lost_[epoch % lost_.size()] = epoch + 1;
  if (epoch && first && first <= last && first / kTimingPeriodNs < epoch &&
      last / kTimingPeriodNs >= epoch - 1)
    lost_[(epoch - 1) % lost_.size()] = epoch;
}
}  // namespace mmltk::backend::media::live::performance
