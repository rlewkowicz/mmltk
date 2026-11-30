#include "src/controller/subsystems/system/tests/application_data_test_support.h"
#include "src/test_support/async_test_utils.hpp"
#include "src/test_support/filesystem_test_utils.hpp"
#include "src/controller/subsystems/system/model_system.h"
#include "src/controller/subsystems/system/compute_intent_materializer.h"
#include "src/controller/contracts/default_state.h"
#include "src/controller/contracts/model_selection.h"
#include "src/controller/services/settings/settings_system.h"
#include <atomic>
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/backend/models/rfdetr/core/tests/class_artifact_fixture.h"
#include "src/frameworks/serialization/serialization.h"
#include <array>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <cstdint>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <stop_token>
#include <string>
#include <utility>
#include <variant>
using namespace mmltk::controller::test_support;
namespace mmltk::controller {
namespace {
[[nodiscard]] contracts::ModelSelection export_model_selection(const contracts::GuiSettingsState& settings, const contracts::ModelArtifactInputKind input, std::string artifact) {
 auto projection = contracts::model_settings_projection(settings, contracts::FeatureId::Export);
 REQUIRE(projection);
 projection->key.source = contracts::ModelSelectionSource::Custom;
 projection->key.input = input;
 return {.key = std::move(projection->key), .artifact = std::move(artifact)};
}
[[nodiscard]] contracts::ModelSelection selected_model(const contracts::GuiSettingsState& settings, const contracts::FeatureId workflow) {
 const auto input = subsystems::system::ComputeIntentMaterializer::ModelInputFor(settings, workflow);
 REQUIRE(input);
 return {.key = input->key, .inspection_device = input->inspection_device, .artifact = input->custom_artifact};
}
TEST_CASE("Engine artifacts share one immutable destination across callers and repair damaged bundles", "[controller][model][artifacts]") {
 using Kind = backend::models::rfdetr::InferenceArtifactKind;
 const mmltk::testsupport::ScopedTempDir root("shared-engine-artifacts");
 services::ArtifactStore live(root.path() / "weights"), exporter(root.path() / "weights");
 std::atomic_uint builds{};
 const auto build = [&](const std::filesystem::path& path) {
  ++builds;
  mmltk::testsupport::write_text_file(path, "model bytes");
  mmltk::testsupport::write_text_file(path.string() + ".classes.json", "class layout");
 };
 auto first = std::async(std::launch::async, [&]{return live.prepared_engine("weights/config", Kind::Onnx, {}, build);});
 auto second = exporter.prepared_engine("weights/config", Kind::Onnx, {}, build);
 REQUIRE(first.get() == second);
 REQUIRE(builds == 1);
 const auto other = exporter.prepared_engine("other-weights/config", Kind::Onnx, {}, build);
 CHECK(other != second);
 CHECK(live.prepared_engine("weights/config", Kind::TensorRt, {}, build) != second);
 CHECK(builds == 3);
 for (const auto& damaged : {second, std::filesystem::path(second.string() + ".classes.json")}) {
  const auto previous = builds.load();
  mmltk::testsupport::write_text_file(damaged, "truncated");
  CHECK(live.prepared_engine("weights/config", Kind::Onnx, {}, build) == second);
  CHECK(builds == previous + 1);
 }
 std::stop_source cancelled;
 CHECK_THROWS(live.prepared_engine("cancel", Kind::TensorRt, cancelled.get_token(), [&](const auto& path) {
  build(path);
  cancelled.request_stop();
 }));
 const auto before_retry = builds.load();
 CHECK(std::filesystem::is_regular_file(exporter.prepared_engine("cancel", Kind::TensorRt, {}, build)));
 CHECK(builds == before_retry + 1);
}
TEST_CASE("scratch preparation admits only the matching encoder and provisional catalog facts", "[controller][model][encoder_pretraining]") {
 namespace r = mmltk::backend::models::rfdetr;
 class Assets final : public services::ArtifactWeightOperations {
 public:
  mutable std::size_t detectors = 0, encoders = 0;
  mutable r::BackboneKind selected{};
  std::optional<services::ArtifactWeightAsset> find(std::string_view) const override {
   ++detectors;
   throw std::runtime_error("detector acquisition is forbidden");
  }
  std::optional<services::ArtifactWeightAsset> find(r::BackboneKind kind) const override {
   ++encoders;
   selected = kind;
   return services::ArtifactWeightAsset{
    .filename = "model.safetensors",
    .url = "https://fixture.invalid/encoder",
    .digest_kind = services::ArtifactWeightDigest::Sha256,
    .digest = "ca978112ca1bbdcafac231b39a23dc4da786eff8147c4e72b9807785afee48bb",
    .file_bytes = 1,
    .cache_identity = "fixture",
    .encoder = kind
   };
  }
  void download(std::string_view, const std::filesystem::path& path, const services::ArtifactCancellationToken&, services::ArtifactWeightProgressObserver) const override {
   std::ofstream(path).put('a');
  }
 } assets;
 const mmltk::testsupport::ScopedTempDir root("scratch-model-selection");
 ArtifactModelRuntime runtime(services::ArtifactStore(root.path(), assets));
 for (const auto& preset : r::kPresetCatalog) {
  contracts::ModelSelectionKey key{
   .workflow = contracts::FeatureId::Train,
   .source = contracts::ModelSelectionSource::Canonical,
   .input = contracts::ModelArtifactInputKind::Weights,
   .preset = std::string(preset.preset_name),
   .resolution = preset.resolution,
   .from_scratch = true
  };
  const auto admitted = runtime.Acquire(key, {}, 0, {}, [](const auto&) {});
  CHECK(admitted.task == preset.task);
  REQUIRE(admitted.training_config);
  CHECK(admitted.training_config->num_classes == 0);
  CHECK(admitted.training_config->keypoints_per_class.empty());
  CHECK(admitted.training_capabilities == preset.training_capabilities);
  CHECK(admitted.class_layout.output_count == 0);
  CHECK(admitted.encoder_pretraining == r::encoder_pretraining_provenance(*r::find_encoder_pretraining_asset(preset.backbone.kind)));
  CHECK(assets.selected == preset.backbone.kind);
  CHECK(assets.detectors == 0);
  auto invalid = key;
  invalid.source = contracts::ModelSelectionSource::Custom;
  CHECK_FALSE(invalid.valid());
  invalid = key;
  invalid.workflow = contracts::FeatureId::Predict;
  CHECK_FALSE(invalid.valid());
  invalid = key;
  invalid.class_layout_path = "/detector.classes.json";
  CHECK_FALSE(invalid.valid());
  std::stop_source cancelled;
  cancelled.request_stop();
  const auto acquisitions = assets.encoders;
  CHECK_THROWS(runtime.Acquire(key, {}, 0, cancelled.get_token(), [](const auto&) {}));
  CHECK(assets.encoders == acquisitions);
 }
 contracts::ModelSelectionKey unknown{.input = contracts::ModelArtifactInputKind::Weights, .preset = "missing", .resolution = 64, .from_scratch = true};
 CHECK_THROWS_WITH(runtime.Acquire(unknown, {}, 0, {}, [](const auto&) {}), "unknown RF-DETR preset");
}
TEST_CASE("fresh scratch materialization keeps encoder and detector identities disjoint", "[controller][model][encoder_pretraining]") {
 using Materializer = subsystems::system::ComputeIntentMaterializer;
 auto settings = contracts::default_gui_settings_state();
 auto& train = settings.workflows.train;
 train.request.from_scratch = true;
 train.request.train_compiled_path = "/tmp/train.bin";
 train.request.val_compiled_path = "/tmp/val.bin";
 train.request.test_compiled_path.clear();
 train.model_source = contracts::ModelSelectionSource::Canonical;
 train.model_input = contracts::ModelArtifactInputKind::Weights;
 const auto key = Materializer::ModelInputFor(settings, contracts::FeatureId::Train);
 REQUIRE(key);
 CHECK(key->key.from_scratch);
 for (const auto workflow : {contracts::FeatureId::Validate, contracts::FeatureId::Predict, contracts::FeatureId::Export}) {
  const auto projection = contracts::model_settings_projection(settings, workflow);
  REQUIRE(projection);
  CHECK_FALSE(projection->key.from_scratch);
 }
 contracts::ModelSelection prepared{.key = key->key, .artifact = "/tmp/base.safetensors"};
 const contracts::ArtifactInspection data{.compatible = true, .splits = {split("/tmp/train.bin"), split("/tmp/val.bin")}, .detail = {}};
 const auto request = Materializer::LocalTrain(settings, data, prepared);
 REQUIRE(request);
 CHECK(request->from_scratch);
 CHECK(request->weights_path.empty());
 CHECK(request->encoder_weights_path == prepared.artifact);
 CHECK(request->resume_path.empty());
 for (auto* conflict : {&train.request.weights_path, &train.request.resume_path, &train.request.class_layout_path}) {
  *conflict = "/tmp/conflicting-detector";
  CHECK_FALSE(Materializer::LocalTrain(settings, data, prepared));
  conflict->clear();
 }
 train.request.from_scratch = false;
 CHECK_FALSE(Materializer::LocalTrain(settings, data, prepared));
 auto pretrained = prepared;
 pretrained.key.from_scratch = false;
 CHECK(Materializer::LocalTrain(settings, data, pretrained));
 train.request.from_scratch = true;
 CHECK_FALSE(Materializer::LocalTrain(settings, data, pretrained));
 train.request.preset_name = "rf-detr-small";
 CHECK_FALSE(Materializer::LocalTrain(settings, data, prepared));
}
TEST_CASE("Prepared model facts publish complete admitted custom names and task configuration", "[controller][model][boundary]") {
 namespace rfdetr = mmltk::backend::models::rfdetr;
 rfdetr::test_support::with_configuration_envelope([&](const rfdetr::NativeRfDetrConfig& config) {
  contracts::ModelUiState state;
  state.selection.key.source = contracts::ModelSelectionSource::Custom;
  state.selection.key.input = contracts::ModelArtifactInputKind::Weights;
  state.selection.training_config = config;
  state.selection.task = config.task;
  state.selection.training_capabilities = rfdetr::model_training_capabilities(config.task, config.dec_layers);
  state.selection.artifact.assign(contracts::kModelArtifactCapacity, 'a');
  state.progress.activity.assign(contracts::kModelDetailCapacity, 'p');
  state.terminal.detail.assign(contracts::kModelDetailCapacity, 'd');
  state.terminal.outcome = contracts::ModelSelectionOutcome::Accepted;
  namespace serial = mmltk::frameworks::serialization;
  std::vector<std::byte> bytes;
  const serial::wire::Limits limits{.max_bytes = contracts::kModelUiStateByteBudget, .max_items = contracts::kModelUiStateByteBudget};
  REQUIRE(serial::encode(state, bytes, limits));
  REQUIRE(bytes.size() > 65536);
  const auto decoded = serial::decode<contracts::ModelUiState>({.first = bytes}, limits);
  REQUIRE(decoded);
  CHECK(*decoded == state);
  CHECK(decoded->selection.training_config->preset_name == config.preset_name);
 });
}
TEST_CASE("Keypoint task admission uses catalog presence and native supervision capabilities", "[controller][model][keypoints]") {
 namespace rfdetr = mmltk::backend::models::rfdetr;
 using Materializer = subsystems::system::ComputeIntentMaterializer;
 auto settings = contracts::default_gui_settings_state();
 auto& train = settings.workflows.train;
 train.model_source = contracts::ModelSelectionSource::Custom;
 train.model_input = contracts::ModelArtifactInputKind::Weights;
 train.request.weights_path = "/tmp/pose.pt";
 train.request.train_compiled_path = "/tmp/train.bin";
 train.request.val_compiled_path = "/tmp/val.bin";
 train.request.test_compiled_path.clear();
 auto model = selected_model(settings, contracts::FeatureId::Train);
 model.training_config = rfdetr::native_config_from_preset(*rfdetr::find_model_preset_by_weight_filename("rf-detr-keypoint-preview-xlarge.pth"));
 model.task = model.training_config->task;
 contracts::ArtifactInspection inspection{.compatible = true, .splits = {split("/tmp/train.bin"), split("/tmp/val.bin")}, .detail = {}};
 CHECK_FALSE(Materializer::LocalTrain(settings, inspection, model));
 for (auto& fact : inspection.splits) fact.has_keypoints = true;
 CHECK(Materializer::LocalTrain(settings, inspection, model));
 train.request.training_supervision.assignment = rfdetr::TrainAssignmentKind::MatchFree;
 CHECK_FALSE(Materializer::LocalTrain(settings, inspection, model));
 train.request.training_supervision.assignment = rfdetr::TrainAssignmentKind::Hungarian;
 train.request.training_supervision.denoising.enabled = true;
 CHECK_FALSE(Materializer::LocalTrain(settings, inspection, model));
 train.request.training_supervision.denoising.enabled = false;
 model.task = rfdetr::ModelTask::Detection;
 model.training_config = rfdetr::native_config_from_preset(rfdetr::model_presets().front());
 CHECK(Materializer::LocalTrain(settings, inspection, model));
}
TEST_CASE("export materialization uses one weights identity across all format selections", "[controller][systems][compute][export]") {
 auto settings = contracts::default_gui_settings_state();
 auto& state = settings.workflows.export_state;
 CHECK(state.export_onnx);
 CHECK(state.build_tensorrt);
 state.weights_path = "/tmp/source.pt";
 state.model_source = contracts::ModelSelectionSource::Custom;
 state.model_input = contracts::ModelArtifactInputKind::Weights;
 const auto model = export_model_selection(settings, contracts::ModelArtifactInputKind::Weights, state.weights_path);
 for (const bool onnx : {false, true}) {
  for (const bool engine : {false, true}) {
   state.export_onnx = onnx;
   state.build_tensorrt = engine;
   const auto projection = contracts::model_settings_projection(settings, contracts::FeatureId::Export);
   REQUIRE(projection);
   CHECK(projection->key == model.key);
   const auto run = subsystems::system::ComputeIntentMaterializer::Export(settings, {}, model);
   CHECK(run.has_value() == (onnx || engine));
   if (!run) continue;
   CHECK(run->onnx.weights_path == "/tmp/source.pt");
   CHECK(run->onnx.onnx_path.empty());
   CHECK(run->export_onnx == onnx);
   CHECK(run->build_tensorrt == engine);
   CHECK(run->output_directory.empty());
  }
 }
}
TEST_CASE("model keys separate workflow artifacts from dataset splits and reject stale settings", "[controller][systems][compute][model]") {
 auto settings = contracts::default_gui_settings_state();
 settings.workflows.train.request.train_compiled_path = "/tmp/train.bin";
 settings.workflows.train.request.val_compiled_path = "/tmp/val.bin";
 settings.workflows.train.request.weights_path = "/tmp/train.pt";
 settings.workflows.train.model_source = contracts::ModelSelectionSource::Custom;
 settings.workflows.train.model_input = contracts::ModelArtifactInputKind::Weights;
 settings.workflows.validate.request.compiled_path = "/tmp/val.bin";
 settings.workflows.validate.request.onnx_path = "/tmp/validate.onnx";
 settings.workflows.validate.model_source = contracts::ModelSelectionSource::Custom;
 settings.workflows.validate.model_input = contracts::ModelArtifactInputKind::Onnx;
 settings.workflows.predict.source.compiled_path = "/tmp/train.bin";
 settings.workflows.predict.request.weights_path = "/tmp/predict.pt";
 settings.workflows.predict.model_source = contracts::ModelSelectionSource::Custom;
 settings.workflows.predict.model_input = contracts::ModelArtifactInputKind::Weights;
 settings.workflows.train.request.device_ids = {3, 1};
 settings.workflows.train.request.numa_nodes = {2, -1};
 settings.workflows.validate.request.device_id = 5;
 settings.workflows.predict.request.device_id = 7;
 settings.workflows.export_state.device_id = 9;
 settings.workflows.export_state.build_tensorrt = false;
 settings.workflows.export_state.weights_path = "/tmp/export.pt";
 // CLEANUP-IGNORE: The model-admission test deliberately specifies its own settings facts independently of the generic persisted-settings fixture.
 settings.workflows.export_state.model_source = contracts::ModelSelectionSource::Custom;
 settings.workflows.export_state.model_input = contracts::ModelArtifactInputKind::Weights;
 REQUIRE(contracts::gui_settings_valid(settings));
 const contracts::ArtifactInspection inspection{
  .compatible = true,
  .splits = {split("/tmp/train.bin"), split("/tmp/val.bin")},
  .detail = {},
 };
 const auto train = selected_model(settings, contracts::FeatureId::Train);
 const auto train_request = subsystems::system::ComputeIntentMaterializer::LocalTrain(settings, inspection, train);
 REQUIRE(train_request);
 CHECK(train_request->device_ids == std::vector<int>{3, 1});
 CHECK(train_request->numa_nodes == std::vector<int>{2, -1});
 CHECK(train_request->train_compiled_path == "/tmp/train.bin");
 CHECK(train_request->weights_path == "/tmp/train.pt");
 CHECK(train_request->test_compiled_path.empty());
 CHECK(settings.workflows.train.request.output_dir.empty());
 CHECK(train_request->output_dir == "./output/train");
 auto explicit_test = settings;
 explicit_test.workflows.train.request.test_compiled_path = "/independent/test.bin";
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::LocalTrain(explicit_test, inspection, train));
 auto with_test = inspection;
 with_test.splits.push_back(split("/independent/test.bin"));
 const auto selected_test = subsystems::system::ComputeIntentMaterializer::LocalTrain(explicit_test, with_test, train);
 REQUIRE(selected_test);
 CHECK(selected_test->test_compiled_path == "/independent/test.bin");
 with_test.splits.back().class_names = {{.value = "different"}};
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::LocalTrain(explicit_test, with_test, train));
 explicit_test.workflows.train.request.test_compiled_path.clear();
 REQUIRE(subsystems::system::ComputeIntentMaterializer::LocalTrain(explicit_test, inspection, train));
 auto resume_settings = settings;
 resume_settings.workflows.train.request.resume_path = train.artifact;
 const auto resumed = subsystems::system::ComputeIntentMaterializer::LocalTrain(resume_settings, inspection, train);
 REQUIRE(resumed);
 CHECK(resumed->weights_path.empty());
 CHECK(resumed->resume_path == train.artifact);
 resume_settings.workflows.train.request.resume_path = "/tmp/other-checkpoint.pt";
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::LocalTrain(resume_settings, inspection, train));
 const auto validation = selected_model(settings, contracts::FeatureId::Validate);
 const auto validation_request = subsystems::system::ComputeIntentMaterializer::Validation(settings, inspection, validation);
 REQUIRE(validation_request);
 CHECK(validation_request->device_id == 5);
 CHECK(validation_request->compile_cuda_device_id == 5);
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::ModelInputFor(settings, contracts::FeatureId::Validate)->inspection_device);
 CHECK(validation_request->compiled_path == "/tmp/val.bin");
 CHECK(validation_request->weights_path.empty());
 CHECK(validation_request->onnx_path == "/tmp/validate.onnx");
 CHECK(validation_request->eval_order == "onnx");
 CHECK(validation_request->tensorrt_path.empty());
 // CLEANUP-IGNORE: Initial and rebound model selections intentionally materialize against different settings snapshots before different admission assertions.
 const auto predict = selected_model(settings, contracts::FeatureId::Predict);
 const auto predict_request = subsystems::system::ComputeIntentMaterializer::Predict(settings, inspection, predict);
 REQUIRE(predict_request);
 CHECK(predict_request->device_id == 7);
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::ModelInputFor(settings, contracts::FeatureId::Predict)->inspection_device);
 const auto export_model = selected_model(settings, contracts::FeatureId::Export);
 const auto export_request = subsystems::system::ComputeIntentMaterializer::Export(settings, {}, export_model);
 REQUIRE(export_request);
 CHECK(export_request->onnx.device_id == 9);
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::ModelInputFor(settings, contracts::FeatureId::Export)->inspection_device);
 CHECK(predict_request->compiled_path == "/tmp/train.bin");
 CHECK(predict_request->weights_path == "/tmp/predict.pt");
 auto stale = settings;
 stale.workflows.predict.request.preset_name = "rf-detr-small";
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::Predict(stale, inspection, predict));
 stale = settings;
 stale.workflows.predict.request.weights_path = "/tmp/replaced-predict.pt";
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::Predict(stale, inspection, predict));
 stale = settings;
 stale.workflows.predict.request.class_layout_path = "/tmp/selected.classes.json";
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::Predict(stale, inspection, predict));
 // CLEANUP-IGNORE: Initial and rebound model selections intentionally materialize against different settings snapshots before different admission assertions.
 const auto rebound = selected_model(stale, contracts::FeatureId::Predict);
 const auto rebound_request = subsystems::system::ComputeIntentMaterializer::Predict(stale, inspection, rebound);
 REQUIRE(rebound_request);
 CHECK(rebound_request->class_layout_path == "/tmp/selected.classes.json");
 auto inconsistent = inspection;
 inconsistent.splits[1].class_names[0].value = "different";
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::LocalTrain(settings, inconsistent, train));
}
TEST_CASE("ModelSystem records the CUDA ordinal used to inspect TensorRT", "[controller][systems][model]") {
 class Inspector final : public ModelRuntime {
 public:
  explicit Inspector(std::vector<int>& devices) : devices_(devices) {}
  ModelArtifactAdmission Acquire(
   const contracts::ModelSelectionKey&, const std::filesystem::path& artifact, int device, std::stop_token, const std::function<void(const contracts::ModelProgress&)>&) override {
   devices_.push_back(device);
   return {.artifact = artifact.string()};
  }

 private:
  std::vector<int>& devices_;
 };
 mmltk::testsupport::ScopedTempDir root{"model-inspection-device"};
 auto draft = contracts::default_gui_settings_state();
 draft.workflows.validate.model_source = contracts::ModelSelectionSource::Custom;
 draft.workflows.validate.model_input = contracts::ModelArtifactInputKind::TensorRt;
 draft.workflows.validate.request.tensorrt_path = "/tmp/model.engine";
 draft.workflows.validate.request.device_id = 3;
 // CLEANUP-IGNORE: Independent wiring and model tests persist distinct settings through the shared store before different system construction.
 const services::SettingsLocation location{(root.path() / "settings.json").string()};
 REQUIRE(services::SettingsStore::save(location.value(), draft, 1U).succeeded());
 SettingsSystem settings;
 REQUIRE(settings.Load(location).applied());
 std::vector<int> devices;
 std::array<std::promise<contracts::ModelUiState>, 2> settled;
 ModelSystem model{settings, [&] { return std::make_unique<Inspector>(devices); }, [&](const ModelSystem::event_type& event) {
  if (const auto* changed = std::get_if<ModelChanged>(&event); changed && !changed->snapshot.active) settled.at(changed->snapshot.generation - 1U).set_value(changed->snapshot);
 }};
 contracts::ModelSelectionKey key;
 for (const int device : {3, 7}) {
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back({.path = "workflows.validate.request.device_id", .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{device}}});
  static_cast<void>(settings.Update(std::move(edit)));
  static_cast<void>(model.Select({.workflow = contracts::FeatureId::Validate}));
  const auto result = mmltk::testsupport::await_test_promise(settled[device == 3 ? 0U : 1U], "TensorRT inspection selection");
  REQUIRE(result.terminal.outcome == contracts::ModelSelectionOutcome::Accepted);
  CHECK(result.selection.inspection_device == device);
  if (device == 3)
   key = result.selection.key;
  else
   CHECK(result.selection.key == key);
 }
 auto& live = draft.workflows.live;
 live.model_source = contracts::ModelSelectionSource::Custom;
 live.model_input = contracts::ModelArtifactInputKind::TensorRt;
 live.request.tensorrt_path = "/tmp/live.engine";
 const auto projection = contracts::model_settings_projection(draft, contracts::FeatureId::Live);
 REQUIRE(projection);
 CHECK_FALSE(projection->inspection_device);
 const auto acquired = model.Acquire(*projection, 11, {}, [](const auto&) {});
 CHECK(acquired.artifact == live.request.tensorrt_path.string());
 CHECK(model.selection().key.workflow == contracts::FeatureId::Validate);
 CHECK(devices == std::vector<int>{3, 7, 11});
}
TEST_CASE("TensorRT inspection is refused after only the selected GPU changes", "[controller][systems][compute][model]") {
 for (const auto workflow : {contracts::FeatureId::Validate, contracts::FeatureId::Predict}) {
  for (const auto input : {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx, contracts::ModelArtifactInputKind::TensorRt}) {
   auto settings = contracts::default_gui_settings_state();
   auto& validate = settings.workflows.validate;
   auto& predict = settings.workflows.predict;
   validate.model_source = predict.model_source = contracts::ModelSelectionSource::Custom;
   validate.model_input = predict.model_input = input;
   validate.request.weights_path = predict.request.weights_path = "/tmp/model.pt";
   validate.request.onnx_path = predict.request.onnx_path = "/tmp/model.onnx";
   validate.request.tensorrt_path = predict.request.tensorrt_path = "/tmp/model.engine";
   validate.request.device_id = predict.request.device_id = 3;
   validate.request.compiled_path = "/tmp/val.bin";
   predict.source.kind = contracts::SourceKind::SingleImage;
   predict.source.single_image_path = "/tmp/image.png";
   const contracts::ArtifactInspection inspection{.compatible = true, .splits = {split("/tmp/val.bin")}, .detail = {}};
   const auto admitted = selected_model(settings, workflow);
   const auto materializes = [&](const auto& model) {
    return workflow == contracts::FeatureId::Validate ? bool(subsystems::system::ComputeIntentMaterializer::Validation(settings, inspection, model))
                                                      : bool(subsystems::system::ComputeIntentMaterializer::Predict(settings, {}, model));
   };
   REQUIRE(materializes(admitted));
   validate.request.device_id = predict.request.device_id = 7;
   const auto replacement = selected_model(settings, workflow);
   CHECK(admitted.key == replacement.key);
   CHECK(admitted.artifact == replacement.artifact);
   CHECK(materializes(admitted) == (input != contracts::ModelArtifactInputKind::TensorRt));
   CHECK(materializes(replacement));
   if (input == contracts::ModelArtifactInputKind::TensorRt) {
    CHECK(admitted.inspection_device == 3);
    CHECK(replacement.inspection_device == 7);
   } else {
    CHECK_FALSE(admitted.inspection_device);
    CHECK_FALSE(replacement.inspection_device);
   }
  }
 }
}
TEST_CASE("validation materializes inherited and independent dataset sources", "[controller][systems][compute]") {
 auto settings = contracts::default_gui_settings_state();
 settings.workflows.train.compiled_dataset_dir = "/inferred";
 settings.workflows.validate.model_source = contracts::ModelSelectionSource::Custom;
 settings.workflows.validate.request.weights_path = "/selected/model.pt";
 const auto model = selected_model(settings, contracts::FeatureId::Validate);
 const contracts::ArtifactInspection inspected{.compatible = true, .splits = {split("/inferred/val.bin"), split("/manual.bin"), split("/independent.bin")}, .detail = {}};
 const auto check_path = [&](const char* expected) {
  const auto request = subsystems::system::ComputeIntentMaterializer::Validation(settings, inspected, model);
  REQUIRE(request);
  CHECK(request->compiled_path == expected);
 };
 check_path("/inferred/val.bin");
 CHECK(settings.workflows.validate.request.compiled_path.empty());
 settings.workflows.train.use_compiled_directory_defaults = false;
 settings.workflows.train.request.val_compiled_path = "/manual.bin";
 check_path("/manual.bin");
 settings.workflows.validate.request.compiled_path = "/independent.bin";
 settings.workflows.train.request.val_compiled_path = "/missing.bin";
 check_path("/independent.bin");
 settings.workflows.validate.request.compiled_path.clear();
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::Validation(settings, inspected, model));
}
TEST_CASE("compute inputs retain normalized full-path identity and image independence", "[controller][systems][compute]") {
 auto settings = contracts::default_gui_settings_state();
 settings.workflows.validate.model_source = contracts::ModelSelectionSource::Custom;
 settings.workflows.validate.request.weights_path = "/selected/model.pt";
 settings.workflows.validate.request.compiled_path = "/second/./compiled.mmltk";
 settings.workflows.validate.request.onnx_path = "/stale/model.onnx";
 settings.workflows.validate.request.tensorrt_path = "/stale/model.engine";
 settings.workflows.validate.request.save_engine_path = "/stale/generated.engine";
 auto selection = selected_model(settings, contracts::FeatureId::Validate);
 const contracts::ArtifactInspection inspected{.compatible = true, .splits = {split("/first/compiled.mmltk"), split("/second/compiled.mmltk")}, .detail = {}};
 const auto validation = subsystems::system::ComputeIntentMaterializer::Validation(settings, inspected, selection);
 REQUIRE(validation);
 CHECK(validation->compiled_path == "/second/compiled.mmltk");
 CHECK(validation->eval_order == "weights");
 CHECK(validation->onnx_path.empty());
 CHECK(validation->tensorrt_path.empty());
 CHECK(validation->save_engine_path.empty());
 settings.workflows.validate.request.compiled_path = "/third/compiled.mmltk";
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::Validation(settings, inspected, selection));
 settings.workflows.predict.model_source = contracts::ModelSelectionSource::Custom;
 settings.workflows.predict.request.weights_path = "/selected/model.pt";
 settings.workflows.predict.source.kind = contracts::SourceKind::SingleImage;
 settings.workflows.predict.source.single_image_path = "/images/frame.png";
 settings.workflows.predict.request.batch_size = 128U;
 settings.workflows.train.request.train_compiled_path.clear();
 selection = selected_model(settings, contracts::FeatureId::Predict);
 const auto image = subsystems::system::ComputeIntentMaterializer::Predict(settings, {}, selection);
 REQUIRE(image);
 CHECK(image->source_kind == mmltk::backend::models::rfdetr::PredictSourceKind::ImageFiles);
 REQUIRE(image->image_inputs.size() == 1U);
 CHECK(image->image_inputs.front().image_path == "/images/frame.png");
 CHECK(image->compiled_path.empty());
 CHECK(image->batch_size == 1U);
 settings.workflows.predict.source.kind = contracts::SourceKind::VideoFile;
 settings.workflows.predict.source.video_file_path = "/videos/local.mp4";
 const auto video = subsystems::system::ComputeIntentMaterializer::Predict(settings, {}, selection);
 REQUIRE(video);
 CHECK(video->source_kind == mmltk::backend::models::rfdetr::PredictSourceKind::VideoFile);
 CHECK(video->video_path == "/videos/local.mp4");
 CHECK(video->image_inputs.empty());
 CHECK(video->compiled_path.empty());
 CHECK(video->batch_size == 1U);
 settings.workflows.predict.source.kind = contracts::SourceKind::VideoStream;
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::Predict(settings, {}, selection));
 settings.workflows.predict.source.kind = contracts::SourceKind::CompiledDataset;
 settings.workflows.predict.source.compiled_path.clear();
 CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::Predict(settings, inspected, selection));
}
TEST_CASE("model input materialization exhausts the canonical compatibility catalog", "[controller][systems][compute][model]") {
 const auto check_case = [](const contracts::FeatureId workflow, const contracts::ModelSelectionSource source, const contracts::ModelArtifactInputKind selected_input, const bool build_tensorrt) {
  auto settings = contracts::default_gui_settings_state();
  const contracts::ModelArtifactSelectionState artifacts{
   .weights_path = "/tmp/model.pt",
   .onnx_path = "/tmp/model.onnx",
   .tensorrt_path = "/tmp/model.engine",
   .preset_name = std::string{contracts::kDefaultModelPresetName},
   .resolution = contracts::kDefaultModelResolution,
   .source = source,
   .input = selected_input,
  };
  switch (workflow) {
   case contracts::FeatureId::Train: contracts::apply_model_artifacts(settings.workflows.train, artifacts); break;
   case contracts::FeatureId::Validate: contracts::apply_model_artifacts(settings.workflows.validate, artifacts); break;
   case contracts::FeatureId::Live: contracts::apply_model_artifacts(settings.workflows.live, artifacts); break;
   case contracts::FeatureId::Predict: contracts::apply_model_artifacts(settings.workflows.predict, artifacts); break;
   case contracts::FeatureId::Export:
    settings.workflows.export_state.build_tensorrt = build_tensorrt;
    contracts::apply_model_artifacts(settings.workflows.export_state, artifacts);
    break;
   case contracts::FeatureId::Annotate:
   case contracts::FeatureId::Explore: FAIL("test case requires a ModelSystem workflow");
  }
  settings.workflows.train.request.class_layout_path = "/tmp/train.classes.json";
  settings.workflows.validate.request.class_layout_path = "/tmp/validate.classes.json";
  settings.workflows.predict.request.class_layout_path = "/tmp/predict.classes.json";
  settings.workflows.live.request.class_layout_path = "/tmp/live.classes.json";
  settings.workflows.export_state.class_layout_path = "/tmp/export.classes.json";
  const auto projection = contracts::model_settings_projection(settings, workflow);
  REQUIRE(projection);
  // CLEANUP-IGNORE: The intent projection and admitted model result independently assert the same externally required key fields.
  CHECK(projection->key.workflow == workflow);
  CHECK(projection->key.source == source);
  CHECK(projection->key.input == selected_input);
  CHECK(projection->key.preset == contracts::kDefaultModelPresetName);
  CHECK(projection->key.resolution == contracts::kDefaultModelResolution);
  const std::string workflow_name = workflow == contracts::FeatureId::Train      ? "train"
                                    : workflow == contracts::FeatureId::Validate ? "validate"
                                     : workflow == contracts::FeatureId::Predict ? "predict"
                                                                                 : workflow == contracts::FeatureId::Live ? "live" : "export";
  CHECK(projection->key.class_layout_path == "/tmp/" + workflow_name + ".classes.json");
  // Distinct raw drafts prove source meaning independently of relation-fed fixtures.
  auto draft = settings;
  draft.workflows.train.request.preset_name = "train-draft";
  draft.workflows.validate.request.preset_name = "validate-draft";
  draft.workflows.predict.request.preset_name = "predict-draft";
  draft.workflows.export_state.preset_name = "export-draft";
  draft.workflows.train.request.resolution = 100;
  draft.workflows.validate.request.resolution = 101;
  draft.workflows.predict.request.resolution = 102;
  draft.workflows.export_state.model_resolution = 104;
  draft.workflows.live.request.preset_name = "live-draft";
  draft.workflows.live.request.resolution = 105;
  const auto draft_projection = contracts::model_settings_projection(draft, workflow);
  REQUIRE(draft_projection);
  CHECK(draft_projection->key.preset == workflow_name + "-draft");
  CHECK(draft_projection->key.resolution == 100U + static_cast<std::uint32_t>(workflow));
  const auto* compatibility = contracts::find_model_selection_compatibility(workflow, selected_input);
  const bool expected = selected_input != contracts::ModelArtifactInputKind::None && compatibility != nullptr && contracts::model_selection_source_allowed(*compatibility, source);
  CAPTURE(workflow, source, selected_input, build_tensorrt);
  const auto result = subsystems::system::ComputeIntentMaterializer::ModelInputFor(settings, workflow);
  CHECK(result.has_value() == expected);
  CHECK(projection->compatible == expected);
  if (!result) return;
  CHECK(result->key == projection->key);
  // CLEANUP-IGNORE: The intent projection and admitted model result independently assert the same externally required key fields.
  CHECK(result->key.workflow == workflow);
  CHECK(result->key.source == source);
  CHECK(result->key.input == selected_input);
  CHECK(result->key.input != contracts::ModelArtifactInputKind::None);
  CHECK(result->key.valid());
  REQUIRE(compatibility != nullptr);
  CHECK(contracts::model_selection_source_allowed(*compatibility, result->key.source));
  if (source == contracts::ModelSelectionSource::Canonical) {
   CHECK(result->custom_artifact.empty());
  } else {
   switch (selected_input) {
    case contracts::ModelArtifactInputKind::Weights: CHECK(result->custom_artifact == artifacts.weights_path); break;
    case contracts::ModelArtifactInputKind::Onnx: CHECK(result->custom_artifact == artifacts.onnx_path); break;
    case contracts::ModelArtifactInputKind::TensorRt: CHECK(result->custom_artifact == artifacts.tensorrt_path); break;
    case contracts::ModelArtifactInputKind::None: FAIL("materialized model input cannot be None");
   }
  }
 };
 for (const auto workflow : {contracts::FeatureId::Train, contracts::FeatureId::Validate, contracts::FeatureId::Predict, contracts::FeatureId::Live}) {
  for (const auto source : {contracts::ModelSelectionSource::Canonical, contracts::ModelSelectionSource::Custom}) {
   for (const auto input :
    {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx, contracts::ModelArtifactInputKind::TensorRt, contracts::ModelArtifactInputKind::None}) {
    check_case(workflow, source, input, false);
   }
  }
 }
 for (const bool build_tensorrt : {false, true}) {
  for (const auto source : {contracts::ModelSelectionSource::Canonical, contracts::ModelSelectionSource::Custom}) {
   for (const auto input :
    {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx, contracts::ModelArtifactInputKind::TensorRt, contracts::ModelArtifactInputKind::None}) {
    check_case(contracts::FeatureId::Export, source, input, build_tensorrt);
   }
  }
 }
 auto unsupported = contracts::default_gui_settings_state();
 for (const auto workflow : {contracts::FeatureId::Annotate, contracts::FeatureId::Explore}) {
  const auto rejected = subsystems::system::ComputeIntentMaterializer::ModelInputFor(unsupported, workflow);
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().detail == "workflow does not support model selection");
 }
 const auto malformed = subsystems::system::ComputeIntentMaterializer::ModelInputFor(unsupported, static_cast<contracts::FeatureId>(std::numeric_limits<std::uint8_t>::max()));
 REQUIRE_FALSE(malformed);
 CHECK(malformed.error().detail == "model selection is incomplete");
}
TEST_CASE("model selection shutdown cancels and joins one active acquisition without publishing a selection", "[controller][systems][model]") {
 const auto root = mmltk::testsupport::make_temp_root("ordinary-model");
 SettingsSystem settings;
 REQUIRE(settings.Load(install_settings(root)).applied());
 std::ofstream(root / "weights.pt").put('\0');
 auto gate = std::make_shared<mmltk::testsupport::StopGate>();
 std::promise<contracts::ModelUiState> terminal;
 std::atomic_size_t terminals = 0U;
 std::atomic_size_t progress = 0U;
 std::atomic_bool malformed_progress = false;
 ModelSystem model{settings, [gate] { return std::make_unique<BlockingModelRuntime>(gate); }, [&](ModelSystem::event_type event) {
  if (std::holds_alternative<ModelProgressChanged>(event)) {
   const auto& value = std::get<ModelProgressChanged>(event);
   if (value.progress.stage != contracts::ModelProgressStage::Verifying) malformed_progress = true;
   ++progress;
  } else {
   ++terminals;
   terminal.set_value(std::get<ModelChanged>(std::move(event)).snapshot);
  }
 }};
 CHECK_THROWS_AS(model.Select({.workflow = contracts::FeatureId::Explore}), contracts::InvalidIntentError);
 const auto admitted = model.Select({.workflow = contracts::FeatureId::Train});
 CHECK(admitted.active);
 CHECK_THROWS_AS(model.Select({.workflow = contracts::FeatureId::Train}), contracts::BusyError);
 model.Shutdown();
 const auto settled = terminal.get_future().get();
 CHECK(settled.terminal.outcome == contracts::ModelSelectionOutcome::Cancelled);
 CHECK_FALSE(settled.selection.valid());
 CHECK_FALSE(model.snapshot().active);
 CHECK_FALSE(model.selection().valid());
 CHECK(terminals == 1U);
 CHECK(progress == 1U);
 CHECK_FALSE(malformed_progress);
}
TEST_CASE("artifact model inspection observes cancellation before each opaque input loader", "[controller][systems][model]") {
 namespace contracts = mmltk::controller::contracts;
 const mmltk::testsupport::ScopedTempDir root("model-inspection-stop");
 const auto artifact = root.path() / "selected.model";
 {
  std::ofstream output(artifact);
  output << "loader must not consume these bytes";
 }
 for (const auto input : {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx, contracts::ModelArtifactInputKind::TensorRt}) {
  contracts::ModelSelectionKey key{.workflow = contracts::FeatureId::Predict, .source = contracts::ModelSelectionSource::Custom, .input = input, .preset = "nano", .resolution = 64};
  REQUIRE(key.valid());
  mmltk::controller::ArtifactModelRuntime runtime;
  std::stop_source source;
  bool verified = false;
  const auto verifying = [&](const auto& progress) {
   CHECK(progress.stage == contracts::ModelProgressStage::Verifying);
   verified = true;
   source.request_stop();
  };
  CHECK_THROWS_WITH(runtime.Acquire(key, artifact, 0, source.get_token(), verifying), "model selection cancelled");
  CHECK(verified);
 }
}
}  // namespace
}  // namespace mmltk::controller
