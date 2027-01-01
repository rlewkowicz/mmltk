#pragma once
#include "precision.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "evaluation_metrics.h"
#include "execution_plan.h"
#include "model_topology.h"
#include "workflow_requests.h"

namespace mmltk::backend::models::rfdetr {

/// Schema version for the resumable session manifest.
inline constexpr std::uint32_t kTrainingSessionFormat = 1;
/// Schema version for the frozen deployment decision.
inline constexpr std::uint32_t kTrainingSelectionFormat = 1;
/// Maximum serialized size of a selection document, in bytes.
inline constexpr std::size_t kTrainingSelectionBytes = 64U * 1024U;

/// Published entry point for resuming the last complete generation.
inline constexpr std::string_view kTrainingSessionFile = "session.json";
/// Run and attempt metadata paired with the append-only measurements.
inline constexpr std::string_view kTrainingRunFile = "run.json";
/// Ordered JSON Lines history for reopening dashboard measurements.
inline constexpr std::string_view kTrainingMetricsFile = "metrics.jsonl";
/// Latest process-client progress snapshot, replaced as the run advances.
inline constexpr std::string_view kTrainingProgressFile = "progress.json";
/// Terminal run result including any requested deployment outcome.
inline constexpr std::string_view kTrainingResultsFile = "results.json";
/// Frozen output identity, validation evidence and ingredient weights.
inline constexpr std::string_view kTrainingSelectionFile = "selected.json";
/// Text epoch summaries retained with the run.
inline constexpr std::string_view kTrainingLogFile = "log.txt";
/// Root of immutable checkpoint generations inside a run directory.
inline constexpr std::string_view kTrainingGenerationsDirectory = "generations";
/// Generation-local manifest checked against the published session.
inline constexpr std::string_view kTrainingGenerationManifestFile = "manifest.json";
/// Encoded draw plan whose digest is retained in the session manifest.
inline constexpr std::string_view kTrainingPlanFile = "plan.cbor";

/// Build the run-relative checkpoint path for a logical model in one generation.
[[nodiscard]] std::filesystem::path training_generation_model_path(std::string_view generation,
                                                                   std::uint64_t model_id);

/// Create a random hexadecimal identifier for a new run, attempt or checkpoint generation.
[[nodiscard]] std::string training_artifact_identity();

/// Distinguishes evaluations of a model, its moving average and a deployment average.
enum class EvaluatedWeights : std::uint8_t {
  /// Working model weights, including synchronized periodic averages.
  Ordinary,
  /// Model-local shadow weights advance on every consumed attempt, including Float16 overflows.
  Ema,
  /// A weighted combination of selected model candidates.
  Soup
};

/// Identifies the unit that produced a measurement or terminal result.
enum class TrainingRecordScope : std::uint8_t {
  /// One logical model trajectory within the run.
  Model,
  /// Common ordinary weights after a periodic synchronization.
  SynchronizedSession,
  /// The frozen artifact used for final testing or deployment.
  SelectedOutput,
  /// Run-wide progress independent of an individual trajectory.
  Session
};

/// Reason for settling a pending periodic averaging interval.
enum class TrainingMergeBoundary : std::uint8_t {
  /// The requested number of completed rounds has accumulated.
  Rounds,
  /// The epoch ended with pending contributions.
  Epoch,
  /// Training reached its final averaging boundary.
  Terminal
};

/// Identifies a native candidate and the evidence used to compare or publish it.
/// File bytes and decoded model tensors have separate fingerprints.
struct TrainingArtifact final {
  /// Identity of the session that produced the candidate.
  MMLTK_MAX_BYTES(64) std::string session_id;
  /// Logical model credited with this artifact.
  std::uint64_t model_id = 0;
  /// Fingerprint of the admitted initialization shared by compatible candidates.
  MMLTK_MAX_BYTES(64) std::string initialization;
  /// Fingerprint of the effective model and training configuration.
  MMLTK_MAX_BYTES(64) std::string configuration;
  /// Fingerprint of decoded native tensor state used to detect equivalent candidates.
  MMLTK_MAX_BYTES(64) std::string content;
  /// Lowercase SHA-256 of the exact serialized weight file.
  MMLTK_MAX_BYTES(64) std::string sha256;
  /// Location checked against the opened file during candidate admission.
  MMLTK_MAX_PATH_BYTES std::filesystem::path path;
  /// Epoch associated with the saved weights.
  std::uint64_t epoch = 0;
  /// Consumed optimizer attempts, including skipped updates.
  std::uint64_t attempt = 0;
  /// Periodic merge count at the candidate boundary.
  std::uint64_t merge = 0;
  /// Weight trajectory used to produce the saved model.
  EvaluatedWeights weights = EvaluatedWeights::Ordinary;
  /// Finite task-specific AP required for selection.
  std::optional<double> selection_metric;
  /// Measured validation summary retained for comparison with the published decision.
  std::optional<EvalSummary> evaluation;
  /// Validation fingerprint that prevents comparisons across incompatible inputs.
  MMLTK_MAX_BYTES(64) std::string validation;
  /// Compare the full candidate record including path, both digests and optional evaluation.
  bool operator==(const TrainingArtifact&) const = default;
};

/// One source of the frozen output, identified independently of its filename.
struct TrainingIngredient final {
  /// Unique logical model ID within this ingredient list.
  std::uint64_t model_id = 0;
  /// Digest of the source candidate's serialized bytes.
  MMLTK_MAX_BYTES(64) std::string sha256;
  /// Finite nonnegative contribution. The full list must sum to one within tolerance.
  MMLTK_FINITE double coefficient = 0;
  /// Require the same logical model, serialized digest and exact contribution.
  bool operator==(const TrainingIngredient&) const = default;
};

/// Persisted final selection. Evaluate test data only after freezing this decision.
struct TrainingSelection final {
  /// Version of the selection document independently of session and history schemas.
  std::uint32_t format_version = kTrainingSelectionFormat;
  /// Policy that chose one individual or combined candidates.
  TrainFinalPolicy method = TrainFinalPolicy::Off;
  /// Selected native output with validation evidence and both identity digests.
  TrainingArtifact artifact;
  /// Nonempty list of contributors with unique model IDs and normalized coefficients.
  MMLTK_MAX_ITEMS(kMaximumTrainingModels) std::vector<TrainingIngredient> ingredients;
  /// Summary that must equal the selected artifact's stored evaluation.
  EvalSummary validation;
  /// Best individual task AP used as a comparison for averaged output.
  double best_individual_metric = 0;
  /// Compare the decision, ordered ingredients, selected artifact and validation evidence.
  bool operator==(const TrainingSelection&) const = default;
};

/// One logical model's contribution to a complete continuation generation.
struct TrainingModelFile final {
  /// Identity linking this checkpoint to its model cursor and best candidate.
  std::uint64_t model_id = 0;
  /// Run-relative checkpoint path derived from the generation and model ID.
  MMLTK_MAX_PATH_BYTES std::filesystem::path path;
  /// SHA-256 checked against the model file before restoring state.
  MMLTK_MAX_BYTES(64) std::string sha256;
  /// Global images in successful updates since the previous periodic merge.
  std::uint64_t successful_images = 0;
  /// Best compatible validation candidate retained across a restart, when available.
  std::optional<TrainingArtifact> best;
  /// Check checkpoint identity, successful-image count and the optional best candidate.
  bool operator==(const TrainingModelFile&) const = default;
};

/// Manifest for atomic continuation of all logical models. Keep the plan, generation
/// manifest and every referenced checkpoint together.
struct TrainingSessionManifest final {
  /// Selects the configuration and header vocabulary used to compute identity fingerprints.
  std::uint32_t identity_schema = 2;
  /// Format of this manifest, independent of the model archive format.
  std::uint32_t format_version = kTrainingSessionFormat;
  /// Stable session identity across compatible continuation attempts.
  MMLTK_MAX_BYTES(64) std::string session_id;
  /// Identity of the execution attempt that published this checkpoint.
  MMLTK_MAX_BYTES(64) std::string attempt_id;
  /// Immutable directory name shared by every model file in the checkpoint.
  MMLTK_MAX_BYTES(64) std::string generation;
  /// Distinct predecessor retained for checkpoint publication, empty for the first generation.
  MMLTK_MAX_BYTES(64) std::string previous_generation;
  /// Fingerprint of the starting model state and initialization choices.
  MMLTK_MAX_BYTES(64) std::string initialization;
  /// Fingerprint of the admitted configuration checked before continuation.
  MMLTK_MAX_BYTES(64) std::string configuration;
  /// Common validation fingerprint required of retained best candidates.
  MMLTK_MAX_BYTES(64) std::string validation;
  /// SHA-256 of the encoded session plan.
  MMLTK_MAX_BYTES(64) std::string plan_sha256;
  /// Epoch boundary retained with the saved training cursors.
  std::uint64_t epoch = 0;
  /// Completed rounds across logical models.
  std::uint64_t round = 0;
  /// Number of completed periodic synchronization boundaries.
  std::uint64_t merge = 0;
  /// Rounds accumulated toward the next periodic merge.
  std::uint64_t interval_rounds = 0;
  /// Native execution precision to restore with the saved model state.
  ComputePrecision precision = ComputePrecision::Float32;
  /// Admitted request used to reconstruct the continuation settings.
  TrainRequest request;
  /// One file per logical model, all in this generation and uniquely identified.
  MMLTK_MAX_ITEMS(kMaximumTrainingModels) std::vector<TrainingModelFile> models;
  /// Compare all stored continuation fields, including request, cursors and model order.
  bool operator==(const TrainingSessionManifest&) const = default;
};

/// First claimed worker failure retained across cancellation of the remaining work.
struct TrainingFailure final {
  /// Session reporting the failure.
  MMLTK_MAX_BYTES(64) std::string session_id;
  /// Logical model associated with the initial error when available.
  std::uint64_t model_id = 0;
  /// Marks the initial error claimed before peer cancellation.
  std::uint64_t first_cause = 0;
  /// Original failure detail bounded to 65,536 bytes.
  MMLTK_MAX_BYTES(65536) std::string detail;
  /// Compare the reporting session, model, first-cause marker and failure detail.
  bool operator==(const TrainingFailure&) const = default;
};

/// Return finite box, mask or OKS AP for the task. Reject unknown tasks and missing metrics.
[[nodiscard]] double training_selection_metric(const EvalSummary&, ModelTask task);

/// Reject inconsistent evidence, repeated model IDs or invalid coefficients.
/// The sum of contributions must be within 1e-12 of one.
void validate_training_selection(const TrainingSelection&);

/// Validate manifest identities, request, logical model count, generation paths and
/// retained candidates. File and tensor verification occurs during checkpoint admission.
void validate_training_session_manifest(const TrainingSessionManifest&);

MMLTK_REFLECT_ENUM(EvaluatedWeights)
MMLTK_REFLECT_ENUM(TrainingRecordScope)
MMLTK_REFLECT_ENUM(TrainingMergeBoundary)
MMLTK_REFLECT_FIELDS(TrainingArtifact)
MMLTK_REFLECT_FIELDS(TrainingIngredient)
MMLTK_REFLECT_FIELDS(TrainingSelection)
MMLTK_REFLECT_FIELDS(TrainingModelFile)
MMLTK_REFLECT_FIELDS(TrainingSessionManifest)
MMLTK_REFLECT_FIELDS(TrainingFailure)
}  // namespace mmltk::backend::models::rfdetr
