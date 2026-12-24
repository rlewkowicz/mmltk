#pragma once
#include "src/backend/models/rfdetr/core/model_fwd.h"
#include <memory>
#include <span>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string_view>
#include <functional>
#include <exception>
#include <optional>
#include <vector>
#include "training_artifact.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/backend/models/rfdetr/contract/training_metrics.h"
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
// One trajectory owns all mutable training state. The session grants this owner
// a complete communication turn; no trajectory creates its own ordering protocol.
class TrainingModel final {
public:
 TrainingModel(TrainRequest, const TrainingBatchPartition&, std::size_t model_index, RuntimeContext&, std::unique_ptr<mmltk::backend::data::DatasetLoader>, std::shared_ptr<NativeRfDetrModel>,
  const TrainingDataPlan&, std::shared_ptr<const TrainingEpochDraws>, DistributedContext, TrainingPrecision, DetectionConfig, std::function<void(std::uint64_t, std::exception_ptr)> failure);
 ~TrainingModel();
 TrainingModel(const TrainingModel&) = delete;
 TrainingModel& operator=(const TrainingModel&) = delete;
 void stage_resume(const DecodedNativeModelState&, const detail::TrainingContinuation&, std::shared_ptr<const TrainingEpochDraws>);
 void commit_resume();
 void start(std::shared_ptr<mmltk::common::concurrency::WorkerPool>, TrainingRunObservation* observation = nullptr, detail::TrainingBatchTrial* trial = nullptr);
 void begin_epoch(std::shared_ptr<const TrainingEpochDraws>, bool defer_draws = false);
 void begin_draws();
 [[nodiscard]] bool exhausted() const;
 // Returns successful global image count; an overflow consumes the attempt but
 // contributes zero merge weight. Admitted numerical work is complete at the
 // return boundary; one annotation-only preparation may remain in flight.
 [[nodiscard]] std::uint64_t attempt();
 void end_epoch();
 void capture_training_banks();
 void prepare_evaluation();
 void calibrate_selection(NativeRfDetrModel&, std::shared_ptr<data::DatasetLoader>, std::vector<NormalizedModelStateEntry>&);
 void admit_batch_grant(const TrainingBatchGrant&);
 [[nodiscard]] std::size_t active_batch_norm() const;
 [[nodiscard]] std::size_t admitted_lanes() const;
 // Starts after attempts/merges drain and lives through the session's last
 // synchronous archive callback. Temporary EMA evaluation uses frozen values.
 [[nodiscard]] TrainingSnapshotPublication begin_publication();
 [[nodiscard]] TrainingMetricProgress progress(TrainingPhase) const;
 [[nodiscard]] EvalPassResult evaluate(TrainingValidationRuntime&, EvaluatedWeights, const std::function<void(const PhaseTiming&, std::size_t)>&);
 [[nodiscard]] TrainingArtifactCandidate save_candidate(const NativeCheckpointMetadata&, const std::filesystem::path&, std::string_view session, std::string_view initialization,
  std::string_view configuration, std::string_view validation, std::uint64_t merge, EvaluatedWeights, const EvalSummary&);
 void remember_candidate(TrainingArtifactCandidate);
 void save_ordinary_epoch(const NativeCheckpointMetadata&, const std::filesystem::path&);
 [[nodiscard]] const std::optional<TrainingArtifactCandidate>& best() const;
 void save_resume(const std::filesystem::path&, const NativeCheckpointMetadata&, std::string_view attempt, const std::filesystem::path& original_descriptor, const TrainRequest& original_request);
 [[nodiscard]] NativeRfDetrModel& model();
 [[nodiscard]] const std::vector<NormalizedModelStateEntry>& merge_state() const;
 [[nodiscard]] std::uint64_t id() const;
 [[nodiscard]] const TrainingScheduleState& schedule() const;
 void ordinary_changed();

private:
 friend struct testsupport::TrainingPreparationTestAccess;
 [[nodiscard]] TrainingLanes& test_lanes();
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::models::rfdetr
