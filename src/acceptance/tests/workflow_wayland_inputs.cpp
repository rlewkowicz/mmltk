#include "backend/ml/torch/tests/catch_support.h"
#include "workflow_wayland_inputs.h"
#include "test_support/filesystem_test_utils.hpp"
#include "frameworks/serialization/reflected_json.h"
#include "common/io/file_digest.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <cstdio>
#include <stdexcept>
#include <string>
#include <utility>
#include <c10/cuda/CUDAGuard.h>
#include "backend/ml/cuda/torch_autocast_scope.h"
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/data/compiler/dataset_compiler.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "backend/models/rfdetr/core/model.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/execution_precision.h"
#include "backend/models/rfdetr/inference/prediction/prediction_capacity.h"
#include "backend/models/rfdetr/training/tests/model_state_fixture.h"
#include "backend/models/rfdetr/training/checkpoint.h"
#include "backend/models/rfdetr/training/tests/encoder_training_fixture.h"
#include "backend/models/rfdetr/training/checkpoint/detail/training_session_checkpoint.h"
#include "backend/models/rfdetr/training/checkpoint/detail/training_snapshot.h"
#include "backend/models/rfdetr/training/checkpoint/detail/training_artifact.h"
#include "backend/models/rfdetr/core/artifacts/encoder_pretraining.h"
#include "controller/contracts/settings/gui_settings.h"
#include "backend/models/rfdetr/core/keypoints/keypoint_prediction.h"
#include "backend/models/rfdetr/core/keypoint_layout.h"
import mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
import mmltk.backend.models.rfdetr.core.dataset_limit_resolution;

namespace mmltk::testsupport {
namespace data = mmltk::backend::data;
namespace rfdetr = mmltk::backend::models::rfdetr;
namespace contracts = mmltk::controller::contracts;

namespace {
void require_published_session(const std::filesystem::path& root,
                               const std::filesystem::path& checkpoint) {
  contracts::GuiSettingsState persisted;
  REQUIRE(contracts::load_gui_settings_file((root / ".mmltk-data/gui.json").string(), persisted));
  REQUIRE_FALSE(persisted.workflows.train.request.from_scratch);
  REQUIRE(persisted.workflows.train.request.encoder_weights_path.empty());
  REQUIRE(persisted.workflows.train.request.weights_path == checkpoint);
  REQUIRE(persisted.workflows.train.request.resume_path == checkpoint);
}

rfdetr::TrainingRun read_workflow_run(const std::filesystem::path& directory) {
  const auto manifest = directory / "run.json";
  const auto bytes = std::filesystem::file_size(manifest);
  if (bytes > rfdetr::kTrainingManifestBytes)
    throw std::runtime_error("workflow training manifest exceeds its native budget");
  std::ifstream stream(manifest, std::ios::binary);
  std::string text(static_cast<std::size_t>(bytes), '\0');
  if (!stream.read(text.data(), static_cast<std::streamsize>(text.size())))
    throw std::runtime_error("workflow training manifest read failed");
  return rfdetr::decode_training_run_json(text);
}

struct ScratchRun {
  std::filesystem::path output;
  rfdetr::TrainingSessionAdmission session;
  rfdetr::TrainingRun run;
};

ScratchRun read_scratch_run(const std::filesystem::path& root,
                            const std::filesystem::path& checkpoint,
                            const std::filesystem::path& output) {
  const auto path = canonical_fixture_path(root, checkpoint);
  const auto directory = canonical_fixture_path(root, output);
  REQUIRE(path);
  REQUIRE(directory);
  ScratchRun saved{*directory, rfdetr::TrainingSessionAdmission(*path),
                   read_workflow_run(*directory)};
  // The saved configuration retains initialization lineage across Resume.
  REQUIRE(saved.run.configuration.from_scratch);
  REQUIRE(saved.run.original_weights.empty());
  REQUIRE(saved.run.configuration.weights_path.empty());
  REQUIRE(saved.run.configuration.resume_path.empty());
  REQUIRE(saved.session.manifest().request.from_scratch);
  REQUIRE(saved.session.manifest().request.encoder_weights_path.empty());
  REQUIRE(saved.run.encoder_pretraining == saved.session.model(0).metadata.encoder_pretraining);
  require_published_session(root, *path);
  return saved;
}

rfdetr::NativeRfDetrConfig workflow_model_config(const data::catalog::ClassCatalog& catalog,
                                                 rfdetr::ModelTask task) {
  auto config = rfdetr::native_config_from_preset(rfdetr::model_presets().front());
  config.resolution = 64;
  config.num_classes = static_cast<int>(catalog.size()) + 1;
  config.num_queries = 6;
  config.num_select = 6;
  config.task = task;
  if (task == rfdetr::ModelTask::Keypoints) {
    config.keypoint_head = rfdetr::KeypointHeadKind::GroupPose;
    config.projector = rfdetr::ProjectorKind::DualKeypointOnly;
    config.keypoints_per_class = rfdetr::native_training_keypoint_counts(catalog);
    config.keypoint_l1_loss_coef = config.keypoint_findable_loss_coef =
        config.keypoint_visible_loss_coef = config.keypoint_nll_loss_coef = 1;
  }
  return config;
}

void prepare_caption_model(rfdetr::NativeRfDetrModel& model,
                           const data::catalog::ClassCatalog& catalog) {
  // Keep the real native detector and its six queries. Its fixture checkpoint
  // must put Det captions over the synthetic GT boxes, not depend on randomly
  // initialized proposal scores or geometry. Training can still update it.
  const auto& config = model.config();
  if (!config.bbox_reparam || !config.lite_refpoint_refine)
    throw std::logic_error("caption fixture requires reparameterized single-step box refinement");
  const c10::cuda::CUDAGuard device(0);
  const torch::NoGradGuard no_grad;
  const mmltk::backend::ml::cuda::TorchAutocastScope precision(false, at::kFloat);
  model.to(torch::Device(torch::kCUDA, 0));
  model.eval();
  auto parameters = model.named_parameters();
  for (const auto& parameter : parameters) {
    const auto& name = parameter.key();
    if (name.starts_with("transformer.enc_out_class_embed.") ||
        (name.starts_with("transformer.enc_out_bbox_embed.") &&
         name.find(".layers.2.") != std::string::npos))
      parameter.value().zero_();
  }
  const auto longest =
      std::ranges::max_element(catalog.names(), {}, [](const auto& name) { return name.size(); });
  const auto category = catalog.resolve(*longest).value();
  parameters["class_embed.weight"].zero_();
  parameters["class_embed.bias"].fill_(-8.0);
  parameters["class_embed.bias"][category].fill_(8.0);
  // Read the model's actual selected proposals instead of mirroring its feature
  // pyramid, proposal ordering, or top-k implementation in this fixture.
  const auto options = torch::TensorOptions().device(torch::kCUDA).dtype(torch::kFloat);
  const rfdetr::NestedTensor batch{
    torch::zeros({2, 3, config.resolution, config.resolution}, options),
    torch::zeros({2, config.resolution, config.resolution}, options.dtype(torch::kBool))};
  const auto proposals = model.forward(batch, false).main.pred_boxes[0];
  const auto extent = proposals.narrow(1, 2, 2);
  const auto correction =
      torch::cat({(0.5 - proposals.narrow(1, 0, 2)) / extent, torch::log(0.5 / extent)}, 1);
  parameters["refpoint_embed.weight"]
      .view({-1, config.num_queries, 4})
      .copy_(correction.unsqueeze(0));
  const auto boxes = model.forward(batch, false).main.pred_boxes;
  if (!torch::allclose(boxes, torch::full_like(boxes, 0.5), 1e-5, 1e-5))
    throw std::runtime_error("caption fixture did not produce its overlapping normalized boxes");
  model.to(torch::kCPU);
}
}  // namespace

nlohmann::json WorkflowWaylandInputs::ConfigureSelection(contracts::GuiSettingsState& settings,
                                                         const std::filesystem::path& checkpoint,
                                                         unsigned crops) {
  if (crops != 1 && crops != 3)
    throw std::invalid_argument("selector fixture requires one or three placements");
  const auto admitted = rfdetr::resolve_model_state(checkpoint, {}, 0);
  const auto& config = admitted.artifacts.config;
  auto& live = settings.workflows.live;
  live.model_source = contracts::ModelSelectionSource::Custom;
  live.model_input = contracts::ModelArtifactInputKind::Weights;
  live.engine = rfdetr::InferenceArtifactKind::Weights;
  live.enable_model = true;
  live.request.weights_path = checkpoint;
  live.request.preset_name = config.preset_name;
  live.request.resolution = config.resolution;
  namespace media = backend::media::live;
  live.capture_regions = crops == 3
                             ? std::vector<media::LiveCropPlacement>{{0, 0, {256, 256}},
                                                                     {-256, 0, {256, 256}},
                                                                     {256, 0, {256, 256}}}
                             : std::vector{media::LiveCropPlacement{0, 0, media::kDefaultLiveCrop}};
  const auto& proof = *admitted.model_state.class_artifact;
  const auto digest = [](const auto& value) -> nlohmann::json {
    return value ? nlohmann::json(common::io::sha256_hex(*value)) : nlohmann::json(nullptr);
  };
  const rfdetr::RfdetrRuntimeLaneOptions lane;
  const auto precision =
      rfdetr::resolve_cuda_precision(lane.native_precision, live.request.device_id);
  const auto limit =
      rfdetr::PredictionCapacity::Resolve(
          lane.maximum_detections, 1, config.num_queries, config.num_classes, config.resolution,
          config.resolution, false,
          rfdetr::ResolvedClassLayout(admitted.artifacts.class_layout).eligible_count())
          .candidates;
  return {{"precision", frameworks::reflection::enum_name(lane.native_precision)},
          {"score_scalar", c10::toString(precision)},
          {"input_scalar", c10::toString(precision == at::kHalf ? at::kHalf : at::kFloat)},
          {"selected", limit},
          {"preset", config.preset_name},
          {"resolution", config.resolution},
          {"queries", config.num_queries},
          {"classes", config.num_classes},
          {"masks", config.has_masks()},
          {"keypoints", config.has_keypoints()},
          {"provider", rfdetr::inference_backend_spelling(live.engine)},
          {"artifact_sha256", common::io::sha256_hex(proof.file()->sha256)},
          {"descriptor_sha256", digest(proof.descriptor_digest())},
          {"companion_sha256", digest(proof.companion_digest())}};
}

void WorkflowWaylandInputs::WriteSelectionCheckpoint(const std::filesystem::path& path) {
  std::vector<std::string> names;
  for (unsigned i = 0; i < 90; ++i)
    names.push_back("category-" + std::to_string(i));
  const data::catalog::ClassCatalog catalog{std::move(names)};
  auto config = rfdetr::native_config_from_preset(rfdetr::model_presets().front());
  config.num_classes = static_cast<int>(catalog.size()) + 1;
  config.num_queries = 300;
  config.num_select = 300;
  config.task = rfdetr::ModelTask::Detection;
  rfdetr::NativeRfDetrModel model{config, rfdetr::native_training_class_layout(catalog)};
  const torch::NoGradGuard no_grad;
  model.named_parameters()["class_embed.bias"][0].fill_(4.0);
  rfdetr::DecodedNativeModelState checkpoint;
  checkpoint.metadata = rfdetr::testsupport::model_checkpoint_metadata(
      model, "wayland-selection-fixture", path.string());
  checkpoint.replace_entries(rfdetr::testsupport::clone_normalized_model_state(model));
  rfdetr::save_native_checkpoint(path, checkpoint);
}

WorkflowWaylandInputs::WorkflowWaylandInputs(const std::filesystem::path& root, bool keypoints)
    // Keep real work outstanding across the trainer's one-second live-progress
    // publication interval, rather than observing only epoch-boundary records.
    : fixture_{.root_dir = root.string(),
               .split = "train",
               .width = 128,
               .height = 64,
               .num_images = 256,
               .background_images = 0,
               .pixel_evidence = true},
      weights_(root / checkpoint_filename),
      video_(root / "workflow.y4m"),
      keypoints_(keypoints) {
  if (keypoints_) {
    fixture_.num_images = 8;
    data::testsupport::create_keypoint_dataset(fixture_);
  } else
    data::testsupport::create_synthetic_dataset(fixture_);
  const auto compile_fixture = [](const data::testsupport::FixtureSpec& fixture) {
    const auto plan =
        data::DatasetCompiler::prepare({.source_dir = data::testsupport::dataset_dir(fixture),
                                        .output_dir = data::testsupport::compiled_dir(fixture),
                                        .split = fixture.split,
                                        .target_width = 64,
                                        .target_height = 64,
                                        .worker_cpus = {}},
                                       {fixture.split});
    data::DatasetCompiler::compile(plan, 0U);
    return data::testsupport::compiled_bin_path(fixture);
  };
  validation_ = compile_fixture(fixture_);
  if (!keypoints_) {
    // Keep native validation work outstanding while the real browser selects a
    // partial gallery and draws its detail. The 256-image training fixture can
    // finish validation within that input/render handoff on the admitted GPUs.
    auto progressive = fixture_;
    progressive.root_dir = (root / "progressive-validation").string();
    progressive.num_images = 4096;
    data::testsupport::create_synthetic_dataset(progressive);
    validation_ = compile_fixture(progressive);
  }
  const auto compiled = data::CompiledDataset::open(data::testsupport::compiled_bin_path(fixture_));
  const auto config =
      workflow_model_config(*compiled.class_catalog(), keypoints_ ? rfdetr::ModelTask::Keypoints
                                                                  : rfdetr::ModelTask::Detection);
  rfdetr::NativeRfDetrModel model{config,
                                  rfdetr::native_training_class_layout(*compiled.class_catalog())};
  prepare_caption_model(model, *compiled.class_catalog());
  if (keypoints_) {
    const torch::NoGradGuard no_grad;
    auto parameters = model.named_parameters();
    rfdetr::KeypointPredictionPacket::select<^^rfdetr::KeypointPrediction::findable_logit>(
        parameters["keypoint_embed.layers.2.bias"], 0)
        .fill_(8);
    rfdetr::KeypointPredictionPacket::select<^^rfdetr::KeypointPrediction::visible_logit>(
        parameters["keypoint_embed.layers.2.bias"], 0)
        .fill_(8);
  }
  rfdetr::DecodedNativeModelState checkpoint;
  checkpoint.metadata = rfdetr::testsupport::model_checkpoint_metadata(
      model, "wayland-workflow-fixture", weights_.string());
  checkpoint.replace_entries(rfdetr::testsupport::clone_normalized_model_state(model));
  rfdetr::save_native_checkpoint(weights_, checkpoint);
  if (keypoints_) {
    const torch::NoGradGuard no_grad;
    auto parameters = model.named_parameters();
    // Deltas scale by proposal width. Move joints within the source image so
    // the restart proves both changed model outputs and visible native pixels.
    rfdetr::KeypointPredictionPacket::select<^^rfdetr::KeypointPrediction::x>(
        parameters["keypoint_embed.layers.2.bias"], 0)
        .add_(0.25);
    const auto export_variant = [&](const char* name, const rfdetr::NativeRfDetrModel& variant) {
      rfdetr::ExportOnnxRequest request;
      request.weights_path = root / (std::string{name} + ".pt");
      checkpoint.metadata = rfdetr::testsupport::model_checkpoint_metadata(
          variant, "wayland-workflow-fixture", request.weights_path.string());
      checkpoint.replace_entries(rfdetr::testsupport::clone_normalized_model_state(variant));
      rfdetr::save_native_checkpoint(request.weights_path, checkpoint);
      request.output_path = root / (std::string{name} + ".onnx");
      request.preset_name = config.preset_name;
      request.resolution = config.resolution;
      rfdetr::export_onnx(request);
      return request.output_path;
    };
    alternate_ = export_variant("alternate", model);
    // No foreground output slots means a genuinely empty semantic product at
    // every candidate limit, independent of display confidence filtering.
    const data::catalog::ClassCatalog empty_catalog;
    rfdetr::NativeRfDetrModel empty_model{
      workflow_model_config(empty_catalog, rfdetr::ModelTask::Detection),
      rfdetr::native_training_class_layout(empty_catalog)};
    empty_ = export_variant("background", empty_model);
  }
  std::ofstream video{video_, std::ios::binary};
  video.exceptions(std::ios::badbit | std::ios::failbit);
  video << "YUV4MPEG2 W64 H64 F2:1 Ip A1:1 C420jpeg\n";
  std::array<char, 64U * 64U * 3U / 2U> pixels;
  pixels.fill(static_cast<char>(128));
  for (int frame = 0; frame < 12; ++frame) {
    std::fill_n(pixels.begin(), 64U * 64U, static_cast<char>(32 + frame * 16));
    video << "FRAME\n";
    video.write(pixels.data(), static_cast<std::streamsize>(pixels.size()));
  }
  video.close();
}

std::filesystem::path WorkflowWaylandInputs::mask_weights(
    const std::filesystem::path& directory) const {
  const auto compiled = data::CompiledDataset::open(data::testsupport::compiled_bin_path(fixture_));
  const auto& catalog = *compiled.class_catalog();
  const auto config = workflow_model_config(catalog, rfdetr::ModelTask::Segmentation);
  rfdetr::NativeRfDetrModel model{config, rfdetr::native_training_class_layout(catalog)};
  prepare_caption_model(model, catalog);
  // Force class zero (red) and a positive compact mask at every pixel. This
  // fixture gives the external canvas probe a reference independent of labels.
  const torch::NoGradGuard no_grad;
  auto parameters = model.named_parameters();
  parameters["class_embed.bias"].fill_(-8);
  parameters["class_embed.bias"][0].fill_(8);
  for (const auto& parameter : parameters)
    if (parameter.key().starts_with("segmentation_head."))
      parameter.value().zero_();
  parameters["segmentation_head.bias"].fill_(8);
  const auto path = directory / "uniform-mask.pt";
  rfdetr::DecodedNativeModelState checkpoint;
  checkpoint.metadata =
      rfdetr::testsupport::model_checkpoint_metadata(model, "wayland-mask-fixture", path.string());
  checkpoint.replace_entries(rfdetr::testsupport::clone_normalized_model_state(model));
  rfdetr::save_native_checkpoint(path, checkpoint);
  return path;
}

void WorkflowWaylandInputs::Configure(contracts::GuiSettingsState& settings,
                                      const std::filesystem::path& output) const {
  const auto compiled = data::testsupport::compiled_bin_path(fixture_);
  auto& train = settings.workflows.train;
  train.model_source = contracts::ModelSelectionSource::Custom;
  train.model_input = contracts::ModelArtifactInputKind::Weights;
  train.use_compiled_directory_defaults = false;
  train.request.weights_path = weights_;
  // The browser runs from the session output root. Exercise relative admission
  // while retaining a distinct spelling for the validation input.
  train.request.train_compiled_path =
      std::filesystem::absolute(compiled).lexically_relative(std::filesystem::absolute(output));
  train.request.val_compiled_path = std::filesystem::path(".") / train.request.train_compiled_path;
  train.output.automatic = false;
  train.output.directory = (output / "training").string();
  std::filesystem::create_directories(train.output.directory);
  train.request.resolution = 64;
  train.request.num_queries = 6;
  train.request.eval_max_dets = 6;
  // The ordinary workflow has 256 eligible images. Its training tail is excluded,
  // while validation includes all eligible images and uses a different total.
  if (!keypoints_)
    train.request.use_ema = true;
  train.request.batch_size = keypoints_ ? 2 : 3;
  train.request.val_batch_size = 2;
  train.request.epochs = keypoints_ ? 1 : 8;
  train.request.workers = 2;
  train.request.lanes = 1;
  train.request.freeze_encoder = true;
  train.request.gpu_augmentation.enabled = false;
  train.request.source_transfer = mmltk::backend::data::SourceTransfer::H2d;
  train.request.compilation_mode = rfdetr::CompilationMode::kNone;
  auto& validate = settings.workflows.validate;
  validate.model_source = contracts::ModelSelectionSource::Custom;
  validate.model_input = contracts::ModelArtifactInputKind::Weights;
  validate.request.weights_path = weights_;
  validate.request.compiled_path = validation_;
  validate.request.resolution = 64;
  validate.request.batch_size = 2;
  // Match the calibrated native fixture's proposal selection and coordinates.
  validate.request.precision = mmltk::backend::models::rfdetr::ComputePrecision::Float32;
  validate.request.source_transfer = mmltk::backend::data::SourceTransfer::H2d;
  validate.output = {.automatic = false, .directory = (output / "validation").string()};
  auto& export_state = settings.workflows.export_state;
  export_state.model_source = contracts::ModelSelectionSource::Custom;
  export_state.model_input = contracts::ModelArtifactInputKind::Weights;
  export_state.weights_path = weights_;
  export_state.model_resolution = 64;
  export_state.build_tensorrt = false;
  export_state.output = {.automatic = false, .directory = (output / "export").string()};
  auto& predict = settings.workflows.predict;
  predict.model_source = contracts::ModelSelectionSource::Custom;
  predict.model_input = contracts::ModelArtifactInputKind::Weights;
  predict.request.weights_path = weights_;
  predict.request.resolution = 64;
  predict.request.threshold = 0.0F;
  predict.request.source_transfer = mmltk::backend::data::SourceTransfer::H2d;
  predict.request.compilation_mode = rfdetr::CompilationMode::kNone;
  predict.output = {.automatic = false, .directory = (output / "prediction").string()};
  predict.source.kind = contracts::SourceKind::CompiledDataset;
  predict.source.compiled_path = compiled;
  predict.source.single_image_path =
      (std::filesystem::path{data::testsupport::dataset_dir(fixture_)} / fixture_.split /
       "000001.png")
          .string();
  predict.source.video_file_path = video_.string();
  if (keypoints_) {
    // The rendered mixed-precision choice must clear this floating profile before Export.
    export_state.deployment.maximum_batch_size = 2;
    // Validate the same custom weights with an explicit FP32 deployment. Predict and Live
    // then open the ONNX selected in Export with as-supplied precision.
    validate.request.deployment =
        rfdetr::DeploymentBuild{.precision = rfdetr::DeploymentPrecision::Float32, .batch_size = 2};
    validate.request.deployment_backend = rfdetr::InferenceArtifactKind::Onnx;
    train.dataset_source_dir = data::testsupport::dataset_dir(fixture_);
    train.compiled_dataset_dir = data::testsupport::compiled_dir(fixture_);
    settings.workflows.explore.dataset_source = contracts::ExploreDatasetSource::Train;
    settings.workflows.annotate.output_dir = (output / "annotations").string();
    predict.model_input = contracts::ModelArtifactInputKind::Onnx;
    predict.request.weights_path.clear();
    predict.request.onnx_path = output / "export" / "model.onnx";
    predict.request.precision = mmltk::backend::models::rfdetr::ComputePrecision::Float32;
    auto& live = settings.workflows.live;
    live.model_source = predict.model_source;
    live.model_input = predict.model_input;
    static_cast<rfdetr::ModelArtifactRequest&>(live.request) =
        static_cast<const rfdetr::ModelArtifactRequest&>(predict.request);
    static_cast<rfdetr::DeviceExecutionConfig&>(live.request) =
        static_cast<const rfdetr::DeviceExecutionConfig&>(predict.request);
    live.engine = rfdetr::InferenceArtifactKind::Onnx;
    live.display.confidence = 0.F;
  }
}

void WorkflowWaylandInputs::VerifyCatalogTraining(const std::filesystem::path& session_root,
                                                  const std::filesystem::path& output,
                                                  const std::filesystem::path& checkpoint,
                                                  std::string_view run_id,
                                                  std::string_view preset_name) const {
  if (!keypoints_)
    throw std::logic_error("catalog keypoint evidence requires its retained dataset fixture");
  const auto root = std::filesystem::canonical(session_root);
  const auto inside = [&](const std::filesystem::path& path) {
    const auto absolute = mmltk::testsupport::canonical_fixture_path(root, path);
    if (!absolute)
      throw std::runtime_error("catalog training artifact escaped its acceptance root");
    return *absolute;
  };
  const auto directory = inside(output), artifact = inside(checkpoint);
  const auto run = read_workflow_run(directory);
  const auto* preset = rfdetr::find_preset_catalog_entry(preset_name);
  if (!preset || preset->task != rfdetr::ModelTask::Keypoints || run.run_id != run_id ||
      run.configuration.preset_name != preset_name ||
      run.configuration.resolution != static_cast<int>(preset->resolution) ||
      run.configuration.epochs != 1 || !run.configuration.resume_path.empty() ||
      run.configuration.weights_path != run.original_weights || run.original_weights == weights_ ||
      std::filesystem::path(run.original_weights).filename() != preset->canonical_weight_filename)
    throw std::runtime_error(
        "catalog training did not operate the selected ordinary weights/configuration");
  const auto compiled =
      data::CompiledDataset::open(run.configuration.train_compiled_path.is_absolute()
                                      ? run.configuration.train_compiled_path
                                      : root / run.configuration.train_compiled_path);
  if (compiled.header().image_width != preset->resolution ||
      compiled.header().image_height != preset->resolution)
    throw std::runtime_error("catalog training input resolution differs from the selected model");
  const auto digest = mmltk::common::io::try_file_digests(run.original_weights, true);
  if (!digest || digest->md5 != preset->canonical_weight_md5)
    throw std::runtime_error("catalog training original weights lost their canonical hash");
  auto expected = rfdetr::native_config_from_preset(*preset);
  auto admitted =
      rfdetr::resolve_model_state(run.original_weights, preset_name, expected.resolution);
  rfdetr::require_checkpoint_model_topology(expected, admitted.model_state.metadata);
  digest->snapshot.RequireUnchanged(run.original_weights);
  const auto automatic_cap = static_cast<std::size_t>(admitted.artifacts.automatic_num_queries_cap);
  admitted.model_state.release_admission();
  const auto validation =
      data::CompiledDataset::open(run.configuration.val_compiled_path.is_absolute()
                                      ? run.configuration.val_compiled_path
                                      : root / run.configuration.val_compiled_path);
  if (!run.configuration.test_compiled_path.empty() ||
      validation.class_catalog()->record() != compiled.class_catalog()->record())
    throw std::runtime_error("catalog fixture split schemas differ");
  const auto largest = std::max(compiled.header().max_instances_per_image,
                                validation.header().max_instances_per_image);
  const auto queries =
      rfdetr::resolve_dataset_query_limit(largest, run.configuration.num_queries, automatic_cap);
  const auto& limits = run.execution.dataset_limits;
  if (limits.largest_max_instances != largest ||
      limits.automatic_num_queries_cap != automatic_cap ||
      limits.resolved_num_queries != queries.as_size || limits.automatic != queries.automatic)
    throw std::runtime_error("catalog training query admission differs from native dataset policy");
  const auto trained = rfdetr::decode_native_model_state(artifact);
  const auto config = rfdetr::checkpoint_configuration(trained.metadata);
  const auto layout = rfdetr::native_training_class_layout(*compiled.class_catalog());
  if (trained.metadata.class_layout != layout || run.class_layout != layout ||
      trained.metadata.source_path != run.original_weights)
    throw std::runtime_error(
        "completed checkpoint lost admitted dataset or original weights identity");
  rfdetr::KeypointTensorLayout(config.keypoints_per_class)
      .require_class_layout(rfdetr::ResolvedClassLayout(layout));
  // The native query and schema owners prove these transfer-derived dimensions.
  // Every other selected architecture member is compared by native reflection.
  expected.num_classes = static_cast<int>(layout.slots.size());
  expected.keypoints_per_class = config.keypoints_per_class;
  expected.num_queries = queries.as_int;
  expected.num_select = queries.as_int;
  rfdetr::require_checkpoint_model_topology(expected, trained.metadata);
  if (config.resolution != expected.resolution || config.preset_name != preset_name ||
      config.task != preset->task || config.num_queries != queries.as_int ||
      config.num_select != queries.as_int)
    throw std::runtime_error("completed checkpoint lost catalog model or admitted query identity");
}

WorkflowScratchInputs::WorkflowScratchInputs(const std::filesystem::path& root)
    : root_(std::filesystem::absolute(root)),
      fixture_{.root_dir = (root_ / "scratch-data").string(),
               .width = 40,
               .height = 40,
               .num_images = 64,
               .background_images = 0} {
  const auto evidence = rfdetr::testsupport::encoder_training_evidence();
  if (!evidence)
    throw std::runtime_error("scratch workflow requires explicit encoder evidence");
  data::testsupport::create_compiled_fixture(fixture_, false);
  const auto& asset = *rfdetr::find_encoder_pretraining_asset(
      rfdetr::find_preset_catalog_entry("rf-detr-atto")->backbone.kind);
  std::string identity(asset.source_repository);
  std::ranges::replace(identity, '/', '-');
  identity += '-' + std::string(asset.source_revision);
  source_ = root_ / ".cache/mmltk/weights/encoders" / identity / asset.filename;
  std::filesystem::create_directories(source_.parent_path());
  std::filesystem::create_symlink(
      *evidence / "assets" /
          (std::string(mmltk::frameworks::reflection::enum_name(asset.backbone)) + ".safetensors"),
      source_);
}

void WorkflowScratchInputs::Configure(contracts::GuiSettingsState& settings) {
  auto& train = settings.workflows.train;
  train.model_source = contracts::ModelSelectionSource::Canonical;
  train.model_input = contracts::ModelArtifactInputKind::Weights;
  train.use_compiled_directory_defaults = false;
  train.request.preset_name = "rf-detr-atto";
  train.request.resolution = fixture_.width;
  train.request.train_compiled_path = train.request.val_compiled_path =
      data::testsupport::compiled_bin_path(fixture_);
  train.request.test_compiled_path.clear();
  train.request.weights_path.clear();
  train.request.encoder_weights_path.clear();
  train.request.from_scratch = false;
  train.request.deployment =
      rfdetr::DeploymentBuild{.precision = rfdetr::DeploymentPrecision::Float16};
  train.request.num_queries = 8;
  train.request.batch_size = train.request.val_batch_size = 2;
  train.request.epochs = 3;
  train.request.workers = 4;
  train.request.lanes = 2;
  train.request.freeze_encoder = true;
  train.request.precision = mmltk::backend::models::rfdetr::ComputePrecision::Float32;
  train.request.fused_optimizer = train.request.progress_bar = false;
  train.request.gpu_augmentation.enabled = false;
  train.request.compilation_mode = rfdetr::CompilationMode::kNone;
  train.output = {.automatic = false, .directory = (root_ / "training").string()};
  std::filesystem::create_directories(train.output.directory);
}

void WorkflowScratchInputs::PrepareResume(const std::filesystem::path& encoder,
                                          const std::filesystem::path& checkpoint,
                                          const std::filesystem::path& output) {
  REQUIRE(encoder.lexically_normal() == source_.lexically_normal());
  const auto [checked_output, session, run] = read_scratch_run(root_, checkpoint, output);
  const auto& manifest = session.manifest();
  REQUIRE(run.configuration.encoder_weights_path.empty());
  REQUIRE(manifest.epoch > 0);
  REQUIRE(std::cmp_less(manifest.epoch, manifest.request.epochs));
  const auto& metadata = session.model(0).metadata;
  const auto config = rfdetr::checkpoint_configuration(metadata);
  const auto provenance = rfdetr::encoder_pretraining_provenance(
      *rfdetr::find_encoder_pretraining_asset(config.backbone.kind));
  REQUIRE(metadata.encoder_pretraining == provenance);
  REQUIRE(metadata.source_path.empty());
  const auto source = mmltk::common::io::try_file_digests(source_, false);
  REQUIRE(source);
  REQUIRE(mmltk::common::io::sha256_hex(source->sha256) == provenance.sha256);
  torch::manual_seed(static_cast<std::uint64_t>(manifest.request.seed));
  rfdetr::NativeRfDetrModel initial(config, metadata.class_layout);
  initial.initialize_training_supervision(static_cast<std::uint64_t>(manifest.request.seed));
  const auto fresh_head = initial.named_parameters(true)["class_embed.weight"].detach().clone();
  const auto loaded = rfdetr::initialize_encoder_pretraining(initial, source_);
  REQUIRE(torch::equal(initial.named_parameters(true)["class_embed.weight"], fresh_head));
  REQUIRE(loaded.provenance == provenance);
  initialization_ = rfdetr::native_state_fingerprint(rfdetr::collect_module_state(initial));
  REQUIRE(manifest.initialization == initialization_);
  source->snapshot.RequireUnchanged(source_);
  source_attempt_ = manifest.attempt_id;
  session_id_ = manifest.session_id;
  optimizer_steps_ = session.continuation(0).values.schedule.consumed_attempts;
  REQUIRE(optimizer_steps_ > 0);
  REQUIRE(std::filesystem::remove(source_));
  REQUIRE_FALSE(std::filesystem::exists(source_));
  std::filesystem::create_symlink(checked_output / manifest.models.front().path,
                                  root_ / "saved-model.pt");
  std::filesystem::create_directory_symlink(checked_output, root_ / "saved-output");
}

void WorkflowScratchInputs::VerifyResume(const std::filesystem::path& checkpoint,
                                         const std::filesystem::path& output) const {
  REQUIRE_FALSE(std::filesystem::exists(source_));
  const auto saved = read_scratch_run(root_, checkpoint, output);
  const auto& session = saved.session;
  const auto& manifest = session.manifest();
  const auto& run = saved.run;
  REQUIRE(manifest.initialization == initialization_);
  REQUIRE(manifest.session_id == session_id_);
  REQUIRE(manifest.attempt_id != source_attempt_);
  REQUIRE(std::cmp_equal(manifest.epoch, manifest.request.epochs));
  REQUIRE(session.continuation(0).values.schedule.consumed_attempts > optimizer_steps_);
  REQUIRE(run.source_checkpoint_attempt_id == source_attempt_);
  REQUIRE(run.resume_optimizer_step == optimizer_steps_);
  REQUIRE(run.encoder_pretraining);
}

WorkflowArtifactMutation::WorkflowArtifactMutation(const std::filesystem::path& root,
                                                   std::filesystem::path alternate,
                                                   std::filesystem::path empty)
    : artifact_(std::filesystem::absolute(root / "export" / "model.onnx").lexically_normal()),
      backup_(artifact_.string() + ".acceptance-retained"),
      alternate_(std::move(alternate)),
      empty_(std::move(empty)) {
}

WorkflowArtifactMutation::~WorkflowArtifactMutation() {
  Restore();
}

void WorkflowArtifactMutation::Restore() noexcept {
  if (!held_)
    return;
  std::error_code error;
  if (companion_) {
    std::filesystem::rename(backup_.string() + ".classes.json",
                            artifact_.string() + ".classes.json", error);
    if (error) {
      std::fprintf(stderr, "acceptance artifact companion restore failed: %s\n",
                   error.message().c_str());
      return;
    }
    companion_ = false;
    replacement_companion_ = false;
  } else if (replacement_companion_) {
    std::filesystem::remove(artifact_.string() + ".classes.json", error);
    if (error) {
      std::fprintf(stderr, "acceptance replacement companion removal failed: %s\n",
                   error.message().c_str());
      return;
    }
    replacement_companion_ = false;
  }
  std::filesystem::rename(backup_, artifact_, error);
  if (error) {
    std::fprintf(stderr, "acceptance artifact restore failed: %s\n", error.message().c_str());
    return;
  }
  held_ = false;
}

void WorkflowArtifactMutation::Apply(std::uint32_t index) {
  if (index != next_)
    throw std::logic_error("acceptance artifact mutation order");
  if (index == 1 || index == 3) {
    Restore();
    if (held_)
      throw std::runtime_error("acceptance artifact restore incomplete");
  } else if (index == 0 || index == 2 || index == 4) {
    if (held_ || !std::filesystem::is_regular_file(artifact_) || std::filesystem::exists(backup_))
      throw std::logic_error("acceptance exported artifact is unavailable");
    const bool has_companion = std::filesystem::exists(artifact_.string() + ".classes.json");
    std::filesystem::rename(artifact_, backup_);
    held_ = true;
    if (has_companion) {
      std::filesystem::rename(artifact_.string() + ".classes.json",
                              backup_.string() + ".classes.json");
      companion_ = true;
    }
    if (index != 0) {
      const auto& replacement = index == 2 ? alternate_ : empty_;
      std::filesystem::copy_file(replacement, artifact_);
      if (std::filesystem::exists(replacement.string() + ".classes.json")) {
        replacement_companion_ = true;
        std::filesystem::copy_file(replacement.string() + ".classes.json",
                                   artifact_.string() + ".classes.json");
      }
    }
  } else
    throw std::logic_error("unexpected acceptance artifact mutation");
  ++next_;
}
}  // namespace mmltk::testsupport
