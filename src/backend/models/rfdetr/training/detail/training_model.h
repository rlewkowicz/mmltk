#pragma once
#include "backend/models/rfdetr/core/model_fwd.h"
#include <memory>
#include <span>
#include <stop_token>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <functional>
#include <exception>
#include <optional>
#include <vector>
#include "backend/models/rfdetr/training/checkpoint/detail/training_artifact.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/training_metrics.h"

namespace mmltk::common::concurrency {
class WorkerPool;
}

namespace mmltk::backend::data {
class DatasetLoader;
}

namespace mmltk::backend::models::rfdetr {
class RuntimeContext;
class TrainingDataPlan;
class TrainingValidationRuntime;
class TrainingSnapshotPublication;
class TrainingLanes;

namespace testsupport {
struct TrainingPreparationTestAccess;
}
struct DistributedContext;
struct TrainingPrecision;
struct TrainingRunObservation;
struct DetectionConfig;
struct TrainingEpochDraws;
struct TrainingScheduleState;
struct EvalPassResult;
struct PhaseTiming;

namespace detail {
struct TrainingContinuation;
class TrainingBatchTrial;
}  // namespace detail

/// Owns mutable state for one model trajectory and uses the communication turn granted by the
/// session.
class TrainingModel final {
public:
  /// Takes a model and loader for one shard, borrowing the runtime and data plan and requiring the
  /// matching initial epoch schedule.
  TrainingModel(TrainRequest, const TrainingBatchPartition&, std::size_t model_index,
                RuntimeContext&, std::unique_ptr<mmltk::backend::data::DatasetLoader>,
                std::shared_ptr<NativeRfDetrModel>, const TrainingDataPlan&,
                std::shared_ptr<const TrainingEpochDraws>, DistributedContext, TrainingPrecision,
                DetectionConfig, std::function<void(std::uint64_t, std::exception_ptr)> failure);
  /// Releases trajectory resources and retires lane work with their owning components.
  ~TrainingModel();
  /// Prevents duplication of mutable optimizer and data cursor ownership.
  TrainingModel(const TrainingModel&) = delete;
  /// Forbids replacing a trajectory by copying another model's live state.
  TrainingModel& operator=(const TrainingModel&) = delete;
  /// Stages compatible model, optimizer, clock and donor state at a complete attempt boundary
  /// before installation.
  void stage_resume(const DecodedNativeModelState&, const detail::TrainingContinuation&,
                    std::shared_ptr<const TrainingEpochDraws>);
  /// Installs a staged restart, broadcasts model and optimizer state and restores EMA and progress
  /// after admission.
  void commit_resume();
  /// Starts workers after resume admission, requiring an isolated fresh trajectory for capacity
  /// trials.
  void start(std::shared_ptr<mmltk::common::concurrency::WorkerPool>,
             TrainingRunObservation* observation = nullptr,
             detail::TrainingBatchTrial* trial = nullptr);
  /// Applies epoch policy to the matching model schedule and optionally defers loader startup.
  void begin_epoch(std::shared_ptr<const TrainingEpochDraws>, bool defer_draws = false);
  /// Installs rank-local draws using storage-aware placement when required.
  void begin_draws();
  /// Reports whether the logical cursor has reached this epoch's microbatch count.
  [[nodiscard]] bool exhausted() const;
  /// Completes an optimizer attempt and returns successful global images, zero for exhaustion or
  /// recoverable overflow. Only speculative annotation work may remain.
  [[nodiscard]] std::uint64_t attempt(const std::stop_token& stop = {});
  /// Requires a nonempty completed epoch, drains loader and target work and advances the
  /// continuation cursor.
  void end_epoch();
  /// Captures normalization state for continuation outside an active snapshot publication.
  void capture_training_banks();
  /// Recalibrates active running statistics after draining training, preserving ordinary buffers
  /// during separate EMA calibration.
  void prepare_evaluation();
  /// Recomputes merged candidate running buffers on training draws and rejects incompatible
  /// normalization inventories.
  void calibrate_selection(NativeRfDetrModel&, std::shared_ptr<data::DatasetLoader>,
                           std::vector<NormalizedModelStateEntry>&);
  /// Records the profiled batch grant in the pending restart or active continuation.
  void admit_batch_grant(const TrainingBatchGrant&);
  /// Number of active normalization layers managed by this trajectory.
  [[nodiscard]] std::size_t active_batch_norm() const;
  /// Physical lane capacity admitted for the model's microbatch and normalization requirements.
  [[nodiscard]] std::size_t admitted_lanes() const;
  /// Freezes continuation and weight values after attempts and merges drain. Keep the guard through
  /// the final synchronous archive callback.
  [[nodiscard]] TrainingSnapshotPublication begin_publication();
  /// Returns model-scoped epoch progress, throughput since resumption and current loss and
  /// learning-rate metrics.
  [[nodiscard]] TrainingMetricProgress progress(TrainingPhase) const;
  /// Runs scheduled validation with the requested ordinary or admitted EMA weights and drains
  /// validation before restoring training.
  [[nodiscard]] EvalPassResult evaluate(
      TrainingValidationRuntime&, EvaluatedWeights,
      const std::function<void(const PhaseTiming&, std::size_t)>&);
  /// Publishes a uniquely named evaluated snapshot and returns the candidate with lightweight
  /// admission evidence.
  [[nodiscard]] TrainingArtifactCandidate save_candidate(
      const NativeCheckpointMetadata&, const std::filesystem::path&, std::string_view session,
      std::string_view initialization, std::string_view configuration, std::string_view validation,
      std::uint64_t merge, EvaluatedWeights, const EvalSummary&);
  /// Checks model identity and retained proof, keeping only a strictly better validation score.
  void remember_candidate(TrainingArtifactCandidate);
  /// Publishes the frozen ordinary weights under a fresh model and epoch name.
  void save_ordinary_epoch(const NativeCheckpointMetadata&, const std::filesystem::path&);
  /// Borrows the best retained validation candidate, empty until one is admitted.
  [[nodiscard]] const std::optional<TrainingArtifactCandidate>& best() const;
  /// Saves the active snapshot's complete training state with attempt and original descriptor
  /// provenance.
  void save_resume(const std::filesystem::path&, const NativeCheckpointMetadata&,
                   std::string_view attempt, const std::filesystem::path& original_descriptor,
                   const TrainRequest& original_request);
  /// Borrows the mutable native model only when no snapshot publication is active.
  [[nodiscard]] NativeRfDetrModel& model();
  /// Borrows named ordinary values eligible for averaging, excluding separately managed
  /// normalization banks.
  [[nodiscard]] const std::vector<NormalizedModelStateEntry>& merge_state() const;
  /// Returns the logical model identity assigned by the data shard.
  [[nodiscard]] std::uint64_t id() const;
  /// Borrows current scheduler counters and group rates for progress or continuation.
  [[nodiscard]] const TrainingScheduleState& schedule() const;
  /// Advances the parameter version after an external ordinary-weight change outside publication.
  void ordinary_changed();

private:
  friend struct testsupport::TrainingPreparationTestAccess;
  /// Provides fixtures access to initialized lanes for this trajectory.
  [[nodiscard]] TrainingLanes& test_lanes();
  struct Impl;
  /// Exclusively owns model-specific training state and borrowed session dependencies.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::models::rfdetr
