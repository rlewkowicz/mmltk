#include "src/controller/subsystems/system/compute_intent_materializer.h"
#include <concepts>
#include <exception>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/controller/contracts/artifact.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/controller/contracts/gui_settings_mutation.h"
#include "src/controller/contracts/model.h"
#include "src/controller/contracts/model_selection.h"
namespace mmltk::controller::subsystems::system {
namespace {
[[nodiscard]] ComputeIntentMaterializer::Refusal refused(const std::string_view detail) noexcept { return {.detail = mmltk::controller::contracts::bounded_artifact_detail(detail)}; }
[[nodiscard]] std::expected<const mmltk::controller::contracts::ArtifactSplitFact*, ComputeIntentMaterializer::Refusal> current_artifact_split(
 const mmltk::controller::contracts::ArtifactInspection& inspection, const std::filesystem::path& configured_path, const std::string_view unavailable_detail) noexcept {
 if (!inspection.available()) return std::unexpected(refused("artifact facts are unavailable"));
 const auto configured_name = configured_path.lexically_normal();
 if (configured_name.empty()) return std::unexpected(refused(unavailable_detail));
 const mmltk::controller::contracts::ArtifactSplitFact* selected = nullptr;
 for (std::size_t index = 0U; index != inspection.splits.size(); ++index) {
  const auto& split = inspection.splits[index];
  if (!split.valid()) return std::unexpected(refused("artifact facts are invalid"));
  const auto split_name = std::filesystem::path{split.path}.lexically_normal();
  if (split_name.empty()) return std::unexpected(refused("artifact facts are invalid"));
  for (std::size_t previous = 0U; previous != index; ++previous) {
   if (std::filesystem::path{inspection.splits[previous].path}.lexically_normal() == split_name) { return std::unexpected(refused("artifact split identity is duplicated")); }
  }
  if (split_name == configured_name) selected = &split;
 }
 if (selected == nullptr) return std::unexpected(refused(unavailable_detail));
 return selected;
}
[[nodiscard]] std::expected<const mmltk::controller::contracts::ArtifactSplitFact*, ComputeIntentMaterializer::Refusal> current_training_split(
 const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& inspection) noexcept {
 return current_artifact_split(inspection, settings.workflows.train.request.train_compiled_path, "training artifact is unavailable");
}
[[nodiscard]] std::expected<void, ComputeIntentMaterializer::Refusal> require_model(
 const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::FeatureId workflow, const mmltk::controller::contracts::ModelSelection& model) noexcept {
 const auto current = ComputeIntentMaterializer::ModelInputFor(settings, workflow);
 if (!current) return std::unexpected(current.error());
 if (!model.valid() || model.key != current->key || model.inspection_device != current->inspection_device ||
     (model.key.source == mmltk::controller::contracts::ModelSelectionSource::Custom && model.artifact != current->custom_artifact))
  return std::unexpected(refused("model selection does not match current workflow settings"));
 return {};
}
}  // namespace
backend::models::rfdetr::ModelArtifactRequest ComputeIntentMaterializer::ModelArtifact(const contracts::ModelSelectionKey& key, const std::filesystem::path& path) {
 backend::models::rfdetr::ModelArtifactRequest request{.class_layout_path = key.class_layout_path, .preset_name = key.preset, .resolution = static_cast<int>(key.resolution)};
 switch (key.input) {
  case contracts::ModelArtifactInputKind::Weights: request.weights_path = path; break;
  case contracts::ModelArtifactInputKind::Onnx: request.onnx_path = path; break;
  case contracts::ModelArtifactInputKind::TensorRt: request.tensorrt_path = path; break;
  case contracts::ModelArtifactInputKind::None: throw std::invalid_argument("Select a pretrained model or artifact");
 }
 return request;
}
std::expected<ComputeIntentMaterializer::ModelInput, ComputeIntentMaterializer::Refusal> ComputeIntentMaterializer::ModelInputFor(
 const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::FeatureId workflow) noexcept {
 if (!mmltk::controller::contracts::gui_settings_valid(settings)) return std::unexpected(refused("invalid settings"));
 if (mmltk::controller::contracts::valid_feature(workflow) && !mmltk::controller::contracts::model_selection_workflow_supported(workflow))
  return std::unexpected(refused("workflow does not support model selection"));
 auto projection = mmltk::controller::contracts::model_settings_projection(settings, workflow);
 if (!projection || !projection->compatible) return std::unexpected(refused("model selection is incomplete"));
 const bool custom = projection->key.source == mmltk::controller::contracts::ModelSelectionSource::Custom;
 ModelInput materialized{
  .key = std::move(projection->key),
  .custom_artifact = custom ? std::move(projection->artifact) : std::string{},
  .inspection_device = projection->inspection_device,
 };
 if (materialized.key.source == mmltk::controller::contracts::ModelSelectionSource::Custom) {
  if (materialized.custom_artifact.empty() || materialized.custom_artifact.size() > mmltk::controller::contracts::kModelArtifactCapacity)
   return std::unexpected(refused("custom model artifact is unavailable"));
 }
 if (!materialized.key.valid()) return std::unexpected(refused("model selection key is invalid"));
 return materialized;
}
std::expected<mmltk::backend::models::rfdetr::TrainRequest, ComputeIntentMaterializer::Refusal> ComputeIntentMaterializer::LocalTrain(
 const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& artifact, const mmltk::controller::contracts::ModelSelection& model) noexcept {
 auto request = settings.workflows.train.request;
 if (request.from_scratch && (!request.weights_path.empty() || !request.resume_path.empty() || !request.class_layout_path.empty()))
  return std::unexpected(refused("scratch training cannot use detector, Resume or class-layout inputs"));
 request.output_dir = mmltk::controller::contracts::workflow_output_root(settings.workflows.train.output, mmltk::controller::contracts::FeatureId::Train);
 const auto selected = require_model(settings, mmltk::controller::contracts::FeatureId::Train, model);
 if (!selected) return std::unexpected(selected.error());
 const auto training = current_training_split(settings, artifact);
 if (!training) return std::unexpected(training.error());
 if (model.task == mmltk::backend::models::rfdetr::ModelTask::Keypoints && !(*training)->has_keypoints)
  return std::unexpected(refused("Keypoint training requires a dataset with class joint schemas"));
 if (model.training_config) {
  if (const auto error = mmltk::backend::models::rfdetr::training_supervision_admission_error(model.task, model.training_config->dec_layers, request.training_supervision))
   return std::unexpected(refused(*error));
 }
 const auto validation = current_artifact_split(artifact, request.val_compiled_path, "validation artifact is unavailable");
 if (!validation) return std::unexpected(validation.error());
 if ((*training)->class_names != (*validation)->class_names) return std::unexpected(refused("training and validation class order differs"));
 request.train_compiled_path = (*training)->path;
 if (request.resume_path.empty()) {
  request.weights_path = request.from_scratch ? std::filesystem::path{} : std::filesystem::path{model.artifact};
  request.encoder_weights_path = request.from_scratch ? std::filesystem::path{model.artifact} : std::filesystem::path{};
 } else {
  if (request.resume_path != model.artifact) return std::unexpected(refused("prepared training model does not match the selected resume checkpoint"));
  mmltk::backend::models::rfdetr::normalize_train_resume_request(request, request.resume_path);
 }
 request.val_compiled_path = (*validation)->path;
 if (request.test_compiled_path.empty()) {
  request.test_compiled_path.clear();
 } else {
  const auto test = current_artifact_split(artifact, request.test_compiled_path, "test artifact is unavailable");
  if (!test) return std::unexpected(test.error());
  if ((*training)->class_names != (*test)->class_names) return std::unexpected(refused("training and test class order differs"));
  request.test_compiled_path = (*test)->path;
 }
 // CLEANUP-IGNORE: This Train validator/return and the following Validation declaration resemble an unrelated Export/Predict boundary.
 try {
  mmltk::backend::models::rfdetr::validate_train_request(request);
 } catch (const std::exception& error) { return std::unexpected(refused(error.what())); }
 // CLEANUP-IGNORE: Local training returns its fully validated multi-split request; export returns a distinct model
 // export run below.
 return request;
}
// CLEANUP-IGNORE: Validation materialization is a direct typed workflow boundary; sharing its orchestration with
// training or prediction would require an erased or detector-only generic request builder.
ComputeIntentMaterializer::ValidationMaterialization ComputeIntentMaterializer::Validation(
 const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& artifact, const mmltk::controller::contracts::ModelSelection& model) noexcept {
 auto request = settings.workflows.validate.request;
 request.report_json_path = "report.json";
 const auto selected = require_model(settings, mmltk::controller::contracts::FeatureId::Validate, model);
 if (!selected) return std::unexpected(selected.error());
 const auto compiled = current_artifact_split(artifact, mmltk::controller::contracts::resolve_validation_source(settings), "selected validation artifact is unavailable");
 if (!compiled) return std::unexpected(compiled.error());
 if (model.task == mmltk::backend::models::rfdetr::ModelTask::Keypoints && !(*compiled)->has_keypoints)
  return std::unexpected(refused("Keypoint validation requires a dataset with class joint schemas"));
 request.compiled_path = (*compiled)->path;
 static_cast<backend::models::rfdetr::ModelArtifactRequest&>(request) = ModelArtifact(model.key, model.artifact);
 request.save_engine_path.clear();
 request.source_dir.clear();
 request.recompile = false;
 request.eval_order = request.deployment ? (request.deployment_backend==backend::models::rfdetr::InferenceArtifactKind::Onnx ? "onnx" : "tensorrt")
                      : model.key.input == mmltk::controller::contracts::ModelArtifactInputKind::Weights ? "weights"
                      : model.key.input == mmltk::controller::contracts::ModelArtifactInputKind::Onnx  ? "onnx"
                                                                                                       : "tensorrt";
 request.compile_cuda_device_id = request.device_id;
 return request;
}
ComputeIntentMaterializer::ExportMaterialization ComputeIntentMaterializer::Export(
 const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& artifact, const mmltk::controller::contracts::ModelSelection& model) noexcept {
 static_cast<void>(artifact);
 const auto selected = require_model(settings, mmltk::controller::contracts::FeatureId::Export, model);
 if (!selected) return std::unexpected(selected.error());
 const auto& state = settings.workflows.export_state;
 if (!state.export_onnx && !state.build_tensorrt) return std::unexpected(refused("Select ONNX or TensorRT for export"));
 ExportRunRequest run{.export_onnx = state.export_onnx, .build_tensorrt = state.build_tensorrt};
 auto& request = run.onnx;
 request.deployment = state.deployment;
 static_cast<backend::models::rfdetr::ModelArtifactRequest&>(request) = ModelArtifact(model.key, model.artifact);
 request.output_path = "model.onnx";
 request.device_id = state.device_id;
 request.opset_version = state.opset_version;
 request.simplify = state.simplify;
 try {
  mmltk::backend::models::rfdetr::validate_export_onnx_request(request);
 } catch (const std::exception& error) { return std::unexpected(refused(error.what())); }
 return run;
}
// CLEANUP-IGNORE: Prediction materialization owns source selection and prediction-only request fields after the shared
// model and artifact primitives have validated their inputs.
ComputeIntentMaterializer::PredictionMaterialization ComputeIntentMaterializer::Predict(
 const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ArtifactInspection& artifact, const mmltk::controller::contracts::ModelSelection& model) noexcept {
 auto admitted = PredictionModel(settings, model);
 if (!admitted) return std::unexpected(admitted.error());
 auto request = std::move(*admitted);
 request.output_path = settings.workflows.predict.write_report_json ? "predictions.json" : "";
 request.compiled_path.clear();
 request.image_inputs.clear();
 request.video_path.clear();
 const auto& source = settings.workflows.predict.source;
 if (source.kind == mmltk::controller::contracts::SourceKind::CompiledDataset) {
  const auto compiled = current_artifact_split(artifact, source.compiled_path, "prediction dataset artifact is unavailable");
  if (!compiled) return std::unexpected(compiled.error());
  request.source_kind = mmltk::backend::models::rfdetr::PredictSourceKind::CompiledDataset;
  request.compiled_path = (*compiled)->path;
 } else if (source.kind == mmltk::controller::contracts::SourceKind::SingleImage) {
  if (source.single_image_path.empty()) return std::unexpected(refused("prediction image is unavailable"));
  request.source_kind = mmltk::backend::models::rfdetr::PredictSourceKind::ImageFiles;
  request.image_inputs.push_back({.image_path = source.single_image_path, .source_name = std::filesystem::path{source.single_image_path}.filename().string(), .image_id = 0});
 } else if (source.kind == mmltk::controller::contracts::SourceKind::VideoFile) {
  if (source.video_file_path.empty()) return std::unexpected(refused("prediction video is unavailable"));
  request.source_kind = mmltk::backend::models::rfdetr::PredictSourceKind::VideoFile;
  request.output_path.clear();
  request.video_path = source.video_file_path;
 } else {
  return std::unexpected(refused("select a compiled dataset, image, or local video file"));
 }
 return request;
}
ComputeIntentMaterializer::PredictionMaterialization ComputeIntentMaterializer::PredictionModel(
 const mmltk::controller::contracts::GuiSettingsState& settings, const mmltk::controller::contracts::ModelSelection& model) noexcept {
 const auto selected = require_model(settings, mmltk::controller::contracts::FeatureId::Predict, model);
 if (!selected) return std::unexpected(selected.error());
 auto request = settings.workflows.predict.request;
 request.compiled_path.clear();
 request.image_inputs.clear();
 request.video_path.clear();
 request.output_path.clear();
 static_cast<backend::models::rfdetr::ModelArtifactRequest&>(request) = ModelArtifact(model.key, model.artifact);
 if (!request.deployment) request.backend.reset();
 request.batch_size = 1U;
 return request;
}
}  // namespace mmltk::controller::subsystems::system
