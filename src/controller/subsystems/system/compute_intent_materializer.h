#pragma once
#include "src/frameworks/reflection/declaration_annotations.h"
#include <optional>
#include <cstdint>
#include <expected>
#include "src/controller/subsystems/export/export_run.h"
#include <string>
#include "src/frameworks/reflection/field_policy.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/contracts/artifact.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/controller/contracts/gui_settings_mutation.h"
#include "src/controller/contracts/model.h"
#include "src/controller/contracts/workflows.h"
namespace mmltk::controller::subsystems::system {
// This is deliberately a pure boundary: it maps immutable system facts to a
// private service request, and has neither runtime authority nor effects.
struct ComputeIntentMaterializer final {
 struct Refusal final {
  MMLTK_MAX_BYTES(mmltk::controller::contracts::kArtifactErrorCapacity) std::string detail;
 };
 using ValidationMaterialization = std::expected<mmltk::backend::models::rfdetr::ValidateRequest, Refusal>;
 using ExportMaterialization = std::expected<mmltk::controller::ExportRunRequest, Refusal>;
 using PredictionMaterialization = std::expected<mmltk::backend::models::rfdetr::PredictRequest, Refusal>;
 [[nodiscard]] static PredictionMaterialization PredictionModel(const mmltk::controller::contracts::GuiSettingsState&, const mmltk::controller::contracts::ModelSelection&) noexcept;
 [[nodiscard]] static backend::models::rfdetr::ModelArtifactRequest ModelArtifact(const contracts::ModelSelectionKey&, const std::filesystem::path&);
 // Validated selection settings plus native acquisition parameters.
 struct ModelInput final {
  mmltk::controller::contracts::ModelSelectionKey key{};
  std::string custom_artifact;
  std::optional<std::int32_t> inspection_device{};
 };
 [[nodiscard]] static std::expected<ModelInput, Refusal> ModelInputFor(const mmltk::controller::contracts::GuiSettingsState& settings, mmltk::controller::contracts::FeatureId workflow) noexcept;
 [[nodiscard]] static std::expected<mmltk::backend::models::rfdetr::TrainRequest, Refusal> LocalTrain(
  const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& artifact, const mmltk::controller::contracts::ModelSelection& model) noexcept;
 [[nodiscard]] static ValidationMaterialization Validation(
  const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& artifact, const mmltk::controller::contracts::ModelSelection& model) noexcept;
 // CLEANUP-IGNORE: Each typed materializer method is an explicit domain boundary with a distinct result vocabulary.
 [[nodiscard]] static ExportMaterialization Export(
  const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& artifact, const mmltk::controller::contracts::ModelSelection& model) noexcept;
 [[nodiscard]] static PredictionMaterialization Predict(
  const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& artifact, const mmltk::controller::contracts::ModelSelection& model) noexcept;
};
}  // namespace mmltk::controller::subsystems::system
