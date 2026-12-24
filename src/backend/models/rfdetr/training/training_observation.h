#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "src/backend/models/rfdetr/contract/evaluation_metrics.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
namespace mmltk::backend::models::rfdetr {
// Opt-in evidence belongs to a single synchronous run and never contributes
// to sampling, updates, checkpoint identity or resource lifetime.
struct TrainingRunObservation final {
 static constexpr std::uint64_t warmup = 20;
 struct Interval final {
  std::uint64_t first_attempt{}, past_attempt{}, images{}, updates{};
  std::int64_t start_ns{}, finish_ns{};
 };
 struct Attempt final {
  std::uint64_t model{}, epoch{}, consumed{}, microbatches{}, successful{};
  std::int64_t ema_age{};
  double scale{}, momentum{};
  int growth{};
  std::vector<double> rates;
 };
 struct Draws final {
  std::uint64_t epoch{}, model{}, images{}, unused{};
  std::string sha256;
 };
 std::vector<Interval> epochs, warm_intervals;
 std::vector<Attempt> chronology;
 std::vector<double> attempt_losses;
 // Explicit numerical diagnostics only; zero leaves GPU tensors untouched.
 std::string update_trace_directory;
 std::uint64_t update_trace_limit{};
 std::vector<Draws> schedules;
 std::uint64_t sampled_card_used_bytes{}, allocator_reserved_peak_bytes{}, missing_publications{};
 std::size_t admitted_lanes{};
 std::vector<EvaluationMetricDetail> held_out;
 std::uint64_t images{}, attempts{}, successful_updates{}, warm_allocations{}, warm_segments{}, warm_pinned_requests{}, warm_pinned_blocks{}, publication_samples{};
 double input_wait_seconds{}, completion_wait_seconds{}, barrier_seconds{}, training_seconds{}, model_setup_seconds{}, first_attempt_seconds{};
 double observation_wait_seconds{}, calibration_seconds{}, recalibration_seconds{};
 double publication_ms{}, overlap_ms{};
};
MMLTK_REFLECT_FIELDS(TrainingRunObservation::Interval)
MMLTK_REFLECT_FIELDS(TrainingRunObservation::Attempt)
MMLTK_REFLECT_FIELDS(TrainingRunObservation::Draws)
MMLTK_REFLECT_FIELDS(TrainingRunObservation)
}  // namespace mmltk::backend::models::rfdetr
