#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "backend/models/rfdetr/contract/evaluation_metrics.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::models::rfdetr {
/// Collects opt-in evidence for one synchronous run independently of sampling, updates, checkpoint
/// identity and resource ownership.
struct TrainingRunObservation final {
  /// Number of initial attempts excluded from steady-state measurements.
  static constexpr std::uint64_t warmup = 20;

  /// Captures an epoch or warm measurement window with half-open attempt bounds.
  struct Interval final {
    /// Zero-based attempt index at the start of the window.
    std::uint64_t first_attempt{};
    /// Exclusive attempt bound at the end of the window.
    std::uint64_t past_attempt{};
    /// Number of images counted during this interval.
    std::uint64_t images{};
    /// Successful optimizer updates within the measured attempts.
    std::uint64_t updates{};
    /// Monotonic start timestamp in nanoseconds.
    std::int64_t start_ns{};
    /// Monotonic end timestamp in nanoseconds after stream drainage.
    std::int64_t finish_ns{};
  };

  /// Records model clocks and optimization settings after a consumed attempt.
  struct Attempt final {
    /// Logical model that consumed the attempt.
    std::uint64_t model{};
    /// Scheduler epoch at the observation boundary.
    std::uint64_t epoch{};
    /// Cumulative attempts including skipped optimizer updates.
    std::uint64_t consumed{};
    /// Cumulative logical microbatches consumed by this model.
    std::uint64_t microbatches{};
    /// Cumulative successful optimizer updates for this model.
    std::uint64_t successful{};
    /// EMA update count, zero when EMA is disabled.
    std::int64_t ema_age{};
    /// Gradient multiplier after updating the scaler.
    double scale{};
    /// Momentum held by the schedule at this attempt.
    double momentum{};
    /// Scaler growth tracker after the attempt.
    int growth{};
    /// Absolute learning rates in optimizer group order.
    std::vector<double> rates;
  };

  /// Identifies the logical schedule observed for one model epoch.
  struct Draws final {
    /// Epoch for which the training schedule was admitted.
    std::uint64_t epoch{};
    /// Logical model whose shard supplied the draws.
    std::uint64_t model{};
    /// Number of scheduled image positions including repeated samples.
    std::uint64_t images{};
    /// Tail draws excluded from complete training attempts.
    std::uint64_t unused{};
    /// Digest of ordered image indices, draw keys and microbatch keys.
    std::string sha256;
  };

  /// Measured intervals covering each completed training epoch.
  std::vector<Interval> epochs;
  /// Measured epoch portions after the initial warmup attempts.
  std::vector<Interval> warm_intervals;
  /// Ordered observations of model clocks and optimizer settings.
  std::vector<Attempt> chronology;
  /// Reduced step loss recorded alongside each observed attempt.
  std::vector<double> attempt_losses;
  /// Optional destination for numerical optimizer and lane tensor archives.
  std::string update_trace_directory;
  /// Limits optimizer traces by consumed attempts and lane traces by parameter version, including
  /// the boundary version. Zero disables both.
  std::uint64_t update_trace_limit{};
  /// Per-model schedule fingerprints for checking deterministic draws.
  std::vector<Draws> schedules;
  /// Largest sampled difference between total and free card memory in bytes.
  std::uint64_t sampled_card_used_bytes{};
  /// Peak reserved CUDA caching allocator memory observed in bytes.
  std::uint64_t allocator_reserved_peak_bytes{};
  /// Count of unavailable gradient publication timing observations.
  std::uint64_t missing_publications{};
  /// Lane capacity admitted for the first training trajectory.
  std::size_t admitted_lanes{};
  /// Detailed metrics from the last scheduled validation pass in the requested final epoch.
  std::vector<EvaluationMetricDetail> held_out;
  /// Total images counted across observed attempts.
  std::uint64_t images{};
  /// Count of completed attempts including overflow skips.
  std::uint64_t attempts{};
  /// Count of attempts that performed an optimizer update.
  std::uint64_t successful_updates{};
  /// CUDA allocation requests issued in measured warm windows.
  std::uint64_t warm_allocations{};
  /// CUDA allocator segments acquired in measured warm windows.
  std::uint64_t warm_segments{};
  /// Pinned host allocation requests issued during warm measurement.
  std::uint64_t warm_pinned_requests{};
  /// New pinned host allocations recorded in warm windows.
  std::uint64_t warm_pinned_blocks{};
  /// Number of successfully timed gradient bucket publications.
  std::uint64_t publication_samples{};
  /// Seconds spent waiting for training input checkouts.
  double input_wait_seconds{};
  /// Seconds spent waiting for attempt metric completion.
  double completion_wait_seconds{};
  /// Accumulated seconds spent in measured session barriers.
  double barrier_seconds{};
  /// Elapsed seconds attributed to the training portion of epochs.
  double training_seconds{};
  /// Elapsed seconds spent setting up model trajectories.
  double model_setup_seconds{};
  /// Seconds from the first epoch start through the first drained attempt.
  double first_attempt_seconds{};
  /// Seconds spent settling optional publication timing events.
  double observation_wait_seconds{};
  /// Seconds spent in training batch capacity calibration.
  double calibration_seconds{};
  /// Seconds spent preparing evaluation or selection running statistics.
  double recalibration_seconds{};
  /// Summed gradient publication duration in milliseconds.
  double publication_ms{};
  /// Publication milliseconds overlapping gradient production, clipped to each measured interval.
  double overlap_ms{};
};
MMLTK_REFLECT_FIELDS(TrainingRunObservation::Interval)
MMLTK_REFLECT_FIELDS(TrainingRunObservation::Attempt)
MMLTK_REFLECT_FIELDS(TrainingRunObservation::Draws)
MMLTK_REFLECT_FIELDS(TrainingRunObservation)
}  // namespace mmltk::backend::models::rfdetr
