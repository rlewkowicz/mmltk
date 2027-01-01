#pragma once
#include "backend/models/rfdetr/contract/deployment.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <cstdint>
#include <string>
#include <optional>
#include <string_view>
#include "mmltk/frameworks/reflection/materializer.h"
#include "model_selection.h"
#include "model_selection_types.h"
#include "backend/models/rfdetr/contract/class_layout.h"
#include "backend/models/rfdetr/contract/model_config.h"
#include "backend/models/rfdetr/contract/model_topology.h"
#include "backend/models/rfdetr/contract/training_supervision.h"
#include "backend/models/rfdetr/contract/encoder_pretraining.h"
#include "controller/contracts/workflow/workflows.h"
#include "frameworks/serialization/serialization.h"

namespace mmltk::controller::contracts {
/// Serialized byte budget for model selection and acquisition status.
inline constexpr std::size_t kModelUiStateByteBudget = 128U * 1024U;
/// Maximum bytes retained for model activity or result detail.
inline constexpr std::size_t kModelDetailCapacity = 4096U;

/// Copy the leading diagnostic bytes that fit the model detail limit.
[[nodiscard]] inline std::string bounded_model_detail(const std::string_view value) {
  return std::string{value.substr(0U, kModelDetailCapacity)};
}
/// Stage reached while acquiring and preparing a model.
enum class ModelProgressStage : std::uint8_t {
  /// No model preparation activity to report.
  Idle,
  /// Looking for reusable local weights.
  InspectingCache,
  /// Fetching an artifact and reporting available transfer counts.
  Downloading,
  /// Checking the selected artifact before admission.
  Verifying,
  /// Preparing the runtime engine for inference.
  PreparingEngine,
};

/// Model preparation status with optional measurable progress.
struct ModelProgress final {
  /// Current acquisition or engine preparation step.
  ModelProgressStage stage = ModelProgressStage::Idle;
  /// Bounded explanation of the work in progress.
  MMLTK_MAX_BYTES(kModelDetailCapacity) std::string activity;
  /// Units finished so far, in bytes for download progress.
  std::uint64_t completed = 0U;
  /// Expected work in the same units. Zero when unknown.
  std::uint64_t total = 0U;
  /// Whether the displayed fraction has a known denominator.
  bool total_known = false;

  /// Check text length and require a positive, sufficient total exactly when known.
  [[nodiscard]] bool valid() const noexcept {
    return activity.size() <= kModelDetailCapacity &&
           (!total_known || (total != 0U && completed <= total)) && (total_known || total == 0U);
  }

  /// Compare activity and counters including whether the total is known.
  bool operator==(const ModelProgress&) const = default;
};

/// Ask to inspect the selected workflow's model using its current settings.
struct[[= reflection::feature_scope(FeatureId::Train, FeatureId::Validate, FeatureId::Predict,
                                    FeatureId::Export)]] ModelSelectionRequest final {
  /// Workflow whose catalog entry determines the available model inputs.
  MMLTK_CATALOG(ModelSelectionCompatibilityCatalog) FeatureId workflow = FeatureId::Train;

  /// Check that the workflow has at least one model input in the catalog.
  [[nodiscard]] bool valid() const noexcept { return model_selection_workflow_supported(workflow); }
};

/// Resolved model facts used to cross-check the current settings before launching work.
struct ModelSelection final {
  /// Workflow, source, format and configuration used for admission.
  ModelSelectionKey key{};
  /// GPU ordinal used for device-dependent artifact inspection, when applicable.
  std::optional<std::int32_t> inspection_device{};
  /// Nonempty bounded path to the resolved model.
  MMLTK_MAX_BYTES(kModelArtifactCapacity) std::string artifact;
  /// Class indexing and label layout reported by inspection.
  mmltk::backend::models::rfdetr::ModelClassLayoutSummary class_layout{};
  /// Detection or segmentation task identified by the model.
  mmltk::backend::models::rfdetr::ModelTask task =
      mmltk::backend::models::rfdetr::ModelTask::Detection;
  /// Deployment information available from an inspected inference artifact.
  std::optional<backend::models::rfdetr::DeploymentArtifactFact> deployment{};
  /// Optional training configuration whose task must agree with the inspected model.
  std::optional<mmltk::backend::models::rfdetr::NativeRfDetrConfig> training_config{};
  /// Training options supported by the selected preset.
  mmltk::backend::models::rfdetr::PresetTrainingCapabilities training_capabilities{};
  /// Reported origin of pretrained encoder parameters, when available.
  std::optional<mmltk::backend::models::rfdetr::EncoderPretrainingProvenance> encoder_pretraining{};

  /// Check key, path size, recognized task and agreement with any training configuration.
  [[nodiscard]] bool valid() const noexcept {
    return key.valid() && !artifact.empty() && artifact.size() <= kModelArtifactCapacity &&
           mmltk::frameworks::reflection::enum_contains(task) &&
           (!training_config || training_config->task == task);
  }

  /// Compare all admission inputs and inspected model facts.
  bool operator==(const ModelSelection&) const = default;
};
/// Disposition of an asynchronous model selection request.
enum class ModelSelectionOutcome : std::uint8_t {
  /// No selection outcome has been published.
  Idle,
  /// Model inspection succeeded and its facts were accepted.
  Accepted,
  /// The requested selection could not be admitted.
  Rejected,
  /// Selection ended in response to cancellation.
  Cancelled,
  /// A stop request is awaiting worker completion.
  CancellationRequested
};

/// Reported selection disposition with bounded explanatory text.
struct ModelSelectionResult final {
  /// Whether selection was accepted, rejected or interrupted.
  ModelSelectionOutcome outcome = ModelSelectionOutcome::Idle;
  /// Optional explanation retained for the user.
  MMLTK_MAX_BYTES(kModelDetailCapacity) std::string detail;
  /// Compare disposition and explanatory text.
  bool operator==(const ModelSelectionResult&) const = default;
};

/// Model acquisition snapshot with progress, inspected facts and last reported disposition.
struct ModelUiState final {
  /// Identity used to associate updates with the selection attempt.
  std::uint64_t generation = 0U;
  /// Whether selection work remains outstanding.
  bool active = false;
  /// Latest cache, transfer or verification activity.
  ModelProgress progress{};
  /// Resolved facts to check against the workflow draft.
  ModelSelection selection{};
  /// Most recent disposition of the selection request.
  ModelSelectionResult terminal{};
  /// Compare operation identity, activity, selected facts and result.
  bool operator==(const ModelUiState&) const = default;
};
MMLTK_REFLECT_FIELDS(ModelSelection)
MMLTK_REFLECT_FIELDS(ModelSelectionRequest)
MMLTK_REFLECT_FIELDS(ModelProgress)
MMLTK_REFLECT_FIELDS(ModelSelectionResult)
MMLTK_REFLECT_FIELDS(ModelUiState)
MMLTK_REFLECT_ENUM(ModelProgressStage)
MMLTK_REFLECT_ENUM(ModelSelectionOutcome)
}  // namespace mmltk::controller::contracts
