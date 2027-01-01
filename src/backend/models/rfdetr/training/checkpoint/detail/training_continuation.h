#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include "backend/models/rfdetr/training/optimization/training_schedule.h"
#include "backend/models/rfdetr/training/optimization/training_epoch_policy.h"
#include "backend/models/rfdetr/training/input/detail/training_data_state.h"
#include "backend/models/rfdetr/training/telemetry/training_metric_state.h"
#include "backend/models/rfdetr/training/distributed/detail/training_normalization_state.h"
#include <optional>
#include <string>
#include <string_view>
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include <torch/types.h>
#include <torch/serialize.h>

namespace mmltk::backend::models::rfdetr {
/// Collects optional continuation facts that must agree before resume state may be installed.
struct ResumeContinuationManifest {
  /// Whether the saved training configuration expects EMA state.
  bool ema_requested = false;
  /// Whether an EMA archive accompanies the optimizer.
  bool ema_present = false;
  /// Optional positive loss scale representable with its reciprocal in single precision.
  std::optional<double> scaler_scale;
  /// Optional nonnegative growth counter paired with the saved loss scale.
  std::optional<int64_t> scaler_growth_tracker;
};

/// Rejects EMA disagreement, incomplete scaler pairs, unsafe reciprocal scales or counts outside
/// nonnegative integer range.
void validate_resume_continuation_manifest(const ResumeContinuationManifest& manifest);

namespace detail {
/// Names the archive fields for restart state and provenance kept separately from the training
/// request.
struct TrainingContinuationValues {
  /// Saved policy epoch, which must agree with the applied scheduler event.
  int64_t epoch = 0;
  /// Positive gradient multiplier persisted at double precision and checked for safe float use.
  double grad_scaler_scale = 1.0;
  /// Number of scaler growth observations carried into the next attempt.
  int64_t grad_scaler_growth_tracker = 0;
  /// EMA update age checked against model attempts for a session resume.
  int64_t ema_completed_updates = 0;
  /// Nonempty identifier of the publishing attempt, limited to 64 bytes.
  MMLTK_MAX_BYTES(64) std::string training_attempt_id {};
  /// Bounded path recording the original class descriptor provenance.
  MMLTK_MAX_PATH_BYTES std::string training_original_descriptor{};
  /// Learning-rate clocks and absolute group rates at the saved boundary.
  TrainingScheduleState schedule{};
  /// Saved epoch decisions needed to continue without repeating policy events.
  TrainingEpochPolicyState epoch_policy{};
  /// Logical shard, microbatch cursor and donor history for the next input.
  TrainingDataContinuation data{};
  /// Partial epoch totals that must agree with the saved microbatch cursor.
  TrainingEpochMetricState epoch_metrics{};
  /// Resolved training products checked against the saved request.
  ExecutionFacts execution{};
  /// Per-member normalization state needed to restore physical training placement.
  NormalizationContinuation normalization{};
  /// Measured memory limits and worker capacities attached to a profiled batch.
  TrainingBatchGrant batch_grant{};
};
MMLTK_REFLECT_FIELDS(TrainingContinuationValues)

/// Pairs the saved canonical training request with its validated restart values.
struct TrainingContinuation {
  /// Training options governing compatibility with the active request.
  TrainRequest configuration;
  /// Saved continuation fields independent of the optimizer and EMA tensor payloads.
  TrainingContinuationValues values;
};

/// Encodes the reusable training request as a bounded CBOR archive record.
void write_training_configuration(torch::serialize::OutputArchive&, const TrainRequest&);
/// Decodes saved configuration and rejects missing records or incomplete placement policy.
[[nodiscard]] TrainRequest read_training_configuration(torch::serialize::InputArchive&);
/// Validates request and clocks before writing configuration, supervision and continuation fields.
void write_training_continuation(torch::serialize::OutputArchive&, const TrainRequest&,
                                 const TrainingContinuationValues&);
/// Returns empty only for weights-only archives and rejects inconsistent continuation. Callers
/// separately admit optimizer and ordered EMA tensors.
[[nodiscard]] std::optional<TrainingContinuation> read_training_continuation(
    torch::serialize::InputArchive&);
/// Checks resume compatibility with the active request and partition, forbidding shorter training
/// horizons or incompatible execution policies.
void require_active_training_continuation(const TrainingContinuation&, const TrainRequest&,
                                          const TrainingBatchPartition&);
/// Requires a positive worker count within the rank's profiled capacity and a matching test
/// identity when supplied.
void require_training_capacity(const TrainingBatchGrant&, int rank, int workers,
                               std::string_view test_identity);
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr
