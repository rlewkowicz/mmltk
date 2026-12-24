#pragma once
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "encoder_pretraining.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/frameworks/gpu/cuda/device_telemetry.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "evaluation_metrics.h"
#include "execution_plan.h"
#include "class_layout.h"
#include "workflow_requests.h"
#include "training_artifacts.h"
namespace mmltk::backend::models::rfdetr {
inline constexpr std::uint32_t kTrainingRunFormat = 3;
inline constexpr std::size_t kTrainingHistoryPageSize = 32;
inline constexpr std::size_t kTrainingRecordBytes = 512U * 1024U;
// JSON can expand every bounded string byte into a six-byte escape. The compact
// application value and its reusable writer scratch retain their smaller budget.
inline constexpr std::size_t kTrainingProgressDocumentBytes = 12U * 1024U * 1024U;
inline constexpr std::size_t kTrainingProgressWireBytes = 4U * 1024U * 1024U;
inline constexpr std::size_t kTrainingManifestBytes = 4U * 1024U * 1024U;
inline constexpr std::string_view kTrainingPersistenceFailureLine = "\nMMLTK_TRAIN_PERSISTENCE_FAILED_V1\n";
enum class TrainingPhase : std::uint8_t { Starting, Train, Validate, EpochComplete, Completed, Error, Cancelled, Merge };
enum class EvaluationPurpose : std::uint8_t { ScheduledValidation, SelectionValidation, FinalTest };
MMLTK_REFLECT_ENUM(EvaluationPurpose)
enum class TrainingRecordRole : std::uint8_t { Live, Boundary, Epoch, Terminal };
enum class TrainingPreparationStage : std::uint8_t { Runtime, Distributed, Dataset, Model, Optimizers, Checkpoint, Weights, Synchronization, Sampling };
MMLTK_REFLECT_ENUM(TrainingPreparationStage)
inline constexpr std::string_view kTrainingPreparationFile = "preparation.json";
struct TrainingPreparationProgress final {
 TrainingPreparationStage stage = TrainingPreparationStage::Runtime;
 bool operator==(const TrainingPreparationProgress&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingPreparationProgress)
MMLTK_REFLECT_ENUM(TrainingPhase)
MMLTK_REFLECT_ENUM(TrainingRecordRole)
// Hungarian components are raw main-output losses; Match-Free components are
// weighted main-output losses, including mask CE/Dice for segmentation.
// TrainingRun.configuration selects the convention.
// Auxiliary and DN are separate weighted groups, excluded from main components.
// Dense correspondence is an explicitly overlapping diagnostic breakdown.
// Total alone represents the complete optimized objective; raw main components
// require their criterion coefficients before any comparison with weighted groups.
// Device counters are a separate reflected base populated only by telemetry.
// The training tensor packet projects direct members, so monitoring adds no
// per-batch CUDA scalars, kernels, collectives, or readback bytes.
struct TrainingScalars final : mmltk::frameworks::gpu::CudaDeviceTelemetry {
 bool operator==(const TrainingScalars&) const = default;
 std::optional<double> total;
 std::optional<double> classification;
 std::optional<double> l1;
 std::optional<double> giou;
 std::optional<double> mask_ce;
 std::optional<double> mask_dice;
 std::optional<double> keypoint_l1;
 std::optional<double> keypoint_findable;
 std::optional<double> keypoint_visible;
 std::optional<double> keypoint_nll;
 std::optional<double> auxiliary_weighted;
 std::optional<double> denoising_weighted;
 std::optional<double> correspondence_weighted;
 std::optional<double> class_error;
 std::optional<double> cardinality_error;
 std::optional<double> learning_rate;
 std::optional<double> learning_rate_min;
 std::optional<double> learning_rate_max;
 std::optional<double> images_per_second;
};
MMLTK_REFLECT_FIELDS(TrainingScalars)
// Native epoch admission quantities: support counts original image/class pairs;
// exposure counts scheduled image/class pairs, independently of unused tails.
struct TrainingDistributionFacts final {
 std::uint64_t model_id = 0;
 std::uint64_t epoch = 0;
 std::uint64_t unique_images = 0;
 std::uint64_t scheduled_draws = 0;
 std::uint64_t unique_class_support = 0;
 std::uint64_t repeated_class_exposure = 0;
 std::uint64_t missing_classes = 0;
 std::uint64_t unused_tail = 0;
 bool operator==(const TrainingDistributionFacts&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingDistributionFacts)
struct TrainingMetricProgress final {
 bool operator==(const TrainingMetricProgress&) const = default;
 TrainingPhase phase = TrainingPhase::Starting;
 std::optional<EvaluationPurpose> evaluation_purpose;
 TrainingRecordScope scope = TrainingRecordScope::Model;
 MMLTK_MAX_BYTES(64) std::string session_id;
 std::uint64_t model_id = 0;
 std::uint64_t round = 0;
 std::uint64_t merge = 0;
 std::optional<TrainingMergeBoundary> merge_boundary;
 std::optional<TrainingArtifact> artifact;
 std::optional<TrainingFailure> failure;
 std::optional<TrainingDistributionFacts> distribution;
 int epoch = 0;
 int total_epochs = 1;
 // Live Train/Validate counts and timing describe the active pass. Epoch and
 // terminal records retain the completed training pass for saved history.
 std::int64_t completed_batches = 0;
 std::int64_t total_batches = 0;
 std::uint64_t completed_images = 0;
 std::uint64_t total_images = 0;
 std::int64_t completed_waves = 0;
 std::int64_t optimizer_steps = 0;
 std::int64_t global_optimizer_step = 0;
 std::int64_t steps_per_epoch = 0;
 int train_lanes = 1;
 bool rank_local = true;
 double train_loss = 0.0;
 double class_loss = 0.0;
 double box_loss = 0.0;
 double step_loss = 0.0;
 double step_class_loss = 0.0;
 double step_box_loss = 0.0;
 double batches_per_second = 0.0;
 double images_per_second = 0.0;
 double elapsed_seconds = 0.0;
 TrainingScalars scalars{};
 std::optional<double> epoch_global_loss;
 std::optional<double> val_loss;
 std::optional<EvalSummary> val;
 std::optional<EvalSummary> test;
 MMLTK_MAX_PATH_BYTES std::filesystem::path checkpoint_path;
 MMLTK_MAX_PATH_BYTES std::filesystem::path full_checkpoint_path;
};
MMLTK_REFLECT_FIELDS(TrainingMetricProgress)
struct TrainingRecord final {
 bool operator==(const TrainingRecord&) const = default;
 std::uint32_t format_version = kTrainingRunFormat;
 MMLTK_MAX_BYTES(64) std::string run_id;
 MMLTK_MAX_BYTES(64) std::string attempt_id;
 std::uint64_t sequence = 0;
 std::uint64_t dropped_before = 0;
 TrainingRecordRole role = TrainingRecordRole::Live;
 EvaluatedWeights evaluated_weights = EvaluatedWeights::Ordinary;
 TrainingMetricProgress progress{};
 std::optional<TrainRequest> attempt_configuration;
};
MMLTK_REFLECT_FIELDS(TrainingRecord)
struct TrainingDatasetLimits final {
 bool operator==(const TrainingDatasetLimits&) const = default;
 std::uint32_t train_max_instances = 0;
 std::uint32_t val_max_instances = 0;
 std::optional<std::uint32_t> test_max_instances;
 std::uint32_t largest_max_instances = 0;
 std::size_t resolved_num_queries = 0;
 std::size_t required_num_queries = 0;
 std::size_t automatic_num_queries_cap = 0;
 MMLTK_MAX_BYTES(64) std::string query_source;
 bool requested_override = false;
 bool automatic = false;
};
MMLTK_REFLECT_FIELDS(TrainingDatasetLimits)
struct TrainingExecutionFacts final : TrainingBatchGrant {
 bool operator==(const TrainingExecutionFacts&) const = default;
 ExecutionFacts training;
 ExecutionFacts validation;
 TrainingDatasetLimits dataset_limits;
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<TrainingWorker> worker_plan;
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> rank_batches;
 MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> card_batches;
 std::uint64_t active_batch_norm = 0;
 TrainingNormalization normalization = TrainingNormalization::Global;
};
MMLTK_REFLECT_FIELDS(TrainingExecutionFacts)
// Stable selectable identities are native policy; UI selection is presentation state.
inline constexpr std::size_t kTrainingSourceCapacity = kMaximumTrainingModels + 1U;
struct TrainingMetricSource final {
 TrainingRecordScope scope = TrainingRecordScope::Model;
 std::uint64_t model_id = 0;
 EvaluatedWeights weights = EvaluatedWeights::Ordinary;
 bool operator==(const TrainingMetricSource&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingMetricSource)
using TrainingMetricSourceRelation = frameworks::reflection::StaticMemberRelation<TrainingRecord, TrainingMetricSource, frameworks::reflection::field_declarations<TrainingMetricSource>().size(),
 frameworks::reflection::MemberRelationEntry<frameworks::reflection::member_path<&TrainingRecord::progress, &TrainingMetricProgress::scope>, &TrainingMetricSource::scope>,
 frameworks::reflection::MemberRelationEntry<frameworks::reflection::member_path<&TrainingRecord::progress, &TrainingMetricProgress::model_id>, &TrainingMetricSource::model_id>,
 frameworks::reflection::MemberRelationEntry<&TrainingRecord::evaluated_weights, &TrainingMetricSource::weights>>;
static_assert(TrainingMetricSourceRelation::valid());
struct TrainingSourceCatalog final {
 std::optional<TrainingMetricSource> default_source;
 MMLTK_MAX_ITEMS(kTrainingSourceCapacity) std::vector<TrainingMetricSource> available;
 bool operator==(const TrainingSourceCatalog&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingSourceCatalog)
enum class TrainingDeploymentStatus : std::uint8_t { Pending, Deployed, Failed, Cancelled };
MMLTK_REFLECT_ENUM(TrainingDeploymentStatus)
struct TrainingDeployment final {
 TrainingDeploymentStatus status = TrainingDeploymentStatus::Pending;
 DeploymentPrecision precision = DeploymentPrecision::Float16;
 std::optional<DeploymentArtifactFact> artifact{};
 MMLTK_MAX_PATH_BYTES std::filesystem::path onnx_path{};
 MMLTK_MAX_PATH_BYTES std::filesystem::path engine_path{};
 MMLTK_MAX_BYTES(1024U) std::string detail {};
 bool operator==(const TrainingDeployment&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingDeployment)
struct TrainingSources final {
 TrainingSourceCatalog catalog;
 // Exact original scheduled records; no configurations, failure payloads, or test products.
 MMLTK_MAX_ITEMS(kTrainingSourceCapacity) std::vector<TrainingRecord> observations;
 MMLTK_MAX_ITEMS(kMaximumTrainingModels + 1U) std::vector<TrainingFailure> failures;
 MMLTK_MAX_ITEMS(kMaximumTrainingModels) std::vector<TrainingDistributionFacts> distributions;
 std::optional<TrainingSelection> selected;
 std::optional<TrainingExecutionFacts> execution;
 std::optional<TrainingDeployment> deployment;
 bool operator==(const TrainingSources&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingSources)
[[nodiscard]] TrainingSourceCatalog training_source_catalog(const TrainRequest&);
[[nodiscard]] TrainingMetricSource training_metric_source(const TrainingRecord&) noexcept;
void retain_training_source(TrainingSources&, const TrainingRecord&);
void validate_training_sources(const TrainingSources&, const TrainingRecord&);
struct TrainingRun final {
 std::uint32_t format_version = kTrainingRunFormat;
 MMLTK_MAX_BYTES(64) std::string run_id;
 MMLTK_MAX_BYTES(64) std::string attempt_id;
 MMLTK_MAX_BYTES(64) std::string checkpoint_attempt_id;
 MMLTK_MAX_BYTES(64) std::string source_checkpoint_attempt_id;
 TrainRequest configuration{};
 TrainingSourceCatalog sources;
 TrainingExecutionFacts execution;
 MMLTK_MAX_PATH_BYTES std::string original_weights;
 std::optional<EncoderPretrainingProvenance> encoder_pretraining;
 MMLTK_MAX_PATH_BYTES std::filesystem::path original_class_descriptor;
 EvaluatedWeights evaluated_weights = EvaluatedWeights::Ordinary;
 ModelClassLayout class_layout{};
 int resume_epoch = -1;
 std::uint64_t resume_optimizer_step = 0;
};
MMLTK_REFLECT_FIELDS(TrainingRun)
[[nodiscard]] TrainingRun decode_training_run_json(std::string_view);
[[nodiscard]] TrainingRecord decode_training_record_json(std::string_view);
struct TrainingOpenedRun final {
 std::uint64_t generation = 0;
 MMLTK_MAX_PATH_BYTES std::filesystem::path directory;
 std::optional<TrainingRun> run;
 std::optional<TrainingSelection> selected;
 MMLTK_MAX_PATH_BYTES std::optional<std::filesystem::path> checkpoint_path;
 std::optional<TrainingDeployment> deployment{};
};
MMLTK_REFLECT_FIELDS(TrainingOpenedRun)
struct TrainingPersistence final {
 bool operator==(const TrainingPersistence&) const = default;
 bool degraded = false;
 std::uint64_t dropped_records = 0;
 MMLTK_MAX_BYTES(1024) std::string error;
};
MMLTK_REFLECT_FIELDS(TrainingPersistence)
struct TrainingCheckpoint final {
 bool operator==(const TrainingCheckpoint&) const = default;
 MMLTK_MAX_PATH_BYTES std::filesystem::path path;
 MMLTK_MAX_BYTES(64) std::string attempt_id;
 MMLTK_MAX_BYTES(64) std::string session_id;
 MMLTK_MAX_PATH_BYTES std::string original_weights;
 std::optional<EncoderPretrainingProvenance> encoder_pretraining;
 MMLTK_MAX_PATH_BYTES std::filesystem::path original_class_descriptor;
 bool resumable = false;
 MMLTK_MAX_BYTES(1024) std::string resume_error;
 int epoch = -1;
 std::optional<TrainRequest> configuration;
 std::optional<ModelClassLayout> class_layout;
 EvaluatedWeights evaluated_weights = EvaluatedWeights::Ordinary;
};
MMLTK_REFLECT_FIELDS(TrainingCheckpoint)
struct TrainingCheckpointCapability final {
 std::optional<EncoderPretrainingProvenance> encoder_pretraining;
 bool operator==(const TrainingCheckpointCapability&) const = default;
 MMLTK_MAX_PATH_BYTES std::filesystem::path path;
 bool resumable = false;
 MMLTK_MAX_BYTES(1024) std::string resume_error;
};
MMLTK_REFLECT_FIELDS(TrainingCheckpointCapability)
enum class TrainingInspectionStatus : std::uint8_t { Idle, Running, Ready, Failed, Cancelled };
MMLTK_REFLECT_ENUM(TrainingInspectionStatus)
struct TrainingCheckpointInspection final {
 bool operator==(const TrainingCheckpointInspection&) const = default;
 std::uint64_t generation = 0;
 MMLTK_MAX_PATH_BYTES std::filesystem::path path;
 TrainingInspectionStatus status = TrainingInspectionStatus::Idle;
 std::optional<TrainingCheckpointCapability> checkpoint;
 MMLTK_MAX_BYTES(1024) std::string error;
};
MMLTK_REFLECT_FIELDS(TrainingCheckpointInspection)
struct TrainingDirectoryQuery final {
 MMLTK_MAX_PATH_BYTES std::filesystem::path directory;
};
MMLTK_REFLECT_FIELDS(TrainingDirectoryQuery)
struct TrainingCheckpointQuery final {
 MMLTK_MAX_PATH_BYTES std::filesystem::path path;
};
MMLTK_REFLECT_FIELDS(TrainingCheckpointQuery)
struct TrainingHistoryQuery final {
 std::uint64_t generation = 0;
 std::uint64_t cursor = 0;
 MMLTK_MINIMUM(std::uint32_t, 1) MMLTK_MAXIMUM(std::uint32_t, kTrainingHistoryPageSize) std::uint32_t count = kTrainingHistoryPageSize;
};
MMLTK_REFLECT_FIELDS(TrainingHistoryQuery)
struct TrainingHistoryPage final {
 std::uint64_t generation = 0;
 std::uint64_t next_cursor = 0;
 bool more = false;
 MMLTK_MAX_ITEMS(kTrainingHistoryPageSize) std::vector<TrainingRecord> records;
};
MMLTK_REFLECT_FIELDS(TrainingHistoryPage)
struct TrainingFinalFacts final {
 std::uint64_t history_size = 0;
 std::optional<TrainingSelection> selected{};
};
MMLTK_REFLECT_FIELDS(TrainingFinalFacts)
// One bounded canonical projection is written and decoded by the producer and
// local/remote process readers. No fixed checkpoint filenames are inferred.
struct TrainingProgressDocument final {
 std::uint32_t format_version = kTrainingRunFormat;
 TrainingRecord record;
 TrainingSources sources;
 TrainingPersistence persistence;
 std::optional<TrainingFinalFacts> final;
};
MMLTK_REFLECT_FIELDS(TrainingProgressDocument)
// Empty, non-object or syntactically incomplete files allow the process reader
// to try its other persisted document. Invalid records and exceeded bounds fail.
[[nodiscard]] std::optional<TrainingProgressDocument> decode_training_progress_document_json(std::string_view);
void validate_training_progress_document(const TrainingProgressDocument&, const TrainingSourceCatalog&, std::optional<DeploymentPrecision> requested_precision);
}  // namespace mmltk::backend::models::rfdetr
