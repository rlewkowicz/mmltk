#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include "training_schedule.h"
#include "training_epoch_policy.h"
#include "training_data_state.h"
#include "training_metric_state.h"
#include "training_normalization_state.h"
#include <optional>
#include <string>
#include <string_view>
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/models/rfdetr/contract/model_config.h"
#include <torch/types.h>
#include <torch/serialize.h>
namespace mmltk::backend::models::rfdetr {
struct ResumeContinuationManifest {
 bool ema_requested = false;
 bool ema_present = false;
 std::optional<double> scaler_scale;
 std::optional<int64_t> scaler_growth_tracker;
};
void validate_resume_continuation_manifest(const ResumeContinuationManifest& manifest);
namespace detail {
// These are the continuation values distinct from the canonical request.
// Member names are the current native archive keys, including provenance.
struct TrainingContinuationValues {
 int64_t epoch = 0;
 double grad_scaler_scale = 1.0;
 int64_t grad_scaler_growth_tracker = 0;
 int64_t ema_completed_updates = 0;
 MMLTK_MAX_BYTES(64) std::string training_attempt_id {};
 MMLTK_MAX_PATH_BYTES std::string training_original_descriptor{};
 TrainingScheduleState schedule{};
 TrainingEpochPolicyState epoch_policy{};
 TrainingDataContinuation data{};
 TrainingEpochMetricState epoch_metrics{};
 ExecutionFacts execution{};
 NormalizationContinuation normalization{};
 TrainingBatchGrant batch_grant{};
};
MMLTK_REFLECT_FIELDS(TrainingContinuationValues)
struct TrainingContinuation {
 TrainRequest configuration;
 TrainingContinuationValues values;
};
void write_training_configuration(torch::serialize::OutputArchive&, const TrainRequest&);
[[nodiscard]] TrainRequest read_training_configuration(torch::serialize::InputArchive&);
void write_training_continuation(torch::serialize::OutputArchive&, const TrainRequest&, const TrainingContinuationValues&);
// Empty only for weights-only archives. Requires complete, consistent scalar
// continuation; the caller admits the optimizer and ordered EMA tensor state.
[[nodiscard]] std::optional<TrainingContinuation> read_training_continuation(torch::serialize::InputArchive&);
void require_active_training_continuation(const TrainingContinuation&, const TrainRequest&, const TrainingBatchPartition&);
void require_training_capacity(const TrainingBatchGrant&, int rank, int workers, std::string_view test_identity);
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr
