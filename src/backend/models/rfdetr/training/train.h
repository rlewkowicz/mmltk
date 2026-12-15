#pragma once
#include <array>
#include <string>
#include <filesystem>
#include <functional>
#include <stop_token>
#include <optional>
#include <vector>
#include <inplace_vector>
#include <cstdint>
#include <stdexcept>
#include "src/backend/models/rfdetr/contract/artifacts.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/core/evaluation.h"
#include "src/backend/models/rfdetr/contract/training_metrics.h"
namespace mmltk::backend::models::rfdetr {
class TrainingPeerCancelled final : public std::runtime_error {
public:
 TrainingPeerCancelled() : std::runtime_error("training peer cancelled") {}
};
// Opt-in evidence belongs to a single synchronous run and never contributes
// to sampling, updates, checkpoint identity or resource lifetime.
struct TrainingRunObservation final {
 static constexpr std::uint64_t warmup=20;
 struct Interval final {
  std::uint64_t first_attempt{},past_attempt{},images{},updates{};
  std::int64_t start_ns{},finish_ns{};
 };
 struct Attempt final {
  std::uint64_t model{},epoch{},consumed{},microbatches{},successful{};
  std::int64_t ema_age{};
  double scale{},momentum{};
  int growth{};
  std::vector<double> rates;
 };
 std::vector<Interval> epochs,warm_intervals;
 std::vector<Attempt> chronology;
 struct Draws final {
  std::uint64_t epoch{},model{},images{},unused{};
  std::string sha256;
 };
 std::vector<Draws> schedules;
 std::uint64_t sampled_card_used_bytes{},allocator_reserved_peak_bytes{},missing_publications{};
 std::size_t admitted_lanes{};
 std::vector<EvaluationMetricDetail> held_out;
 std::uint64_t images{},attempts{},successful_updates{},warm_allocations{},warm_segments{},warm_pinned_requests{},warm_pinned_blocks{},publication_samples{};
 double input_wait_seconds{},completion_wait_seconds{},barrier_seconds{},training_seconds{},model_setup_seconds{},first_attempt_seconds{},observation_wait_seconds{},calibration_seconds{},recalibration_seconds{};
 double publication_ms{},overlap_ms{};
};
struct TrainRunResult {
 ResolvedModelArtifacts artifacts;
 GpuAugmentationConfig gpu_augmentation;
 std::filesystem::path output_dir;
 std::filesystem::path checkpoint_path;
 int last_epoch = -1;
 std::uint64_t completed_epochs = 0;
 std::inplace_vector<TrainingMetricProgress, 32> history;
 std::optional<EvalSummary> test_summary;
 std::optional<TrainingSelection> selected;
 std::optional<TrainingDeployment> deployment;
};
[[nodiscard]] TrainRequest finalize_train_request(TrainRequest request);
TrainRunResult run_training(const TrainRequest& request, std::function_ref<std::stop_token()> deployment_stop = [] { return std::stop_token{}; }, TrainingRunObservation* observation=nullptr);
void print_training_summary(const TrainRequest& request, const TrainRunResult& result);
}  // namespace mmltk::backend::models::rfdetr
