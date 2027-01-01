#pragma once
#include "deployment.h"
#include "encoder_pretraining.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/gpu/cuda/device_telemetry.h"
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
/// Current schema revision shared by training runs, records and progress documents.
inline constexpr std::uint32_t kTrainingRunFormat = 3;
/// Read at most 32 history records per request.
inline constexpr std::size_t kTrainingHistoryPageSize = 32;
/// Bound a serialized training record to 512 KiB.
inline constexpr std::size_t kTrainingRecordBytes = 512U * 1024U;
/// Allow up to 12 MiB for progress JSON including character escaping.
inline constexpr std::size_t kTrainingProgressDocumentBytes = 12U * 1024U * 1024U;
/// Limit compact progress values and reusable wire storage to four MiB.
inline constexpr std::size_t kTrainingProgressWireBytes = 4U * 1024U * 1024U;
/// Maximum serialized training manifest size of four MiB.
inline constexpr std::size_t kTrainingManifestBytes = 4U * 1024U * 1024U;
/// Standalone marker indicating the producer could not persist training state.
inline constexpr std::string_view kTrainingPersistenceFailureLine =
    "\nMMLTK_TRAIN_PERSISTENCE_FAILED_V1\n";
/// Identifies the current phase or terminal state of training.
enum class TrainingPhase : std::uint8_t {
  /// Prepare the runtime before processing training images.
  Starting,
  /// Accumulate gradients and apply optimizer updates.
  Train,
  /// Measure a model or selected output on evaluation data.
  Validate,
  /// Publish completed epoch measurements and their associated artifacts.
  EpochComplete,
  /// Finish the requested training run successfully.
  Completed,
  /// Stop training because an operation failed.
  Error,
  /// Terminate the run in response to cancellation.
  Cancelled,
  /// Combine model parameters at a scheduled averaging boundary.
  Merge
};
/// Explains why the current evaluation pass is running.
enum class EvaluationPurpose : std::uint8_t {
  /// Measure a cataloged source during scheduled validation.
  ScheduledValidation,
  /// Score combined model weights during output selection.
  SelectionValidation,
  /// Evaluate the selected artifact on held-out test data.
  FinalTest
};
MMLTK_REFLECT_ENUM(EvaluationPurpose)
/// Distinguishes transient progress from milestones and the final record.
enum class TrainingRecordRole : std::uint8_t {
  /// Report the current pass between durable milestones.
  Live,
  /// Mark a transition in the running operation.
  Boundary,
  /// Preserve the measurements associated with an epoch result.
  Epoch,
  /// Record the outcome closing this training attempt.
  Terminal
};
/// Reports initialization work preceding the first training pass.
enum class TrainingPreparationStage : std::uint8_t {
  /// Initialize execution resources for training.
  Runtime,
  /// Prepare worker coordination across ranks.
  Distributed,
  /// Open and inspect the configured data splits.
  Dataset,
  /// Construct the RF-DETR network and its parameters.
  Model,
  /// Initialize optimizer resources for trainable parameters.
  Optimizers,
  /// Inspect or restore training continuation state.
  Checkpoint,
  /// Install model parameters from the chosen source.
  Weights,
  /// Bring participating workers to a common starting state.
  Synchronization,
  /// Prepare the training sample schedule.
  Sampling
};
MMLTK_REFLECT_ENUM(TrainingPreparationStage)
/// Filename used to report the current preparation stage.
inline constexpr std::string_view kTrainingPreparationFile = "preparation.json";

/// Describes which startup task is occupying the training process.
struct TrainingPreparationProgress final {
  /// Current preparation activity, initially runtime initialization.
  TrainingPreparationStage stage = TrainingPreparationStage::Runtime;
  /// Compare preparation snapshots by their active stage.
  bool operator==(const TrainingPreparationProgress&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingPreparationProgress)
MMLTK_REFLECT_ENUM(TrainingPhase)
MMLTK_REFLECT_ENUM(TrainingRecordRole)

/// Reports optional training measurements with device telemetry sampled separately from the loss
/// packet. Hungarian main losses are raw. Match-Free main losses are weighted and include
/// segmentation mask losses when applicable. Auxiliary and denoising groups carry separate weights.
/// Dense correspondence overlaps those measurements. Only the total represents the complete
/// optimized objective. Apply criterion weights before comparing raw components to weighted groups.
struct TrainingScalars final : mmltk::frameworks::gpu::CudaDeviceTelemetry {
  /// Compare reported measurements and inherited GPU counters, including missing values.
  bool operator==(const TrainingScalars&) const = default;
  /// Complete optimized objective including all weighted loss groups.
  std::optional<double> total;
  /// Main classification loss, raw under Hungarian matching and weighted under match-free
  /// assignment.
  std::optional<double> classification;
  /// Main absolute box error with the configured assignment’s weighting convention.
  std::optional<double> l1;
  /// Main generalized box overlap loss before auxiliary contributions.
  std::optional<double> giou;
  /// Main mask cross-entropy, already weighted in match-free training.
  std::optional<double> mask_ce;
  /// Main segmentation Dice loss excluding auxiliary and denoising terms.
  std::optional<double> mask_dice;
  /// Main pose coordinate loss when keypoint training is active.
  std::optional<double> keypoint_l1;
  /// Joint localization availability loss reported by the pose criterion.
  std::optional<double> keypoint_findable;
  /// Visibility component of the primary keypoint objective.
  std::optional<double> keypoint_visible;
  /// Keypoint likelihood loss reported for the main prediction.
  std::optional<double> keypoint_nll;
  /// Weighted sum of losses from auxiliary predictions.
  std::optional<double> auxiliary_weighted;
  /// Separate weighted contribution from denoising queries.
  std::optional<double> denoising_weighted;
  /// Overlapping diagnostic contribution from dense correspondence, already included in the
  /// objective.
  std::optional<double> correspondence_weighted;
  /// Classification error reported for matched predictions.
  std::optional<double> class_error;
  /// Error in predicted object counts.
  std::optional<double> cardinality_error;
  /// Current optimizer learning rate reported for this observation.
  std::optional<double> learning_rate;
  /// Lowest reported learning rate across parameter groups.
  std::optional<double> learning_rate_min;
  /// Highest reported learning rate across parameter groups.
  std::optional<double> learning_rate_max;
  /// Average training throughput for the epoch in images per second.
  std::optional<double> images_per_second;
};
MMLTK_REFLECT_FIELDS(TrainingScalars)

/// Tracks support and scheduled exposure for one model’s training epoch.
struct TrainingDistributionFacts final {
  /// Logical model whose sampler produced these counts.
  std::uint64_t model_id = 0;
  /// Zero-based epoch covered by this sampling plan.
  std::uint64_t epoch = 0;
  /// Distinct source images represented by the schedule.
  std::uint64_t unique_images = 0;
  /// Total image draws including repeats and any unused tail.
  std::uint64_t scheduled_draws = 0;
  /// Original image and class pairs before repeat sampling.
  std::uint64_t unique_class_support = 0;
  /// Scheduled image and class pairs counting repeated draws.
  std::uint64_t repeated_class_exposure = 0;
  /// Number of classes absent from the reported distribution.
  std::uint64_t missing_classes = 0;
  /// Trailing draws left unconsumed by batch scheduling.
  std::uint64_t unused_tail = 0;
  /// Compare sampling identity, exposure counts and unused work.
  bool operator==(const TrainingDistributionFacts&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingDistributionFacts)

/// Reports active pass progress, retaining completed training measurements at epoch and terminal
/// boundaries.
struct TrainingMetricProgress final {
  /// Compare progress including model identity, observations and checkpoint paths.
  bool operator==(const TrainingMetricProgress&) const = default;
  /// Current stage governing the interpretation of counters.
  TrainingPhase phase = TrainingPhase::Starting;
  /// Reason for an active validation or test pass when applicable.
  std::optional<EvaluationPurpose> evaluation_purpose;
  /// Model, session or selected output represented by this observation.
  TrainingRecordScope scope = TrainingRecordScope::Model;
  /// Session identifier tying measurements to their training artifacts.
  MMLTK_MAX_BYTES(64) std::string session_id;
  /// Logical model identity within the current session.
  std::uint64_t model_id = 0;
  /// Training round associated with this progress update.
  std::uint64_t round = 0;
  /// Merge count associated with the current round.
  std::uint64_t merge = 0;
  /// Averaging boundary recorded when a merge occurs.
  std::optional<TrainingMergeBoundary> merge_boundary;
  /// Checkpoint evidence associated with these measurements.
  std::optional<TrainingArtifact> artifact;
  /// Structured failure when work terminates unsuccessfully.
  std::optional<TrainingFailure> failure;
  /// Optional sampling counts for this model and epoch.
  std::optional<TrainingDistributionFacts> distribution;
  /// Zero-based training epoch associated with this pass.
  int epoch = 0;
  /// Configured training duration in epochs.
  int total_epochs = 1;
  /// Batches processed in the reported pass. Live records describe the active pass. Epoch and
  /// terminal records retain the completed training pass.
  std::int64_t completed_batches = 0;
  /// Expected batches in this pass when known.
  std::int64_t total_batches = 0;
  /// Images processed in the active or retained pass.
  std::uint64_t completed_images = 0;
  /// Expected image count, zero while unavailable.
  std::uint64_t total_images = 0;
  /// Completed groups of concurrently scheduled work.
  std::int64_t completed_waves = 0;
  /// Optimizer attempts consumed this epoch, including skipped updates.
  std::int64_t optimizer_steps = 0;
  /// Cumulative optimizer attempts consumed across epochs.
  std::int64_t global_optimizer_step = 0;
  /// Scheduled optimizer attempts for this epoch.
  std::int64_t steps_per_epoch = 0;
  /// Admitted parallel training capacity for this model.
  int train_lanes = 1;
  /// Measurements reflect this worker’s local contribution when set.
  bool rank_local = true;
  /// Mean training objective over the reported contributions.
  double train_loss = 0.0;
  /// Mean classification loss over the reported training contributions.
  double class_loss = 0.0;
  /// Mean box regression loss over the reported training contributions.
  double box_loss = 0.0;
  /// Objective averaged over the reported optimizer attempt.
  double step_loss = 0.0;
  /// Classification component averaged across that attempt’s contributions.
  double step_class_loss = 0.0;
  /// Box loss averaged over the same optimizer attempt.
  double step_box_loss = 0.0;
  /// Processing rate for the reported pass in batches per second.
  double batches_per_second = 0.0;
  /// Observed pass throughput in images per second.
  double images_per_second = 0.0;
  /// Elapsed time for the reported measurements in seconds.
  double elapsed_seconds = 0.0;
  /// Optional optimizer, loss and telemetry readings for this sample.
  TrainingScalars scalars{};
  /// Epoch loss aggregated across ranks when available.
  std::optional<double> epoch_global_loss;
  /// Reported validation loss if measured.
  std::optional<double> val_loss;
  /// Validation summary associated with the evaluated weights.
  std::optional<EvalSummary> val;
  /// Held-out test summary for the selected output.
  std::optional<EvalSummary> test;
  /// Reported location of saved model weights.
  MMLTK_MAX_PATH_BYTES std::filesystem::path checkpoint_path;
  /// Checkpoint path containing full training continuation state.
  MMLTK_MAX_PATH_BYTES std::filesystem::path full_checkpoint_path;
};
MMLTK_REFLECT_FIELDS(TrainingMetricProgress)

/// Persists one ordered progress observation within a training attempt.
struct TrainingRecord final {
  /// Compare record identity, progress, weight choice and optional request.
  bool operator==(const TrainingRecord&) const = default;
  /// Record format used to decode this history entry.
  std::uint32_t format_version = kTrainingRunFormat;
  /// Stable run identifier shared across continuation attempts.
  MMLTK_MAX_BYTES(64) std::string run_id;
  /// Identity of the attempt owning this sequence number.
  MMLTK_MAX_BYTES(64) std::string attempt_id;
  /// Record position within the attempt, restarting on a new attempt.
  std::uint64_t sequence = 0;
  /// Cumulative number of records lost before this entry.
  std::uint64_t dropped_before = 0;
  /// Persistence role determining how consumers retain the observation.
  TrainingRecordRole role = TrainingRecordRole::Live;
  /// Weight variant identifying the model behind the reported evaluation.
  EvaluatedWeights evaluated_weights = EvaluatedWeights::Ordinary;
  /// Owned progress and optional measurement payload.
  TrainingMetricProgress progress{};
  /// Request settings captured for an attempt when included in this record.
  std::optional<TrainRequest> attempt_configuration;
};
MMLTK_REFLECT_FIELDS(TrainingRecord)

/// Explains dataset-driven admission of the model’s query count.
struct TrainingDatasetLimits final {
  /// Compare split maxima, query resolution and override decisions.
  bool operator==(const TrainingDatasetLimits&) const = default;
  /// Largest number of annotated instances in a training image.
  std::uint32_t train_max_instances = 0;
  /// Largest number of instances in a validation image.
  std::uint32_t val_max_instances = 0;
  /// Peak instance count for the optional test split.
  std::optional<std::uint32_t> test_max_instances;
  /// Maximum per-image instance count across participating splits.
  std::uint32_t largest_max_instances = 0;
  /// Object queries selected for the admitted model.
  std::size_t resolved_num_queries = 0;
  /// Query requirement derived from dataset capacity.
  std::size_t required_num_queries = 0;
  /// Upper bound inherited from the model for automatic query sizing.
  std::size_t automatic_num_queries_cap = 0;
  /// Description of the evidence used to select the query limit.
  MMLTK_MAX_BYTES(64) std::string query_source;
  /// Whether a manual query override was requested.
  bool requested_override = false;
  /// Whether the query count was chosen automatically.
  bool automatic = false;
};
MMLTK_REFLECT_FIELDS(TrainingDatasetLimits)

/// Combines admitted training and evaluation plans with measured memory and worker limits.
struct TrainingExecutionFacts final : TrainingBatchGrant {
  /// Compare grant, execution, placement and normalization facts together.
  bool operator==(const TrainingExecutionFacts&) const = default;
  /// Planned and admitted capacity for optimizer work.
  ExecutionFacts training;
  /// Capacity for validation performed during training.
  ExecutionFacts validation;
  /// Split maxima and query counts used for admission.
  TrainingDatasetLimits dataset_limits;
  /// Worker placement in global rank order.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<TrainingWorker> worker_plan;
  /// Images assigned to each rank per global microbatch.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> rank_batches;
  /// Images per selected card after combining local ranks.
  MMLTK_MAX_ITEMS(kMaximumTrainingDevices) std::vector<int> card_batches;
  /// Number of active batch normalization entries in the model.
  std::uint64_t active_batch_norm = 0;
  /// Policy governing normalization statistics across workers.
  TrainingNormalization normalization = TrainingNormalization::Global;
};
MMLTK_REFLECT_FIELDS(TrainingExecutionFacts)
/// Reserve one source per logical model plus a synchronized session source. Native policy
/// determines available sources while the UI owns selection.
inline constexpr std::size_t kTrainingSourceCapacity = kMaximumTrainingModels + 1U;

/// Uniquely identifies a selectable stream of training metrics.
struct TrainingMetricSource final {
  /// Aggregation level separating model and synchronized observations.
  TrainingRecordScope scope = TrainingRecordScope::Model;
  /// Model identifier within the source scope.
  std::uint64_t model_id = 0;
  /// Ordinary, averaged or combined weights behind the measurement.
  EvaluatedWeights weights = EvaluatedWeights::Ordinary;
  /// Compare the full stream identity across scope, model and weights.
  bool operator==(const TrainingMetricSource&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingMetricSource)
/// Projects the authoritative record fields into a metric stream key.
using TrainingMetricSourceRelation = frameworks::reflection::StaticMemberRelation<
    TrainingRecord, TrainingMetricSource,
    frameworks::reflection::field_declarations<TrainingMetricSource>().size(),
    frameworks::reflection::MemberRelationEntry<
        frameworks::reflection::member_path<&TrainingRecord::progress,
                                            &TrainingMetricProgress::scope>,
        &TrainingMetricSource::scope>,
    frameworks::reflection::MemberRelationEntry<
        frameworks::reflection::member_path<&TrainingRecord::progress,
                                            &TrainingMetricProgress::model_id>,
        &TrainingMetricSource::model_id>,
    frameworks::reflection::MemberRelationEntry<&TrainingRecord::evaluated_weights,
                                                &TrainingMetricSource::weights>>;
static_assert(TrainingMetricSourceRelation::valid());

/// Lists the native metric streams available for a training request.
struct TrainingSourceCatalog final {
  /// Preferred stream, absent for an empty catalog.
  std::optional<TrainingMetricSource> default_source;
  /// Selectable source identities in producer order.
  MMLTK_MAX_ITEMS(kTrainingSourceCapacity) std::vector<TrainingMetricSource> available;
  /// Compare ordered source membership and its preferred selection.
  bool operator==(const TrainingSourceCatalog&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingSourceCatalog)
/// Tracks deployment of the final selected training artifact.
enum class TrainingDeploymentStatus : std::uint8_t {
  /// Deployment has yet to produce a terminal result.
  Pending,
  /// The selected output has an engine and build provenance.
  Deployed,
  /// Deployment ended with an error after training.
  Failed,
  /// Deployment stopped on a cancellation request.
  Cancelled
};
MMLTK_REFLECT_ENUM(TrainingDeploymentStatus)

/// Describes deployment status separately from successful model training.
struct TrainingDeployment final {
  /// Current outcome of the post-training conversion.
  TrainingDeploymentStatus status = TrainingDeploymentStatus::Pending;
  /// Requested precision for the selected output’s deployment.
  DeploymentPrecision precision = DeploymentPrecision::Float16;
  /// Build evidence matching the requested precision and emitted ONNX graph.
  std::optional<DeploymentArtifactFact> artifact{};
  /// Generated ONNX location required before reporting an engine.
  MMLTK_MAX_PATH_BYTES std::filesystem::path onnx_path{};
  /// Engine location required for a successful deployment.
  MMLTK_MAX_PATH_BYTES std::filesystem::path engine_path{};
  /// Producer-supplied explanation of deployment progress or failure.
  MMLTK_MAX_BYTES(1024U) std::string detail {};
  /// Compare deployment state, precision, provenance, paths and details.
  bool operator==(const TrainingDeployment&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingDeployment)

/// Retains bounded per-source evidence alongside the latest training record.
struct TrainingSources final {
  /// Authoritative stream choices for the current run.
  TrainingSourceCatalog catalog;
  /// Latest scheduled epoch evaluations with artifact evidence for each retained source. Exclude
  /// configuration, failures and test results.
  MMLTK_MAX_ITEMS(kTrainingSourceCapacity) std::vector<TrainingRecord> observations;
  /// First failure recorded per model or session.
  MMLTK_MAX_ITEMS(kMaximumTrainingModels + 1U) std::vector<TrainingFailure> failures;
  /// Most recently reported draw distribution for each model.
  MMLTK_MAX_ITEMS(kMaximumTrainingModels) std::vector<TrainingDistributionFacts> distributions;
  /// Chosen final artifact and its validation evidence.
  std::optional<TrainingSelection> selected;
  /// Runtime placement and capacity when training admission has completed.
  std::optional<TrainingExecutionFacts> execution;
  /// Optional conversion outcome for a successfully selected artifact.
  std::optional<TrainingDeployment> deployment;
  /// Compare retained observations, failures, selections and execution results.
  bool operator==(const TrainingSources&) const = default;
};
MMLTK_REFLECT_FIELDS(TrainingSources)
/// Build model sources for the requested weights, adding a synchronized stream for periodic
/// averaging.
[[nodiscard]] TrainingSourceCatalog training_source_catalog(const TrainRequest&);
/// Extract scope, model and weight identity without copying the progress payload.
[[nodiscard]] TrainingMetricSource training_metric_source(const TrainingRecord&) noexcept;
/// Retain newer evaluations, current distributions and first failures, rejecting inconsistent
/// replacements.
void retain_training_source(TrainingSources&, const TrainingRecord&);
/// Reject duplicate, stale or incompatible evidence relative to the current run record.
void validate_training_sources(const TrainingSources&, const TrainingRecord&);

/// Persists run identity, attempt lineage and the exact admitted training configuration.
struct TrainingRun final {
  /// Schema revision carried by the saved run manifest.
  std::uint32_t format_version = kTrainingRunFormat;
  /// Run identity retained when training resumes.
  MMLTK_MAX_BYTES(64) std::string run_id;
  /// Attempt represented by the current manifest.
  MMLTK_MAX_BYTES(64) std::string attempt_id;
  /// Attempt associated with the latest published checkpoint.
  MMLTK_MAX_BYTES(64) std::string checkpoint_attempt_id;
  /// Prior checkpoint attempt from which this attempt started.
  MMLTK_MAX_BYTES(64) std::string source_checkpoint_attempt_id;
  /// Training request stored with the admitted run.
  TrainRequest configuration{};
  /// Metric streams published for this run’s lane configuration.
  TrainingSourceCatalog sources;
  /// Admitted resource, batch and query facts preserved for inspection.
  TrainingExecutionFacts execution;
  /// Original weights identifier retained across continuation.
  MMLTK_MAX_PATH_BYTES std::string original_weights;
  /// Recorded encoder source when initialization used a pretrained backbone.
  std::optional<EncoderPretrainingProvenance> encoder_pretraining;
  /// Path to the original classifier metadata when supplied.
  MMLTK_MAX_PATH_BYTES std::filesystem::path original_class_descriptor;
  /// Weight variant used for this run’s evaluations.
  EvaluatedWeights evaluated_weights = EvaluatedWeights::Ordinary;
  /// Persisted mapping between classifier slots and training labels.
  ModelClassLayout class_layout{};
  /// Resume epoch index, negative one when starting without an epoch.
  int resume_epoch = -1;
  /// Cumulative optimizer step restored at continuation.
  std::uint64_t resume_optimizer_step = 0;
};
MMLTK_REFLECT_FIELDS(TrainingRun)
/// Decode a bounded session manifest, complete request defaults and reject invalid session data.
[[nodiscard]] TrainingSessionManifest decode_training_session_json(std::string_view text);
/// Read a bounded run manifest and reject malformed encoder provenance.
[[nodiscard]] TrainingRun decode_training_run_json(std::string_view);
/// Decode one bounded history record after completing any embedded attempt request.
[[nodiscard]] TrainingRecord decode_training_record_json(std::string_view);

/// Reports the contents associated with an opened training output directory.
struct TrainingOpenedRun final {
  /// Opening generation required for subsequent history queries.
  std::uint64_t generation = 0;
  /// Output directory whose metadata was inspected.
  MMLTK_MAX_PATH_BYTES std::filesystem::path directory;
  /// Decoded run manifest when one is available.
  std::optional<TrainingRun> run;
  /// Final artifact choice discovered in the opened output.
  std::optional<TrainingSelection> selected;
  /// Reported checkpoint available for inspection or continuation.
  MMLTK_MAX_PATH_BYTES std::optional<std::filesystem::path> checkpoint_path;
  /// Persisted deployment result associated with this output.
  std::optional<TrainingDeployment> deployment{};
};
MMLTK_REFLECT_FIELDS(TrainingOpenedRun)

/// Reports measurement persistence problems independently of training outcomes.
struct TrainingPersistence final {
  /// Compare degradation state, lost observations and reported error.
  bool operator==(const TrainingPersistence&) const = default;
  /// Full persistence guarantees are no longer available.
  bool degraded = false;
  /// Count of records that could not be retained.
  std::uint64_t dropped_records = 0;
  /// Persistence error description limited to 1,024 bytes.
  MMLTK_MAX_BYTES(1024) std::string error;
};
MMLTK_REFLECT_FIELDS(TrainingPersistence)

/// Reports which startup modes an inspected checkpoint supports.
struct TrainingCheckpointCapability {
  /// Pretraining evidence retained with the inspected encoder.
  std::optional<EncoderPretrainingProvenance> encoder_pretraining;
  /// Compare supported uses, path, provenance and resume diagnostics.
  bool operator==(const TrainingCheckpointCapability&) const = default;
  /// File or session path examined for model initialization.
  MMLTK_MAX_PATH_BYTES std::filesystem::path path;
  /// Exact training continuation is available from this input.
  bool resumable = false;
  /// The input can initialize weights for a new training run.
  bool transferable = false;
  /// Reason continuation is unavailable, limited to 1,024 bytes.
  MMLTK_MAX_BYTES(1024) std::string resume_error;
  /// Session identity associated with the inspected checkpoint.
  MMLTK_MAX_BYTES(64) std::string session_id;
};
MMLTK_REFLECT_FIELDS(TrainingCheckpointCapability)

/// Extends checkpoint capabilities with the state required for continuation.
struct TrainingCheckpoint final : TrainingCheckpointCapability {
  /// Compare checkpoint capabilities and stored training context.
  bool operator==(const TrainingCheckpoint&) const = default;
  /// Identifier of the attempt that produced these saved parameters.
  MMLTK_MAX_BYTES(64) std::string attempt_id;
  /// Weights source recorded before checkpointing.
  MMLTK_MAX_PATH_BYTES std::string original_weights;
  /// Original class mapping path preserved in continuation metadata.
  MMLTK_MAX_PATH_BYTES std::filesystem::path original_class_descriptor;
  /// Saved epoch position, negative one if unavailable.
  int epoch = -1;
  /// Training settings available for reconstructing the prior run.
  std::optional<TrainRequest> configuration;
  /// Saved classifier semantics when present in the checkpoint.
  std::optional<ModelClassLayout> class_layout;
  /// Weight choice associated with this checkpoint’s evaluation.
  EvaluatedWeights evaluated_weights = EvaluatedWeights::Ordinary;
};
MMLTK_REFLECT_FIELDS(TrainingCheckpoint)
/// Indicates progress of an asynchronous checkpoint capability check.
enum class TrainingInspectionStatus : std::uint8_t {
  /// No checkpoint inspection has been started.
  Idle,
  /// Checkpoint capabilities are being determined.
  Running,
  /// Inspection completed and its capabilities can be consumed.
  Ready,
  /// The checkpoint could not be inspected successfully.
  Failed,
  /// The inspection was stopped before completion.
  Cancelled
};
MMLTK_REFLECT_ENUM(TrainingInspectionStatus)

/// Associates an inspection result with the initiating path and generation.
struct TrainingCheckpointInspection final {
  /// Compare request identity, progress, capabilities and failure details.
  bool operator==(const TrainingCheckpointInspection&) const = default;
  /// Generation used to discard superseded inspection replies.
  std::uint64_t generation = 0;
  /// Requested checkpoint location, retained even on inspection failure.
  MMLTK_MAX_PATH_BYTES std::filesystem::path path;
  /// Lifecycle state of this particular inspection.
  TrainingInspectionStatus status = TrainingInspectionStatus::Idle;
  /// Supported checkpoint uses once inspection succeeds.
  std::optional<TrainingCheckpointCapability> checkpoint;
  /// Explanation of unsuccessful inspection when available.
  MMLTK_MAX_BYTES(1024) std::string error;
};
MMLTK_REFLECT_FIELDS(TrainingCheckpointInspection)

/// Requests inspection of a training output directory.
struct TrainingDirectoryQuery final {
  /// Directory to open for metadata and paged training history.
  MMLTK_MAX_PATH_BYTES std::filesystem::path directory;
};
MMLTK_REFLECT_FIELDS(TrainingDirectoryQuery)

/// Requests capability inspection of a potential training checkpoint.
struct TrainingCheckpointQuery final {
  /// Candidate path to check for resume and transfer support.
  MMLTK_MAX_PATH_BYTES std::filesystem::path path;
};
MMLTK_REFLECT_FIELDS(TrainingCheckpointQuery)

/// Requests a bounded page from the currently opened training history.
struct TrainingHistoryQuery final {
  /// Opening identity that must still match the selected directory.
  std::uint64_t generation = 0;
  /// Byte offset returned by the preceding page, initially zero.
  std::uint64_t cursor = 0;
  /// Requested records per page from one through 32.
  MMLTK_MINIMUM(std::uint32_t, 1)
  MMLTK_MAXIMUM(std::uint32_t, kTrainingHistoryPageSize)
  std::uint32_t count = kTrainingHistoryPageSize;
};
MMLTK_REFLECT_FIELDS(TrainingHistoryQuery)

/// Returns complete training records and a continuation position.
struct TrainingHistoryPage final {
  /// Directory generation against which this page was read.
  std::uint64_t generation = 0;
  /// Byte position immediately after the last consumed history line.
  std::uint64_t next_cursor = 0;
  /// Additional history can be requested using the returned cursor.
  bool more = false;
  /// Up to 32 decoded entries in persisted order.
  MMLTK_MAX_ITEMS(kTrainingHistoryPageSize) std::vector<TrainingRecord> records;
};
MMLTK_REFLECT_FIELDS(TrainingHistoryPage)

/// Summarizes the history and artifact choice of a completed training job.
struct TrainingFinalFacts final {
  /// Total epoch observations produced this attempt, including those evicted from in-memory
  /// history.
  std::uint64_t history_size = 0;
  /// Final selected weights when an artifact choice was published.
  std::optional<TrainingSelection> selected{};
};
MMLTK_REFLECT_FIELDS(TrainingFinalFacts)

/// Carries the bounded progress snapshot shared by local and remote process observers.
struct TrainingProgressDocument final {
  /// Progress schema revision required to agree with the embedded record.
  std::uint32_t format_version = kTrainingRunFormat;
  /// Current observation anchoring retained sources and terminal state.
  TrainingRecord record;
  /// Latest verified stream evidence and optional final output facts.
  TrainingSources sources;
  /// Record loss and persistence diagnostics from the producer.
  TrainingPersistence persistence;
  /// Completion summary restricted to a successfully finished terminal record.
  std::optional<TrainingFinalFacts> final;
};
MMLTK_REFLECT_FIELDS(TrainingProgressDocument)
/// Return no document for empty, unparsable or nonobject input, propagating schema and size
/// violations.
[[nodiscard]] std::optional<TrainingProgressDocument> decode_training_progress_document_json(
    std::string_view);
/// Reject inconsistent run, evaluation, catalog, deployment precision or final selection facts.
void validate_training_progress_document(const TrainingProgressDocument&,
                                         const TrainingSourceCatalog&,
                                         std::optional<DeploymentPrecision> requested_precision);
}  // namespace mmltk::backend::models::rfdetr
