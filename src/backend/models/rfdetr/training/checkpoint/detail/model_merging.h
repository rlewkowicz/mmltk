#pragma once
#include <cstdint>
#include <filesystem>
#include <memory>
#include "training_artifact.h"
#include "backend/models/rfdetr/core/layers/batch_norm_layer.h"
#include <functional>
#include <span>
#include <string>
#include <vector>
#include <torch/types.h>
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"

namespace mmltk::backend::models::rfdetr {
/// Owns an independent weighted candidate of named model values, excluding optimizer, scaler,
/// clocks and EMA state.
class NativeModelAverage final {
public:
  /// Combines matching inventories with finite nonnegative weights of positive finite sum,
  /// retaining the first input's running buffers for calibration.
  void prepare(std::span<const std::vector<NormalizedModelStateEntry>* const>,
               std::span<const double> coefficients,
               std::span<const detail::BatchNormLayer> layers = {});
  /// Checks every receiver's names, shapes, source types and devices before copying the prepared
  /// average into any receiver.
  void install(std::span<const std::vector<NormalizedModelStateEntry>* const> receivers) const;

  /// Borrows the candidate inventory, which another preparation may replace.
  [[nodiscard]] const std::vector<NormalizedModelStateEntry>& values() const noexcept {
    return values_;
  }

private:
  /// Independent accumulation tensors using at least single precision for floating-point averages.
  std::vector<NormalizedModelStateEntry> values_;
  /// Original element types required when installing the accumulated values.
  std::vector<at::ScalarType> source_types_;
  /// Per-device boolean reductions for validating values before installation.
  std::vector<torch::Tensor> checks_;
  /// Permits installation only after candidate preparation succeeds.
  bool prepared_ = false;
};

/// Persists the round and interval positions of a model averaging schedule.
struct TrainingMergeState final {
  /// Number of drained rounds containing at least one attempt.
  std::uint64_t round = 0;
  /// Number of nonempty averaging intervals retired.
  std::uint64_t merge = 0;
  /// Count of participating rounds since the last interval was retired.
  std::uint64_t interval_rounds = 0;
};

/// Tracks rounds containing at least one attempt, advancing only after every participating and idle
/// slot has drained.
class TrainingMergeSchedule final {
public:
  /// Restores schedule counters, rejecting a zero interval or pending rounds incompatible with the
  /// configured cadence.
  explicit TrainingMergeSchedule(const TrainLaneConfiguration&, TrainingMergeState = {});
  /// Counts a nonempty round and reports when a round-based merge becomes due, checking counter
  /// overflow.
  [[nodiscard]] bool finish_round(bool contained_attempts);

  /// Reports whether any participating rounds remain unmerged.
  [[nodiscard]] bool pending() const noexcept { return state_.interval_rounds != 0; }

  /// Counts a pending merge and clears its interval, doing nothing for an empty interval.
  void retire_interval();

  /// Borrows counters suitable for checkpointing at a drained boundary.
  [[nodiscard]] const TrainingMergeState& state() const noexcept { return state_; }

private:
  /// Determines whether round completion itself triggers averaging.
  TrainMergeCadence cadence_;
  /// Enables interval accounting for periodic model averaging.
  bool enabled_;
  /// Positive number of rounds per round-triggered merge.
  std::uint64_t interval_;
  /// Current session round, completed merges and outstanding interval progress.
  TrainingMergeState state_;
};

/// Associates one logical model's evaluated artifact with optional retained evidence and an
/// averaging weight.
struct TrainingSelectionCandidate final {
  /// Evaluated native weights and their selection metric for this model.
  TrainingArtifact artifact;
  /// Relative contribution under explicit weighting, normalized by the positive total.
  double coefficient = 1;
  /// Optional shared proof for rechecking the exact named input before selection.
  std::shared_ptr<const TrainingArtifactAdmission> admission;
};

/// Specifies which running statistics a merged trial must rebuild before evaluation.
struct SelectionNormalization final {
  /// Borrowed batch normalization inventory identifying running buffers excluded from averaging.
  std::span<const detail::BatchNormLayer> layers;
  /// Required callback for recalibrating merged entries when running layers are present.
  std::function<void(std::vector<NormalizedModelStateEntry>&)> recalibrate;
};

/// Selects compatible candidates, evaluates merged trials from fresh saved files and publishes the
/// descriptor last without replacing ingredient files.
[[nodiscard]] TrainingSelection select_training_artifact(
    std::span<const TrainingSelectionCandidate>, TrainFinalPolicy, ModelTask task,
    const std::filesystem::path& output,
    std::function_ref<EvalSummary(const std::filesystem::path&)> evaluate,
    SelectionNormalization normalization = {});
}  // namespace mmltk::backend::models::rfdetr
