#pragma once
#include <cstddef>
#include <filesystem>
#include <string>
#include <type_traits>
#include "mmltk/frameworks/reflection/materializer.h"
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "validate.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::models::rfdetr {
/// Combines model and execution options with the compiled dataset and evaluation budgets.
struct EvaluateRequest : ModelArtifactRequest, InferenceExecutionConfig {
  /// Location of the compiled evaluation dataset.
  std::filesystem::path compiled_path;
  /// Requested execution provider or automatic backend selection.
  std::string backend = "auto";
  /// Maximum evaluated images, with zero allowing the full dataset.
  std::size_t limit_images = 0U;
  /// Per-image prediction budget, with zero requesting model-derived selection.
  std::size_t candidate_count = 0U;
  /// Maximum detections evaluated per image and category, with zero selecting 500.
  std::size_t eval_max_dets = 0U;
  /// Requested number of images per inference batch.
  std::size_t batch_size = 1U;
  /// Requested inference lane count, falling back to one for nonpositive values.
  int lanes = 0;
  /// Caller preference for progress display, unused by the single-backend validation adapter.
  bool progress_bar = true;
};
MMLTK_REFLECT_FIELDS(EvaluateRequest)

/// Pairs resolved model and dataset information with the backend's validation metrics.
struct EvaluationRunResult {
  /// Model inputs resolved for the completed evaluation.
  ResolvedModelArtifacts artifacts;
  /// Name of the execution provider actually used.
  std::string backend_name;
  /// Number of images covered by the result.
  std::size_t image_count = 0U;
  /// Number of categories represented by the evaluation setup.
  std::size_t category_count = 0U;
  /// Backend metrics and execution details for this run.
  ValidationBackendResult result;
};

/// Requires a dataset path, exactly one model input and a positive batch size, then makes the
/// dataset path absolute.
[[nodiscard]] EvaluateRequest finalize_evaluate_request(EvaluateRequest request);
/// Runs predictions against the compiled dataset and returns backend validation metrics.
EvaluationRunResult run_evaluation(const EvaluateRequest& request);
/// Prints backend, box average precision or its absence, model budget and recall caps.
void print_evaluation_summary(const EvaluateRequest& request, const EvaluationRunResult& result);
}  // namespace mmltk::backend::models::rfdetr
