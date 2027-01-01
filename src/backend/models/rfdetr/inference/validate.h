#pragma once
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <cstddef>
#include "backend/imaging/resample/image_resize.h"
#include <cstdint>
#include <memory>
#include <functional>
#include <stop_token>
#include <span>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "backend/ml/runtime/analysis_storage.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/evaluation.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "prediction_delivery.h"
#include "backend/models/rfdetr/core/model_info.h"

namespace mmltk::backend::models::rfdetr {
/// Collects model evidence, evaluation metrics and elapsed time for one backend.
struct ValidationBackendResult {
  /// Deployment transformation requested for this backend, when applicable.
  std::optional<DeploymentBuild> requested;
  /// Resolved artifact paths and native model configuration.
  ResolvedModelArtifacts artifacts;
  /// Selected backend and input path with resolved query and class counts, layout and deployment
  /// metadata.
  ModelInfo model_info;
  /// Aggregate detection and optional head metrics.
  EvalSummary summary;
  /// Individual measurement records underlying the summary.
  std::vector<EvaluationMetricDetail> details;
  /// Category catalog interpreting the metric class references.
  std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog> class_catalog;
  /// Prediction time and throughput including the final drain of pending metric matches.
  PhaseTiming timing;
};

/// Reports TensorRT precision metrics minus their ONNX counterparts.
struct ValidationDeltaSummary {
  /// Difference in bounding-box average precision.
  double bbox_ap = 0.0;
  /// Difference in box average precision at intersection over union of 0.50.
  double bbox_ap50 = 0.0;
  /// Mask average precision difference when both backends provide the metric.
  std::optional<double> mask_ap;
  /// Optional mask precision difference at intersection over union of 0.50.
  std::optional<double> mask_ap50;
};

/// Records configured and resolved detection budgets used in metric computation.
struct ValidationLimitResolution {
  /// Dataset's stored maximum ground-truth instances per image.
  std::uint32_t persisted_max_instances_per_image = 0;
  /// Requested candidate budget updated by each nonzero backend result in evaluation order.
  std::size_t resolved_candidate_count = 0;
  /// Per-image and per-category evaluation cap, resolved independently of model selection.
  std::size_t resolved_eval_max_dets = 0;
  /// Indicates the model candidate limit was inferred.
  bool candidate_count_automatic = false;
  /// Indicates automatic selection of the evaluation limit.
  bool eval_max_dets_automatic = false;
};

/// Borrows the prediction, annotation descriptors and ground truth for the duration of the sample
/// callback.
struct ValidationSampleView final {
  /// Semantic result for the selected dataset image.
  const PredictionRecord& prediction;
  /// Optional current-frame pixel view with stream and custody requirements.
  PredictionPixels pixels;
  /// Borrows device planes when sample pixels are available, otherwise retaining only the source
  /// geometry.
  const mmltk::backend::ml::runtime::AnalysisAnnotationStorage& annotations;
  /// Dataset detections with class and joint indices mapped into the producing model’s order.
  std::span<const Prediction> ground_truth;
  /// Resize and placement geometry of the source within its canvas.
  mmltk::backend::imaging::resample::ImageResizeGeometry content{};
  /// Original image width in pixels.
  std::uint32_t source_width = 0U;
  /// Original image height in pixels.
  std::uint32_t source_height = 0U;
  /// Known resizing policy for mapping between source and canvas.
  std::optional<mmltk::backend::imaging::resample::ImageResizeMode> resize_mode{};
};

/// Configures validation progress, optional samples, cancellation and resource ownership.
struct ValidationDelivery final {
  /// Token observed during model admission, source preparation and execution.
  std::stop_token stop{};
  /// Reports completed images and the planned total separately for each backend.
  std::function<void(std::size_t, std::size_t)> progress{};
  /// Enables segmentation metric computation where supported.
  bool mask_metrics = true;
  /// When sample delivery is enabled, receives up to six selected dataset indices and the dataset
  /// catalog before evaluation.
  std::function<void(std::span<const std::uint32_t>,
                     std::shared_ptr<const mmltk::backend::data::catalog::ClassCatalog>)>
      samples_selected{};
  /// Receives a borrowed prediction and its ground truth for each sampled image evaluated by a
  /// backend.
  std::function<void(ValidationSampleView)> sample{};
  /// Receives the execution facts admitted for a backend.
  std::function<void(const ExecutionFacts&)> admitted{};
  /// Shared owner for work retained after unsafe CUDA cleanup.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement{};
  /// Host registration policy forwarded to prediction sessions.
  mmltk::frameworks::gpu::PinnedHostBuffer::Operations registered_host_operations{};
  /// Caller-supplied model source evidence for validation.
  ArtifactEvidence selection{};
};

/// Aggregates ordered backend measurements and optional comparisons for a dataset.
struct ValidationRunResult {
  /// Indicates validation ended early after cancellation.
  bool cancelled = false;
  /// Planned distinct dataset population.
  std::size_t images = 0;
  /// Accepted image executions summed across all evaluated backends.
  std::size_t processed_images = 0;
  /// Number of evaluation categories.
  std::size_t categories = 0;
  /// Resolved model and evaluator detection budgets.
  ValidationLimitResolution limits{};
  /// Order in which selected backends were evaluated.
  std::vector<std::string> eval_order{};
  /// Results indexed by execution backend name.
  std::unordered_map<std::string, ValidationBackendResult> backends{};
  /// Compares top scores and maximum box coordinate differences in pixels for images where ONNX and
  /// TensorRT both detected an object.
  std::optional<AlignmentStats> alignment_probe{};
  /// Signed metric comparison when TensorRT and ONNX results are both available.
  std::optional<ValidationDeltaSummary> delta_tensorrt_minus_onnx{};
  /// Aggregate timing from summed backend durations and image executions, excluding setup outside
  /// those measurements.
  std::optional<PhaseTiming> total_timing{};
  /// Computes combined timing from the recorded backend phases.
  void FinalizeTiming();
};

/// Reuses admitted source proofs and independent prediction sessions across validation requests.
class ValidationSession final {
public:
  /// Creates state for per-backend prediction and shared artifact admission.
  ValidationSession();
  /// Attempts to close child prediction sessions before releasing state.
  ~ValidationSession();
  /// Disallows duplication of live prediction and retirement owners.
  ValidationSession(const ValidationSession&) = delete;
  /// Prevents overwriting a session through copy assignment.
  ValidationSession& operator=(const ValidationSession&) = delete;
  /// Runs selected backends on a valid borrowed stream, reporting cancellation and rejecting reuse
  /// after terminal retirement failure.
  ValidationRunResult Run(const ValidateRequest& request,
                          mmltk::backend::ml::runtime::BorrowedCommandStream command_stream,
                          const ValidationDelivery& delivery = {});
  /// Closes child sessions and reports retained physical cleanup failures without throwing.
  [[nodiscard]] mmltk::backend::ml::runtime::RuntimeStatus Close() noexcept;

private:
  struct State;
  /// Shared resource group kept alive through settlement of every participating backend.
  std::shared_ptr<State> state_;
  /// Retained cleanup status used when physical release cannot complete safely.
  mmltk::backend::ml::runtime::RuntimeStatus failure_ =
      mmltk::backend::ml::runtime::kRuntimeSuccess;
};

/// Checks request compatibility, makes the dataset path absolute and requires a single split name
/// when compiling source data.
[[nodiscard]] ValidateRequest finalize_validate_request(ValidateRequest request);
/// Executes standalone validation for the requested backend order and dataset.
ValidationRunResult run_validation(const ValidateRequest& request);
/// Writes dataset counts and per-backend metrics, deployment and timing only when JSON reporting
/// has a destination, throwing on stream failure.
void write_validation_report(const ValidateRequest& request, const ValidationRunResult& result);
/// Prints model bindings and dataset counts only in interactive mode.
void print_model_metadata(const ModelInfo& info, std::size_t images, std::size_t categories,
                          ValidationLogMode log_mode);
/// Prints each backend’s box precision, candidate budget and recall limits only in interactive
/// mode.
void print_validation_run_summary(const ValidateRequest& request,
                                  const ValidationRunResult& result);
}  // namespace mmltk::backend::models::rfdetr
