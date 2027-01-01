#include "compute_intent_materializer.h"
#include <array>
#include <concepts>
#include "frameworks/reflection/record_projection.h"
#include <cstddef>
#include <exception>
#include <expected>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "controller/contracts/artifact.h"
#include "backend/data/catalog/class_catalog.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/model/model.h"
#include "controller/contracts/workflow/source_selection.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/contracts/workflow/view_state.h"

namespace mmltk::controller::subsystems::system {
namespace {
/// Bounds a refusal diagnostic to the artifact error capacity.
[[nodiscard]] ComputeIntentMaterializer::Refusal refused(const std::string_view detail) noexcept {
  return {.detail = mmltk::controller::contracts::bounded_artifact_detail(detail)};
}

/// Resolves configured split paths against one immutable artifact inspection.
class ArtifactSplits final {
public:
  /// Borrows inspection facts for the lifetime of the split selector.
  explicit ArtifactSplits(const contracts::ArtifactInspection& inspection)
      : inspection_(inspection) {}

  /// Returns the uniquely matching normalized split or a bounded refusal.
  [[nodiscard]] std::expected<const contracts::ArtifactSplitFact*,
                              ComputeIntentMaterializer::Refusal>
  Select(const std::filesystem::path& configured_path, std::string_view unavailable) noexcept {
    if (!inspection_.available())
      return std::unexpected(refused("artifact facts are unavailable"));
    const auto configured = configured_path.lexically_normal();
    if (configured.empty())
      return std::unexpected(refused(unavailable));
    if (!validated_) {
      std::size_t index = 0;
      for (const auto& split : inspection_.splits) {
        if (index == paths_.size() || !split.valid())
          return std::unexpected(refused("artifact facts are invalid"));
        auto& path = paths_[index];
        path = std::filesystem::path{split.path}.lexically_normal();
        if (path.empty())
          return std::unexpected(refused("artifact facts are invalid"));
        for (std::size_t prior = 0; prior < index; ++prior)
          if (paths_[prior] == path)
            return std::unexpected(refused("artifact split identity is duplicated"));
        ++index;
      }
      validated_ = true;
    }
    for (std::size_t index = 0; index < inspection_.splits.size(); ++index)
      if (paths_[index] == configured)
        return &inspection_.splits[index];
    return std::unexpected(refused(unavailable));
  }

private:
  /// Borrows the inspection that owns all returned split pointers.
  const contracts::ArtifactInspection& inspection_;
  /// Caches normalized split paths up to the artifact split limit.
  std::array<std::filesystem::path, contracts::kArtifactSplitCapacity> paths_{};
  /// Skips repeated path and uniqueness checks after successful validation.
  bool validated_ = false;
};

/// Detects a keypoint model paired with a split lacking joint data.
bool missing_joint_schemas(const contracts::ModelSelection& model,
                           const contracts::ArtifactSplitFact& split) noexcept {
  return model.task == backend::models::rfdetr::ModelTask::Keypoints && !split.has_keypoints;
}

/// Rejects stale selections, inspection devices and custom paths against current workflow settings.
[[nodiscard]] std::expected<void, ComputeIntentMaterializer::Refusal> require_model(
    const mmltk::controller::contracts::GuiSettingsState& settings,
    const mmltk::controller::contracts::FeatureId workflow,
    const mmltk::controller::contracts::ModelSelection& model) noexcept {
  const auto current = ComputeIntentMaterializer::ModelInputFor(settings, workflow);
  if (!current)
    return std::unexpected(current.error());
  if (!model.valid() || model.key != current->key ||
      model.inspection_device != current->inspection_device ||
      (model.key.source == mmltk::controller::contracts::ModelSelectionSource::Custom &&
       model.artifact != current->artifact))
    return std::unexpected(refused("model selection does not match current workflow settings"));
  return {};
}
}  // namespace

backend::models::rfdetr::ModelArtifactRequest ComputeIntentMaterializer::ModelArtifact(
    const contracts::ModelSelectionKey& key, const std::filesystem::path& path) {
  backend::models::rfdetr::ModelArtifactRequest request{
    .class_layout_path = key.class_layout_path,
    .preset_name = key.preset,
    .resolution = static_cast<int>(key.resolution)};
  if (key.input == contracts::ModelArtifactInputKind::None)
    throw std::invalid_argument("Select a pretrained model or artifact");
  backend::models::rfdetr::visit_inference_inputs([&]<auto Kind, auto Path>() {
    if (key.input == contracts::model_input_kind(Kind))
      request.*Path = path;
  });
  return request;
}

std::expected<contracts::ModelSettingsProjection, ComputeIntentMaterializer::Refusal>
ComputeIntentMaterializer::ModelInputFor(
    const mmltk::controller::contracts::GuiSettingsState& settings,
    const mmltk::controller::contracts::FeatureId workflow) noexcept {
  if (!mmltk::controller::contracts::gui_settings_valid(settings))
    return std::unexpected(refused("invalid settings"));
  if (mmltk::controller::contracts::valid_feature(workflow) &&
      !mmltk::controller::contracts::model_selection_workflow_supported(workflow))
    return std::unexpected(refused("workflow does not support model selection"));
  auto projection = mmltk::controller::contracts::model_settings_projection(settings, workflow);
  if (!projection || !projection->compatible)
    return std::unexpected(refused("model selection is incomplete"));
  if (projection->key.source == contracts::ModelSelectionSource::Custom) {
    if (projection->artifact.empty() ||
        projection->artifact.size() > contracts::kModelArtifactCapacity)
      return std::unexpected(refused("custom model artifact is unavailable"));
  } else {
    projection->artifact.clear();
  }
  if (!projection->key.valid())
    return std::unexpected(refused("model selection key is invalid"));
  return std::move(*projection);
}

std::expected<mmltk::backend::models::rfdetr::TrainRequest, ComputeIntentMaterializer::Refusal>
ComputeIntentMaterializer::LocalTrain(
    const mmltk::controller::contracts::GuiSettingsState& settings,
    const mmltk::controller::contracts::ArtifactInspection& artifact,
    const mmltk::controller::contracts::ModelSelection& model) noexcept {
  auto request = settings.workflows.train.request;
  // A saved workspace may still contain a post-training export. Desktop exports
  // are explicit actions on the Export page, including after Resume.
  request.deployment.reset();
  if (request.from_scratch && (!request.weights_path.empty() || !request.resume_path.empty() ||
                               !request.class_layout_path.empty()))
    return std::unexpected(
        refused("scratch training cannot use detector, Resume or class-layout inputs"));
  request.output_dir = settings.workflows.train.output_root();
  const auto selected =
      require_model(settings, mmltk::controller::contracts::FeatureId::Train, model);
  if (!selected)
    return std::unexpected(selected.error());
  ArtifactSplits splits(artifact);
  const auto training =
      splits.Select(request.train_compiled_path, "training artifact is unavailable");
  if (!training)
    return std::unexpected(training.error());
  if (missing_joint_schemas(model, **training))
    return std::unexpected(
        refused("Keypoint training requires a dataset with class joint schemas"));
  if (model.training_config) {
    if (const auto error = mmltk::backend::models::rfdetr::training_supervision_admission_error(
            model.task, model.training_config->dec_layers, request.training_supervision))
      return std::unexpected(refused(*error));
  }
  const auto validation =
      splits.Select(request.val_compiled_path, "validation artifact is unavailable");
  if (!validation)
    return std::unexpected(validation.error());
  if ((*training)->class_names != (*validation)->class_names)
    return std::unexpected(refused("training and validation class order differs"));
  request.train_compiled_path = (*training)->path;
  if (request.resume_path.empty()) {
    request.weights_path =
        request.from_scratch ? std::filesystem::path{} : std::filesystem::path{model.artifact};
    request.encoder_weights_path =
        request.from_scratch ? std::filesystem::path{model.artifact} : std::filesystem::path{};
  } else {
    if (request.resume_path != model.artifact)
      return std::unexpected(
          refused("prepared training model does not match the selected resume checkpoint"));
    mmltk::backend::models::rfdetr::normalize_train_resume_request(request, request.resume_path);
  }
  request.val_compiled_path = (*validation)->path;
  if (request.test_compiled_path.empty()) {
    request.test_compiled_path.clear();
  } else {
    const auto test = splits.Select(request.test_compiled_path, "test artifact is unavailable");
    if (!test)
      return std::unexpected(test.error());
    if ((*training)->class_names != (*test)->class_names)
      return std::unexpected(refused("training and test class order differs"));
    request.test_compiled_path = (*test)->path;
  }
  // CLEANUP-IGNORE: This Train validator/return and the following Validation declaration resemble an unrelated Export/Predict boundary.
  try {
    mmltk::backend::models::rfdetr::validate_train_request(request);
  } catch (const std::exception& error) {
    return std::unexpected(refused(error.what()));
  }
  // CLEANUP-IGNORE: Local training returns its fully validated multi-split request; export returns a distinct model
  // export run below.
  return request;
}

// CLEANUP-IGNORE: Validation materialization is a direct typed workflow boundary; sharing its orchestration with
// training or prediction would require an erased or detector-only generic request builder.
ComputeIntentMaterializer::ValidationMaterialization ComputeIntentMaterializer::Validation(
    const mmltk::controller::contracts::GuiSettingsState& settings,
    const mmltk::controller::contracts::ArtifactInspection& artifact,
    const mmltk::controller::contracts::ModelSelection& model) noexcept {
  auto request = settings.workflows.validate.request;
  request.report_json_path = "report.json";
  const auto selected =
      require_model(settings, mmltk::controller::contracts::FeatureId::Validate, model);
  if (!selected)
    return std::unexpected(selected.error());
  const auto compiled = ArtifactSplits(artifact).Select(
      mmltk::controller::contracts::resolve_validation_source(settings),
      "selected validation artifact is unavailable");
  if (!compiled)
    return std::unexpected(compiled.error());
  if (missing_joint_schemas(model, **compiled))
    return std::unexpected(
        refused("Keypoint validation requires a dataset with class joint schemas"));
  request.compiled_path = (*compiled)->path;
  static_cast<backend::models::rfdetr::ModelArtifactRequest&>(request) =
      ModelArtifact(model.key, model.artifact);
  request.save_engine_path.clear();
  request.source_dir.clear();
  request.recompile = false;
  request.eval_order = backend::models::rfdetr::inference_backend_spelling(
      request.deployment ? request.deployment_backend : request.single_input_kind());
  request.compile_cuda_device_id = request.device_id;
  return request;
}

ComputeIntentMaterializer::ExportMaterialization ComputeIntentMaterializer::Export(
    const mmltk::controller::contracts::GuiSettingsState& settings,
    const mmltk::controller::contracts::ModelSelection& model) noexcept {
  const auto selected =
      require_model(settings, mmltk::controller::contracts::FeatureId::Export, model);
  if (!selected)
    return std::unexpected(selected.error());
  const auto& state = settings.workflows.export_state;
  if (const auto error = export_format_refusal(state))
    return std::unexpected(refused(error));
  ExportRunRequest run{.export_onnx = state.export_onnx, .build_tensorrt = state.build_tensorrt};
  auto& request = run.onnx;
  // Admission owns every model input. Project only the non-artifact request options.
  frameworks::reflection::visit_owned_record_fields<backend::models::rfdetr::ExportOnnxRequest>(
      [&]<class Owner, class Target>(const auto&) {
        if constexpr (!std::same_as<Owner, backend::models::rfdetr::ModelArtifactRequest>) {
          /// Identifies the matching export setting for a reflected non-artifact request field.
          using Field = frameworks::reflection::matching_record_field_t<contracts::ExportViewState,
                                                                        Target::pointer>;
          if constexpr (!std::same_as<Field, void>)
            request.*Target::pointer = state.*Field::pointer;
        }
      });
  static_cast<backend::models::rfdetr::ModelArtifactRequest&>(request) =
      ModelArtifact(model.key, model.artifact);
  request.output_path = run.onnx_path();
  try {
    mmltk::backend::models::rfdetr::validate_export_onnx_request(request);
  } catch (const std::exception& error) {
    return std::unexpected(refused(error.what()));
  }
  return run;
}

// CLEANUP-IGNORE: Prediction materialization owns source selection and prediction-only request fields after the shared
// model and artifact primitives have validated their inputs.
ComputeIntentMaterializer::PredictionMaterialization ComputeIntentMaterializer::Predict(
    const mmltk::controller::contracts::GuiSettingsState& settings,
    const mmltk::controller::contracts::ArtifactInspection& artifact,
    const mmltk::controller::contracts::ModelSelection& model) noexcept {
  const auto selected =
      require_model(settings, mmltk::controller::contracts::FeatureId::Predict, model);
  if (!selected)
    return std::unexpected(selected.error());
  auto request = settings.workflows.predict.request;
  request.compiled_path.clear();
  request.image_inputs.clear();
  request.video_path.clear();
  static_cast<backend::models::rfdetr::ModelArtifactRequest&>(request) =
      ModelArtifact(model.key, model.artifact);
  if (!request.deployment)
    request.backend.reset();
  request.batch_size = contracts::kGuiPredictionBatchSize;
  const auto& source = settings.workflows.predict.source;
  if (const auto member = contracts::prediction_source_member(source.kind)) {
    const auto& path = source.*member;
    request.output_path = source.kind != contracts::SourceKind::VideoFile &&
                                  settings.workflows.predict.write_report_json
                              ? "predictions.json"
                              : "";
    switch (source.kind) {
      case contracts::SourceKind::CompiledDataset: {
        const auto compiled =
            ArtifactSplits(artifact).Select(path, "prediction dataset artifact is unavailable");
        if (!compiled)
          return std::unexpected(compiled.error());
        request.source_kind = backend::models::rfdetr::PredictSourceKind::CompiledDataset;
        request.compiled_path = (*compiled)->path;
        return request;
      }
      case contracts::SourceKind::SingleImage:
        if (path.empty())
          return std::unexpected(refused("prediction image is unavailable"));
        request.source_kind = backend::models::rfdetr::PredictSourceKind::ImageFiles;
        request.image_inputs.push_back(
            {.image_path = path,
             .source_name = std::filesystem::path{path}.filename().string(),
             .image_id = 0});
        return request;
      case contracts::SourceKind::VideoFile:
        if (path.empty())
          return std::unexpected(refused("prediction video is unavailable"));
        request.source_kind = backend::models::rfdetr::PredictSourceKind::VideoFile;
        request.video_path = path;
        return request;
      default:
        break;
    }
  }
  return std::unexpected(refused("select a compiled dataset, image, or local video file"));
}
}  // namespace mmltk::controller::subsystems::system
