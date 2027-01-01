#pragma once
#include "frameworks/reflection/declaration_annotations.h"
#include <optional>
#include <cstdint>
#include <expected>
#include <filesystem>
#include "export_request.h"
#include <string>
#include "frameworks/reflection/field_policy.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "controller/contracts/artifact.h"
#include "backend/data/catalog/class_catalog.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/model/model.h"
#include "controller/contracts/model/model_selection_types.h"
#include "controller/contracts/workflow/workflows.h"

/// Groups transformations from controller settings and admitted facts to workflow requests.
namespace mmltk::controller::subsystems::system {
/// Derives private compute requests from immutable facts without starting runtime work.
struct ComputeIntentMaterializer final {
  /// Explains why the current facts cannot produce a valid workflow request.
  struct Refusal final {
    /// Carries bounded artifact error text suitable for application reporting.
    MMLTK_MAX_BYTES(mmltk::controller::contracts::kArtifactErrorCapacity) std::string detail;
  };

  /// Returns a checked validation request or its preparation refusal.
  using ValidationMaterialization =
      std::expected<mmltk::backend::models::rfdetr::ValidateRequest, Refusal>;
  /// Pairs a prepared interactive export with the alternative refusal diagnostic.
  using ExportMaterialization = std::expected<mmltk::controller::ExportRunRequest, Refusal>;
  /// Represents successful prediction source selection or a bounded error.
  using PredictionMaterialization =
      std::expected<mmltk::backend::models::rfdetr::PredictRequest, Refusal>;
  /// Routes the selected path to its model input kind and rejects unspecified input.
  [[nodiscard]] static backend::models::rfdetr::ModelArtifactRequest ModelArtifact(
      const contracts::ModelSelectionKey&, const std::filesystem::path&);
  /// Projects workflow-specific model settings into a selection key and inspection requirements.
  [[nodiscard]] static std::expected<contracts::ModelSettingsProjection, Refusal> ModelInputFor(
      const mmltk::controller::contracts::GuiSettingsState& settings,
      mmltk::controller::contracts::FeatureId workflow) noexcept;
  /// Checks the current model and split class order, validates the training request and disables
  /// automatic export even on resume.
  [[nodiscard]] static std::expected<mmltk::backend::models::rfdetr::TrainRequest, Refusal>
  LocalTrain(const mmltk::controller::contracts::GuiSettingsState& settings,
             const mmltk::controller::contracts::ArtifactInspection& artifact,
             const mmltk::controller::contracts::ModelSelection& model) noexcept;
  /// Checks validation inputs against the admitted model and inspected dataset before execution.
  [[nodiscard]] static ValidationMaterialization Validation(
      const mmltk::controller::contracts::GuiSettingsState& settings,
      const mmltk::controller::contracts::ArtifactInspection& artifact,
      const mmltk::controller::contracts::ModelSelection& model) noexcept;
  // CLEANUP-IGNORE: Each typed materializer method is an explicit domain boundary with a distinct result vocabulary.
  /// Validates selected output formats and builds export options around the admitted model.
  [[nodiscard]] static ExportMaterialization Export(
      const mmltk::controller::contracts::GuiSettingsState& settings,
      const mmltk::controller::contracts::ModelSelection& model) noexcept;
  /// Checks the current model, selects one inspected split or nonempty image or video path and
  /// disables JSON reports for video.
  [[nodiscard]] static PredictionMaterialization Predict(
      const mmltk::controller::contracts::GuiSettingsState& settings,
      const mmltk::controller::contracts::ArtifactInspection& artifact,
      const mmltk::controller::contracts::ModelSelection& model) noexcept;
};
}  // namespace mmltk::controller::subsystems::system
