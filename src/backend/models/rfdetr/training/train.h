#pragma once
#include <filesystem>
#include <stop_token>
#include <optional>
#include <inplace_vector>
#include <cstdint>
#include <stdexcept>
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/evaluation_metrics.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/contract/training_metrics.h"

namespace mmltk::backend::models::rfdetr {
struct TrainingRunObservation;

/// Signals a training stop accepted before native completion, including a coordinated distributed
/// stop.
class TrainingCancelled final : public std::runtime_error {
public:
  /// Supplies the cancellation diagnostic propagated after training stops.
  TrainingCancelled() : std::runtime_error("training cancelled") {}
};

/// Signals peer-side cancellation so the reporting rank can publish the underlying training
/// failure.
class TrainingPeerCancelled final : public std::runtime_error {
public:
  /// Distinguishes peer cancellation from an ordinary requested training stop.
  TrainingPeerCancelled() : std::runtime_error("training peer cancelled") {}
};

/// Collects resolved training artifacts, recent observations and any selected, tested or deployed
/// output.
struct TrainRunResult {
  /// Describes the admitted native model, configuration and class layout.
  ResolvedModelArtifacts artifacts;
  /// Records the configured GPU augmentation policy before per-epoch changes.
  GpuAugmentationConfig gpu_augmentation;
  /// Locates the run’s metrics, selection and checkpoint outputs.
  std::filesystem::path output_dir;
  /// Identifies the latest admitted or published session checkpoint on the reporting rank.
  std::filesystem::path checkpoint_path;
  /// Gives the zero-based last epoch reached, starting at minus one for a fresh run.
  int last_epoch = -1;
  /// Counts epochs published by the reporting rank during this invocation, excluding earlier
  /// checkpoint progress.
  std::uint64_t completed_epochs = 0;
  /// Retains the reporting rank's latest 32 scheduled validation observations, evicting the oldest
  /// first.
  std::inplace_vector<TrainingMetricProgress, 32> history;
  /// Holds final test metrics when the selected output was evaluated on a test split.
  std::optional<EvalSummary> test_summary;
  /// Identifies the chosen native artifact and its validation evidence on the reporting rank.
  std::optional<TrainingSelection> selected;
  /// Records the optional post-selection deployment outcome, including cancellation or failure.
  std::optional<TrainingDeployment> deployment;
};

/// Infers a missing non-resume preset from the weight filename, applies the applicable device
/// partition and validates the request.
[[nodiscard]] TrainRequest finalize_train_request(TrainRequest request);
/// Runs synchronously with optional borrowed measurements, propagating training cancellation and
/// reporting optional deployment failures separately.
TrainRunResult run_training(const TrainRequest& request, std::stop_token stop = {},
                            TrainingRunObservation* observation = nullptr);
/// Reports training and selection outcomes through info logging or standard output, skipping
/// nonzero distributed ranks.
void print_training_summary(const TrainRequest& request, const TrainRunResult& result);
}  // namespace mmltk::backend::models::rfdetr
