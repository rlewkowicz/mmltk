#include "src/controller/services/tests/support/settings_test_fixture.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
#include "src/common/io/file_digest.h"
#include <stop_token>
#include "src/backend/data/loading/data_loading_options.h"
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include "src/test_support/filesystem_test_utils.hpp"
#include "src/backend/models/rfdetr/contract/preset_catalog.h"
#include "src/controller/contracts/default_state.h"
#include "src/controller/contracts/explore_filter.h"
#include "src/controller/contracts/gui_settings.h"
#include "src/controller/contracts/gui_settings_mutation.h"
#include "src/controller/contracts/gui_settings_states.h"
#include "src/controller/contracts/model_selection.h"
#include "src/controller/services/diagnostics/diagnostics_client.h"
#include "src/controller/services/file_dialog/file_dialog_types.h"
#include "src/controller/services/diagnostics/runtime_diagnostics.h"
#include "src/controller/services/settings/settings_system.h"
#include "src/frameworks/reflection/field_policy.h"
#include "mmltk/frameworks/reflection/member_path.h"
#include "src/frameworks/reflection/reflected_field_policy.h"
#include "src/frameworks/serialization/serialization.h"
#include "src/frameworks/serialization/reflected_json.h"
namespace {
using namespace mmltk::controller::contracts;
using namespace mmltk::controller::services;
using mmltk::controller::ExploreOrder;
using SettingsViewStates = GuiSettingsState;
GuiSettingsState& make_snapshot(SettingsViewStates& states) {
 states.workflows.annotate.preset_name = "rf-detr-seg-medium";
 states.current_view = mmltk::controller::contracts::FeatureId::Annotate;
 return states;
}
bool load_settings(const std::filesystem::path& path, GuiSettingsState& snapshot, nlohmann::json* const normalized_document = nullptr, bool* const repair_required = nullptr) {
 return load_gui_settings_file(path.string(), snapshot, normalized_document, repair_required);
}
GuiSettingsState roundtrip_settings(const std::filesystem::path& path, const GuiSettingsState& state) {
 mmltk::testsupport::write_text_file(path, snapshot_gui_settings(state).dump());
 auto loaded = default_gui_settings_state();
 REQUIRE(load_settings(path, loaded));
 return loaded;
}
[[nodiscard]] auto mutable_settings_views(SettingsViewStates& states) noexcept {
 return std::tie(states.ui, states.workflows.train, states.workflows.validate, states.workflows.predict, states.workflows.annotate, states.workflows.export_state, states.workflows.explore);
}
using TrainOptimizerKind = mmltk::backend::models::rfdetr::TrainOptimizerKind;
using TrainLrSchedulerKind = mmltk::backend::models::rfdetr::TrainLrSchedulerKind;
using TrainAssignmentKind = mmltk::backend::models::rfdetr::TrainAssignmentKind;
using TrainRequest = mmltk::backend::models::rfdetr::TrainRequest;
using TrainRecipeValues = mmltk::backend::models::rfdetr::TrainRecipeValues;
using TrainRecipeSettings = mmltk::backend::models::rfdetr::TrainRecipeSettings;
using TrainRecipeRelation = mmltk::frameworks::reflection::catalog_provider_relation<mmltk::backend::models::rfdetr::TrainRecipeCatalog>;
template <class Member, class Visitor>
[[nodiscard]] bool visit_recipe_member(Member TrainRecipeValues::* member, Visitor&& visitor) {
 bool matched = false;
 TrainRecipeRelation::VisitMembers([&]<class Entry>() {
  constexpr auto destination = std::remove_cvref_t<decltype(Entry::destination)>::terminal_member;
  if constexpr (std::same_as<std::remove_cvref_t<decltype(destination)>, Member TrainRecipeValues::*>) {
   if (destination == member) {
    matched = true;
    visitor.template operator()<Entry>();
   }
  }
 });
 return matched;
}
template <class Member>
void set_recipe_override(mmltk::backend::models::rfdetr::TrainRecipeOverrideState& state, Member TrainRecipeValues::* member, const bool overridden) {
 const bool matched = visit_recipe_member(member, [&]<class Entry>() {
  if (overridden)
   TrainRecipeRelation::template set_override<Entry::destination>(state);
  else
   TrainRecipeRelation::template clear_override<Entry::destination>(state);
 });
 REQUIRE(matched);
}
template <class Member>
[[nodiscard]] bool recipe_overridden(const mmltk::backend::models::rfdetr::TrainRecipeOverrideState& state, Member TrainRecipeValues::* member) {
 bool result = false;
 const bool matched = visit_recipe_member(member, [&]<class Entry>() { result = TrainRecipeRelation::template overridden<Entry::destination>(state); });
 REQUIRE(matched);
 return result;
}
template <auto Access>
[[nodiscard]] consteval bool settings_path_is(const std::string_view expected) {
 return mmltk::frameworks::reflection::reflected_member_path<GuiSettingsState, Access>().view() == expected;
}
using WorkflowSettingsState = mmltk::controller::contracts::WorkflowSettingsState;
using ModelArtifactRequest = mmltk::backend::models::rfdetr::ModelArtifactRequest;
static_assert(!mmltk::frameworks::reflection::accessor_is_applicable<GuiSettingsState, mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &ExploreViewState::show_boxes>>());
static_assert(mmltk::frameworks::reflection::accessor_is_applicable<ExploreViewState, &ExploreViewState::show_boxes>());
static_assert(mmltk::frameworks::reflection::accessor_is_applicable<const GuiSettingsState,
 mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::explore, &ExploreViewState::show_boxes>>());
static_assert(settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train, &TrainExecutionPaneState::execution_target>>(
 "workflows.train.execution_target"));
static_assert(
 settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::explore, &ExploreViewState::show_boxes>>("workflows.explore.show_boxes"));
static_assert(settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::train, &TrainViewState::request, &TrainRequest::weights_path>>(
 "workflows.train.request.weights_path"));
static_assert(
 settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::validate, &ValidateViewState::request, &ModelArtifactRequest::weights_path>>(
  "workflows.validate.request.weights_path"));
static_assert(
 settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::validate, &ValidateViewState::request, &ModelArtifactRequest::onnx_path>>(
  "workflows.validate.request.onnx_path"));
static_assert(
 settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::validate, &ValidateViewState::request, &ModelArtifactRequest::tensorrt_path>>(
  "workflows.validate.request.tensorrt_path"));
static_assert(
 settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::predict, &PredictViewState::request, &ModelArtifactRequest::weights_path>>(
  "workflows.predict.request.weights_path"));
static_assert(settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::predict, &PredictViewState::request, &ModelArtifactRequest::onnx_path>>(
 "workflows.predict.request.onnx_path"));
static_assert(
 settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::predict, &PredictViewState::request, &ModelArtifactRequest::tensorrt_path>>(
  "workflows.predict.request.tensorrt_path"));
static_assert(settings_path_is<mmltk::frameworks::reflection::member_path<&GuiSettingsState::workflows, &WorkflowSettingsState::export_state, &ExportViewState::weights_path>>(
 "workflows.export_state.weights_path"));
[[nodiscard]] std::filesystem::path write_recipe_case(const mmltk::testsupport::ScopedTempDir& temporary, const std::string_view name, const nlohmann::json& document) {
 const auto path = temporary.path() / std::string{name};
 mmltk::testsupport::write_text_file(path, document.dump(2) + "\n");
 return path;
}
void test_canonical_recipe_round_trip_and_scoped_overrides() {
 namespace r = mmltk::backend::models::rfdetr;
 mmltk::testsupport::ScopedTempDir root{"mmltk-schema-v9-recipe"};
 for (const auto& row : r::kTrainRecipeCatalog)
  for (bool explicit_overrides : {false, true}) {
   auto state = default_gui_settings_state();
   auto& request = state.workflows.train.request;
   request.recipe.optimizer = row.optimizer;
   r::reset_train_recipe(request.recipe);
   TrainRecipeRelation::VisitMembers([&]<class Entry> {
    if (explicit_overrides) TrainRecipeRelation::set_override<Entry::destination>(request.recipe.overrides);
   });
   r::resize_training_models(request.lane_configuration, 2, request.recipe, request.seed);
   request.lane_configuration.models[1].recipe.lr = .003;
   set_recipe_override(request.lane_configuration.models[1].recipe.overrides, &TrainRecipeSettings::lr, true);
   const auto document = snapshot_gui_settings(state);
   CHECK(document.at("schema_version") == 9U);
   const auto& training = document.at("workflows").at("train").at("training");
   CHECK_FALSE(training.contains("lr"));
   CHECK_FALSE(training.contains("optimizer"));
   const auto& recipe = training.at("recipe");
   CHECK(recipe.size() == r::kTrainRecipeFieldCount + 2);
   TrainRecipeRelation::VisitMembers([&]<class Entry>() {
    constexpr auto field = mmltk::frameworks::reflection::reflected_member_path<TrainRecipeSettings, Entry::destination>();
    CHECK(recipe.contains(std::string(field.view())));
    CHECK((mmltk::frameworks::reflection::access<const TrainRecipeSettings, Entry::destination>(request.recipe) ==
           mmltk::frameworks::reflection::access<const r::TrainRecipeCatalogEntry, Entry::source>(row)));
   });
   CHECK(recipe.at("optimizer") == mmltk::frameworks::reflection::enum_name(row.optimizer));
   CHECK(recipe.at("overrides").at("mask") == (explicit_overrides ? r::kTrainRecipeOverrideBits : 0));
   auto loaded = default_gui_settings_state();
   bool repaired = true;
   REQUIRE(load_settings(write_recipe_case(root, "roundtrip.json", document), loaded, nullptr, &repaired));
   CHECK_FALSE(repaired);
   CHECK(loaded == state);
   CHECK(snapshot_gui_settings(loaded) == document);
  }
}
void test_recipe_override_masks_keep_the_schema_nine_meanings() {
 namespace r = mmltk::backend::models::rfdetr;
 // This is the persisted-format oracle, deliberately independent of declaration order.
 constexpr std::array<std::pair<std::string_view, std::uint16_t>, 13U> masks{{
  {"lr", 1U},
  {"lr_encoder", 2U},
  {"lr_component_decay", 4U},
  {"encoder_layer_decay", 8U},
  {"momentum", 16U},
  {"weight_decay", 32U},
  {"warmup_epochs", 64U},
  {"warmup_momentum", 128U},
  {"lr_min_factor", 256U},
  {"lr_drop", 512U},
  {"lr_scheduler", 1024U},
  {"nesterov", 2048U},
  {"warmup_bias_lr", 4096U},
 }};
 STATIC_REQUIRE(r::kTrainRecipeFieldCount == masks.size());
 STATIC_REQUIRE(r::kTrainRecipeOverrideBits == 8191U);
 mmltk::testsupport::ScopedTempDir root{"mmltk-schema-v9-recipe-mask"};
 std::size_t visited = 0U;
 TrainRecipeRelation::VisitMembers([&]<class Entry>() {
  constexpr auto path = mmltk::frameworks::reflection::reflected_member_path<TrainRecipeSettings, Entry::destination>();
  const auto expected = std::ranges::find(masks, path.view(), [](const auto& entry) { return entry.first; });
  REQUIRE(expected != masks.end());
  auto state = default_gui_settings_state();
  TrainRecipeRelation::set_override<Entry::destination>(state.workflows.train.request.recipe.overrides);
  const auto document = snapshot_gui_settings(state);
  const auto& recipe = document.at("workflows").at("train").at("training").at("recipe");
  CHECK(recipe.at("overrides").at("mask") == expected->second);
  CHECK(recipe.contains(std::string(path.view())));
  auto restored = default_gui_settings_state();
  REQUIRE(load_settings(write_recipe_case(root, "single-mask.json", document), restored));
  CHECK(restored == state);
  CHECK(TrainRecipeRelation::overridden<Entry::destination>(restored.workflows.train.request.recipe.overrides));
  TrainRecipeRelation::clear_override<Entry::destination>(restored.workflows.train.request.recipe.overrides);
  CHECK(restored.workflows.train.request.recipe.overrides == r::TrainRecipeOverrideState{});
  ++visited;
 });
 CHECK(visited == masks.size());
}
void test_partial_current_recipe_preserves_each_missing_member_and_repairs_unknowns() {
 mmltk::testsupport::ScopedTempDir root{"mmltk-schema-v9-partial-recipe"};
 auto prior = default_gui_settings_state();
 prior.workflows.train.request.recipe.lr = .003;
 set_recipe_override(prior.workflows.train.request.recipe.overrides, &TrainRecipeSettings::lr, true);
 const auto complete = snapshot_gui_settings(prior);
 for (const auto& [key, value] : complete.at("workflows").at("train").at("training").at("recipe").items()) {
  auto missing = complete;
  missing["workflows"]["train"]["training"]["recipe"].erase(key);
  auto loaded = prior;
  bool repaired = false;
  REQUIRE(load_settings(write_recipe_case(root, "missing.json", missing), loaded, nullptr, &repaired));
  CHECK(repaired);
  CHECK(loaded == prior);
 }
 auto unknown = complete;
 unknown["workflows"]["train"]["training"]["recipe"]["unknown_field"] = "ignored";
 unknown["lr"] = "misplaced";
 auto loaded = prior;
 bool repaired = false;
 REQUIRE(load_settings(write_recipe_case(root, "unknown.json", unknown), loaded, nullptr, &repaired));
 CHECK(repaired);
 CHECK(loaded == prior);
}
void test_current_recipe_malformed_values_and_historical_encodings_reject_atomically() {
 mmltk::testsupport::ScopedTempDir root{"mmltk-schema-v9-invalid-recipe"};
 const auto prior = default_gui_settings_state();
 const auto complete = snapshot_gui_settings(prior);
 const auto reject = [&](const nlohmann::json& document) {
  auto loaded = prior;
  CHECK_FALSE(load_settings(write_recipe_case(root, "invalid.json", document), loaded));
  CHECK(loaded == prior);
 };
 for (const auto& [key, value] : complete.at("workflows").at("train").at("training").at("recipe").items()) {
  auto malformed = complete;
  malformed["workflows"]["train"]["training"]["recipe"][key] = nullptr;
  reject(malformed);
  auto invalid = complete;
  invalid["workflows"]["train"]["training"]["recipe"][key] = value.is_object()    ? nlohmann::json{{"mask", 65535}}
                                                             : value.is_number()  ? nlohmann::json(-1)
                                                              : value.is_string() ? nlohmann::json("unknown")
                                                                                  : nlohmann::json{1};
  reject(invalid);
 }
 for (const auto key : {"optimizer", "lr_scheduler"}) {
  auto historical = complete;
  historical["workflows"]["train"]["training"]["recipe"][key] = 0;
  reject(historical);
 }
 auto historical = complete;
 historical["schema_version"] = 8U;
 reject(historical);
 auto absent = complete;
 absent.erase("schema_version");
 reject(absent);
}
void test_ui_settings_round_trip() {
 SettingsViewStates states;
 auto [ui, train, validate, predict, annotate, export_state, explore] = mutable_settings_views(states);
 CHECK(train.request.source_transfer == mmltk::backend::data::SourceTransfer::Auto);
 CHECK(train.request.numa_node == -1);
 train.request.source_transfer = mmltk::backend::data::SourceTransfer::H2d;
 validate.request.source_transfer = mmltk::backend::data::SourceTransfer::H2d;
 validate.request.numa_node = 3;
 predict.request.source_transfer = mmltk::backend::data::SourceTransfer::H2d;
 predict.request.numa_node = 2;
 explore.source_transfer = mmltk::backend::data::SourceTransfer::H2d;
 explore.numa_node = 1;
 ui.dark_mode = true;
 ui.layout_key = "custom-workspace";
 ui.ui_scale = 1.35f;
 ui.font_size = 18.0f;
 ui.secondary_font_size = 15.0f;
 ui.mono_font_size = 14.0f;
 ui.text_input_font_size = 17.0f;
 ui.crop_edge_hit_half_width = 11.0f;
 ui.crop_corner_hit_size = 24.0f;
 ui.crop_handle_radius = 7.5f;
 ui.workspace_aspect_ratio = WorkspaceAspectRatio::Photo;
 ui.annotation_brush_radius = 27;
 ui.mask_cleanup_radius = 6;
 ui.show_workspace_performance = true;
 ui.show_tooltips = false;
 ui.tooltip_delay_ms = 375;
 train.dataset_source_dir = "/tmp/dataset";
 train.compiled_dataset_dir = "/tmp/compiled";
 train.request.train_compiled_path = "/tmp/train.bin";
 train.request.val_compiled_path = "/tmp/val.bin";
 train.request.test_compiled_path = "/tmp/test.bin";
 train.output.automatic = false;
 train.output.directory = "/tmp/train-output";
 train.request.weights_path = "/tmp/weights.pt";
 train.model_input = ModelArtifactInputKind::Weights;
 train.request.resolution = 512;
 train.overwrite_compiled_dataset = true;
 train.compile_dimensions = true;
 train.compile_perceptual_downscale = true;
 train.compile_output = {
  .format = mmltk::backend::data::CompileFormat::Tensor13,
  .backend = mmltk::backend::data::CompileBackend::RawRegion,
  .shards = 2,
  .destinations = {"/dev/mmltk-nvme-a", "/dev/mmltk-nvme-b"},
  .byte_budget = 9876543210ULL
 };
 train.compile_resize_method = mmltk::backend::imaging::resample::RgbResizeMethod::TorchBilinear;
 validate.request.compile_resize_method = mmltk::backend::imaging::resample::RgbResizeMethod::TorchBilinearAntialias;
 predict.request.resize_method = mmltk::backend::imaging::resample::RgbResizeMethod::TorchBilinearAntialias;
 train.compile_resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Letterbox;
 validate.request.compile_resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Letterbox;
 train.request.gpu_augmentation.perceptual_downscale = true;
 train.request.gpu_augmentation.geometry = {.probability = .25F, .min_strength = .0375F, .max_strength = .375F};
 train.request.gpu_augmentation.resize = {.probability = .25F, .min_strength = .0625F, .max_strength = .3125F};
 train.request.cpu_affinity = "0-3";
 train.request.progress_bar = true;
 train.request.device_ids = {0, 2};
 train.request.lanes = 2;
 train.request.num_queries = 111;
 train.request.eval_max_dets = 113;
 set_recipe_override(train.request.recipe.overrides, &TrainRecipeSettings::lr, true);
 train.request.recipe.lr_scheduler = mmltk::backend::models::rfdetr::TrainLrSchedulerKind::Cosine;
 set_recipe_override(train.request.recipe.overrides, &TrainRecipeSettings::lr_scheduler, true);
 validate.request.compiled_path = "/tmp/validate.bin";
 validate.request.source_dir = "/tmp/source";
 validate.request.onnx_path = "/tmp/models/validate.onnx";
 validate.request.tensorrt_path = "/tmp/models/validate.engine";
 validate.request.save_engine_path = "/tmp/models/save.engine";
 validate.request.candidate_count = 211;
 validate.request.eval_max_dets = 213;
 validate.request.profile = true;
 validate.request.compilation_mode = mmltk::backend::models::rfdetr::CompilationMode::kNone;
 predict.request.compilation_mode = mmltk::backend::models::rfdetr::CompilationMode::kSelective;
 predict.source.kind = SourceKind::SingleImage;
 predict.source.single_image_path = "/tmp/input.png";
 predict.source.compiled_path = "/tmp/source.bin";
 predict.source.image_directory = "/tmp/images";
 predict.source.video_file_path = "/tmp/movie.mp4";
 predict.source.recursive = true;
 predict.source.device_index = 3;
 predict.source.capture_width = 640;
 predict.source.capture_height = 480;
 predict.source.capture_fps = 29;
 predict.source.v4l2_buffer_count = 7;
 predict.source.crop_x = 11;
 predict.source.crop_y = 13;
 predict.source.crop_width = 101;
 predict.source.crop_height = 103;
 train.execution_target = TrainExecutionTarget::Remote;
 train.remote_family_enabled = {true, false, true, false, false};
 train.remote_container_image = "test-training-image";
 train.remote_launch_template = "/tmp/launch-template";
 predict.request.weights_path = "/tmp/predict.pt";
 train.request.class_layout_path = "/tmp/train.classes.json";
 validate.request.class_layout_path = "/tmp/validate.classes.json";
 predict.request.class_layout_path = "/tmp/predict.classes.json";
 export_state.class_layout_path = "/tmp/export.classes.json";
 predict.model_input = ModelArtifactInputKind::Weights;
 predict.request.progress_bar = true;
 annotate.source.kind = SourceKind::ImageFolder;
 annotate.source.image_directory = "/tmp/images";
 annotate.weights_path = "/tmp/annotate.pt";
 annotate.model_input = ModelArtifactInputKind::Weights;
 annotate.output_dir = "/tmp/annotated-scenes";
 annotate.full_frame = true;
 export_state.weights_path = "/tmp/export.pt";
 export_state.deployment.precision = mmltk::backend::models::rfdetr::DeploymentPrecision::Float32;
 export_state.export_onnx = false;
 export_state.build_tensorrt = true;
 train.visualize_augmentation_in_explore = true;
 explore.dataset_source = ExploreDatasetSource::Custom;
 explore.custom_compiled_path = "/tmp/explore.bin";
 explore.device_id = 2;
 explore.grid_width = 7;
 explore.order = ExploreOrder::Shuffled;
 explore.shuffle_seed = 0x12345678U;
 explore.require_boxes = true;
 explore.require_masks = true;
 explore.min_instances = 2U;
 explore.max_instances = 17U;
 explore.min_compiled_index = 11U;
 explore.max_compiled_index = 9'001U;
 explore.class_catalog_identity = 0x9123'4567'89ab'cdefULL;
 explore.sample_classes[7] = false;
 explore.overlay_classes[9] = false;
 explore.show_boxes = false;
 explore.show_masks = false;
 explore.show_labels = false;
 explore.show_original_dimensions = true;
 explore.detail_scale_mode = ExploreDetailScaleMode::Neural;
 GuiSettingsState& snapshot = make_snapshot(states);
 const nlohmann::json saved = snapshot_gui_settings(snapshot);
 REQUIRE((saved.at("schema_version") == kGuiSettingsSchemaVersion));
 CHECK(saved.at("schema_version") == 9);
 const nlohmann::json expected_source{
  {"kind", 1}, {"compiled_path", "/tmp/source.bin"}, {"single_image_path", "/tmp/input.png"}, {"image_directory", "/tmp/images"}, {"video_file_path", "/tmp/movie.mp4"}, {"recursive", true},
  {"device_index", 3}, {"capture_width", 640}, {"capture_height", 480}, {"capture_fps", 29}, {"v4l2_buffer_count", 7}, {"crop_x", 11}, {"crop_y", 13}, {"crop_width", 101}, {"crop_height", 103}
 };
 CHECK(saved.at("workflows").at("predict").at("source") == expected_source);
 const auto& saved_training = saved.at("workflows").at("train").at("training");
 CHECK(saved_training.at("execution_target") == 1);
 CHECK(saved_training.at("remote_family_enabled") == nlohmann::json::array({true, false, true, false, false}));
 CHECK(saved_training.at("remote_container_image") == "test-training-image");
 CHECK(saved_training.at("remote_launch_template") == "/tmp/launch-template");
 const nlohmann::json expected_ui{
  {"show_tooltips", false}, {"tooltip_delay_ms", 375}, {"dark_mode", true}, {"layout_key", "custom-workspace"}, {"show_workspace_performance", true}, {"ui_scale", 1.35f}, {"font_size", 18.0f},
  {"secondary_font_size", 15.0f}, {"mono_font_size", 14.0f}, {"text_input_font_size", 17.0f}, {"crop_edge_hit_half_width", 11.0f}, {"crop_corner_hit_size", 24.0f}, {"crop_handle_radius", 7.5f},
  {"workspace_aspect_ratio", 3}, {"annotation_brush_radius", 27}, {"mask_cleanup_radius", 6}
 };
 CHECK(saved.at("ui") == expected_ui);
 REQUIRE((saved.at("ui").at("workspace_aspect_ratio") == 3));
 REQUIRE((saved.at("ui").at("annotation_brush_radius") == 27));
 REQUIRE((saved.at("ui").at("mask_cleanup_radius") == 6));
 REQUIRE((saved.at("ui").at("show_workspace_performance") == true));
 REQUIRE((saved.at("workflows").at("train").at("dataset_paths").at("train_compiled_path") == "/tmp/train.bin"));
 REQUIRE((saved.at("workflows").at("train").at("dataset_paths").at("source_dir") == "/tmp/dataset"));
 REQUIRE((saved.at("workflows").at("train").at("dataset_paths").at("compiled_directory") == "/tmp/compiled"));
 REQUIRE((saved.at("workflows").at("train").at("dataset_paths").at("overwrite") == true));
 REQUIRE((saved.at("workflows").at("train").at("dataset_paths").at("compile_dimensions") == true));
 REQUIRE((saved.at("workflows").at("train").at("model_artifacts").at("resolution") == 512));
 REQUIRE((saved.at("workflows").at("train").at("model_artifacts").at("weights_path") == "/tmp/weights.pt"));
 REQUIRE((saved.at("workflows").at("train").at("execution").at("progress_bar") == true));
 REQUIRE((saved.at("workflows").at("train").at("training").at("local_device_ids") == nlohmann::json::array({0, 2})));
 REQUIRE((saved.at("workflows").at("train").at("training").at("num_queries") == 111));
 REQUIRE((saved.at("workflows").at("train").at("training").at("eval_max_dets") == 113));
 REQUIRE((saved.at("workflows").at("train").at("training").at("recipe").at("overrides").at("mask").get<std::uint16_t>() != 0));
 REQUIRE((saved.at("workflows").at("train").at("training").at("recipe").at("lr_scheduler") == "Cosine"));
 REQUIRE((saved.at("workflows").at("validate").at("dataset_paths").at("compiled_path") == "/tmp/validate.bin"));
 REQUIRE((saved.at("workflows").at("validate").at("validation").at("candidate_count") == 211));
 REQUIRE((saved.at("workflows").at("validate").at("validation").at("eval_max_dets") == 213));
 REQUIRE((saved.at("workflows").at("annotate").at("annotate").at("output_dir") == "/tmp/annotated-scenes"));
 const nlohmann::json& saved_explore = saved.at("workflows").at("explore");
 REQUIRE((saved_explore.at("device_id") == 2));
 REQUIRE((saved_explore.at("shuffle_seed") == 0x12345678U));
 REQUIRE((saved_explore.at("require_boxes")));
 REQUIRE((saved_explore.at("require_masks")));
 REQUIRE((saved_explore.at("min_instances") == 2U));
 REQUIRE((saved_explore.at("max_instances") == 17U));
 REQUIRE((saved_explore.at("min_compiled_index") == 11U));
 REQUIRE((saved_explore.at("max_compiled_index") == 9'001U));
 REQUIRE((saved_explore.at("class_catalog_identity") == 0x9123'4567'89ab'cdefULL));
 REQUIRE((!saved_explore.at("sample_classes").at(7).get<bool>()));
 REQUIRE((!saved_explore.at("overlay_classes").at(9).get<bool>()));
 REQUIRE((!saved_explore.at("show_boxes").get<bool>()));
 REQUIRE((!saved_explore.at("show_masks").get<bool>()));
 REQUIRE((!saved_explore.at("show_labels").get<bool>()));
 REQUIRE((saved_explore.at("show_original_dimensions").get<bool>()));
 REQUIRE((saved_explore.at("detail_scale_mode") == static_cast<int>(ExploreDetailScaleMode::Neural)));
 SettingsViewStates loaded_states;
 auto& loaded_ui = loaded_states.ui;
 auto& loaded_train = loaded_states.workflows.train;
 auto& loaded_validate = loaded_states.workflows.validate;
 auto& loaded_predict = loaded_states.workflows.predict;
 auto& loaded_annotate = loaded_states.workflows.annotate;
 auto& loaded_export = loaded_states.workflows.export_state;
 auto& loaded_explore = loaded_states.workflows.explore;
 GuiSettingsState& loaded = loaded_states;
 apply_gui_settings(saved, loaded);
 CHECK(loaded_predict.source == predict.source);
 CHECK(loaded_train.execution_target == TrainExecutionTarget::Remote);
 CHECK(loaded_train.remote_family_enabled == train.remote_family_enabled);
 CHECK(loaded_train.remote_container_image == "test-training-image");
 CHECK(loaded_train.remote_launch_template == "/tmp/launch-template");
 apply_gui_settings(
  {{"schema_version", 9}, {"ui", {{"dark_mode", false}}}, {"workflows", {{"predict", {{"source", {{"recursive", false}}}}}, {"train", {{"training", {{"remote_container_image", "updated-image"}}}}}}}},
  loaded);
 CHECK_FALSE(loaded_ui.dark_mode);
 CHECK(loaded_ui.layout_key == ui.layout_key);
 CHECK(loaded_ui.font_size == 18.0f);
 CHECK_FALSE(loaded_predict.source.recursive);
 CHECK(loaded_predict.source.crop_height == 103);
 CHECK(loaded_train.remote_container_image == "updated-image");
 CHECK(loaded_train.remote_launch_template == "/tmp/launch-template");
 // Restore the complete document for the existing round-trip assertions.
 apply_gui_settings(saved, loaded);
 REQUIRE((loaded.current_view == mmltk::controller::contracts::FeatureId::Annotate));
 REQUIRE((loaded_annotate.preset_name == "rf-detr-seg-medium"));
 CHECK(loaded_train.request.source_transfer == mmltk::backend::data::SourceTransfer::H2d);
 CHECK(loaded_validate.request.source_transfer == mmltk::backend::data::SourceTransfer::H2d);
 CHECK(loaded_validate.request.numa_node == 3);
 CHECK(loaded_predict.request.source_transfer == mmltk::backend::data::SourceTransfer::H2d);
 CHECK(loaded_predict.request.numa_node == 2);
 CHECK(loaded_validate.request.compilation_mode == mmltk::backend::models::rfdetr::CompilationMode::kNone);
 CHECK(loaded_predict.request.compilation_mode == mmltk::backend::models::rfdetr::CompilationMode::kSelective);
 CHECK(loaded_explore.source_transfer == mmltk::backend::data::SourceTransfer::H2d);
 CHECK(loaded_explore.numa_node == 1);
 REQUIRE((loaded_train.request.train_compiled_path == "/tmp/train.bin"));
 REQUIRE((loaded_train.dataset_source_dir == "/tmp/dataset"));
 REQUIRE((loaded_train.compiled_dataset_dir == "/tmp/compiled"));
 REQUIRE((loaded_train.overwrite_compiled_dataset));
 REQUIRE((loaded_train.compile_dimensions));
 CHECK(loaded_train.compile_perceptual_downscale);
 CHECK(loaded_train.compile_output == train.compile_output);
 CHECK(loaded_train.compile_resize_method == mmltk::backend::imaging::resample::RgbResizeMethod::TorchBilinear);
 CHECK(loaded_validate.request.compile_resize_method == mmltk::backend::imaging::resample::RgbResizeMethod::TorchBilinearAntialias);
 CHECK(loaded_predict.request.resize_method == mmltk::backend::imaging::resample::RgbResizeMethod::TorchBilinearAntialias);
 CHECK(loaded_train.compile_resize_mode == mmltk::backend::imaging::resample::ImageResizeMode::Letterbox);
 CHECK(loaded_validate.request.compile_resize_mode == mmltk::backend::imaging::resample::ImageResizeMode::Letterbox);
 CHECK(loaded_train.request.gpu_augmentation == train.request.gpu_augmentation);
 REQUIRE((loaded_train.request.resolution == 512));
 REQUIRE((loaded_train.request.weights_path == "/tmp/weights.pt"));
 CHECK(loaded_train.request.class_layout_path == "/tmp/train.classes.json");
 CHECK(loaded_validate.request.class_layout_path == "/tmp/validate.classes.json");
 CHECK(loaded_predict.request.class_layout_path == "/tmp/predict.classes.json");
 CHECK(loaded_export.class_layout_path == "/tmp/export.classes.json");
 REQUIRE((loaded_train.request.progress_bar));
 REQUIRE((loaded_train.request.device_ids == std::vector<int>({0, 2})));
 REQUIRE((loaded_train.request.num_queries == 111));
 REQUIRE((loaded_train.request.eval_max_dets == 113));
 REQUIRE((recipe_overridden(loaded_train.request.recipe.overrides, &TrainRecipeSettings::lr)));
 REQUIRE((loaded_train.request.recipe.lr_scheduler == mmltk::backend::models::rfdetr::TrainLrSchedulerKind::Cosine));
 auto step_document = saved;
 step_document["workflows"]["train"]["training"]["recipe"]["lr_scheduler"] = "Step";
 apply_gui_settings(step_document, loaded);
 REQUIRE((loaded.workflows.train.request.recipe.lr_scheduler == mmltk::backend::models::rfdetr::TrainLrSchedulerKind::Step));
 REQUIRE((loaded_validate.request.compiled_path == "/tmp/validate.bin"));
 REQUIRE((loaded_validate.request.save_engine_path == "/tmp/models/save.engine"));
 REQUIRE((loaded_validate.request.candidate_count == 211));
 REQUIRE((loaded_validate.request.eval_max_dets == 213));
 REQUIRE((loaded_predict.source.kind == SourceKind::SingleImage));
 REQUIRE((loaded_predict.source.single_image_path == "/tmp/input.png"));
 REQUIRE((loaded_predict.request.progress_bar));
 REQUIRE((loaded_annotate.source.kind == SourceKind::ImageFolder));
 REQUIRE((loaded_annotate.source.image_directory == "/tmp/images"));
 REQUIRE((loaded_annotate.full_frame));
 REQUIRE((loaded_export.deployment.precision == mmltk::backend::models::rfdetr::DeploymentPrecision::Float32));
 CHECK_FALSE(loaded_export.export_onnx);
 CHECK(loaded_export.build_tensorrt);
 REQUIRE((loaded_train.visualize_augmentation_in_explore));
 REQUIRE((loaded_explore.dataset_source == ExploreDatasetSource::Custom));
 REQUIRE((loaded_explore.custom_compiled_path == "/tmp/explore.bin"));
 REQUIRE((loaded_explore.device_id == 2));
 REQUIRE((loaded_explore.grid_width == 7));
 REQUIRE((loaded_explore.order == ExploreOrder::Shuffled));
 REQUIRE((loaded_explore.shuffle_seed == 0x12345678U));
 REQUIRE((loaded_explore.require_boxes));
 REQUIRE((loaded_explore.require_masks));
 REQUIRE((loaded_explore.min_instances == 2U));
 REQUIRE((loaded_explore.max_instances == 17U));
 REQUIRE((loaded_explore.min_compiled_index == 11U));
 REQUIRE((loaded_explore.max_compiled_index == 9'001U));
 REQUIRE((loaded_explore.class_catalog_identity == 0x9123'4567'89ab'cdefULL));
 REQUIRE((!loaded_explore.sample_classes[7]));
 REQUIRE((!loaded_explore.overlay_classes[9]));
 REQUIRE((!loaded_explore.show_boxes));
 REQUIRE((!loaded_explore.show_masks));
 REQUIRE((!loaded_explore.show_labels));
 REQUIRE((loaded_explore.show_original_dimensions));
 REQUIRE((loaded_explore.detail_scale_mode == ExploreDetailScaleMode::Neural));
 REQUIRE(loaded_ui.dark_mode);
 REQUIRE(loaded_ui.layout_key == ui.layout_key);
 REQUIRE((loaded_ui.ui_scale == 1.35f));
 REQUIRE((loaded_ui.font_size == 18.0f));
 REQUIRE((loaded_ui.secondary_font_size == 15.0f));
 REQUIRE((loaded_ui.mono_font_size == 14.0f));
 REQUIRE((loaded_ui.text_input_font_size == 17.0f));
 REQUIRE((loaded_ui.crop_edge_hit_half_width == 11.0f));
 REQUIRE((loaded_ui.crop_corner_hit_size == 24.0f));
 REQUIRE((loaded_ui.crop_handle_radius == 7.5f));
 REQUIRE((loaded_ui.workspace_aspect_ratio == WorkspaceAspectRatio::Photo));
 REQUIRE((loaded_ui.annotation_brush_radius == 27));
 REQUIRE((loaded_ui.mask_cleanup_radius == 6));
 REQUIRE((loaded_ui.show_workspace_performance));
 CHECK_FALSE(loaded_ui.show_tooltips);
 CHECK(loaded_ui.tooltip_delay_ms == 375);
}
void test_fresh_defaults_use_capture_only_annotate() {
 SettingsViewStates states;
 REQUIRE((states == default_gui_settings_state()));
 auto [ui, train, validate, predict, annotate, export_state, explore] = mutable_settings_views(states);
 states.workflows.apply_defaults();
 REQUIRE((ui.workspace_aspect_ratio == WorkspaceAspectRatio::Widescreen));
 REQUIRE((ui.font_size == 14.0F));
 REQUIRE((ui.secondary_font_size == 12.0F));
 REQUIRE((ui.mono_font_size == 12.0F));
 REQUIRE((ui.text_input_font_size == 13.0F));
 REQUIRE((!ui.show_workspace_performance));
 CHECK(ui.show_tooltips);
 CHECK(ui.layout_key.empty());
 CHECK(ui.tooltip_delay_ms == 1000);
 REQUIRE((train.model_input == ModelArtifactInputKind::Weights));
 REQUIRE((train.dataset_source_dir == "./dataset"));
 REQUIRE((train.compiled_dataset_dir == "./compiled"));
 REQUIRE((train.request.train_compiled_path == "./compiled/train.bin"));
 REQUIRE((train.request.val_compiled_path == "./compiled/val.bin"));
 REQUIRE((!train.overwrite_compiled_dataset));
 REQUIRE((!train.compile_dimensions));
 CHECK_FALSE(train.compile_perceptual_downscale);
 CHECK(train.compile_resize_method == mmltk::backend::imaging::resample::RgbResizeMethod::Native);
 CHECK(validate.request.compile_resize_method == mmltk::backend::imaging::resample::RgbResizeMethod::Native);
 CHECK(predict.request.resize_method == mmltk::backend::imaging::resample::RgbResizeMethod::Native);
 CHECK(train.compile_resize_mode == mmltk::backend::imaging::resample::ImageResizeMode::Stretch);
 CHECK(validate.request.compile_resize_mode == mmltk::backend::imaging::resample::ImageResizeMode::Stretch);
 CHECK_FALSE(train.request.gpu_augmentation.perceptual_downscale);
 REQUIRE((train.request.num_queries == 0));
 REQUIRE((train.request.eval_max_dets == mmltk::backend::models::rfdetr::kPresetCatalog.front().training_defaults.eval_max_dets));
 REQUIRE((validate.model_input == ModelArtifactInputKind::Weights));
 REQUIRE((validate.request.candidate_count == 0));
 REQUIRE((validate.request.eval_max_dets == 0));
 REQUIRE((predict.model_input == ModelArtifactInputKind::Weights));
 REQUIRE((predict.request.weights_path.empty()));
 REQUIRE((annotate.model_input == ModelArtifactInputKind::None));
 REQUIRE((annotate.weights_path.empty()));
 REQUIRE((annotate.onnx_path.empty()));
 REQUIRE((annotate.tensorrt_path.empty()));
 REQUIRE((export_state.model_input == ModelArtifactInputKind::Weights));
}
TEST_CASE("explicit compiled selections override inferred directories and keep test input optional", "[gui][settings]") {
 auto state = default_gui_settings_state();
 const std::array updates{
  SettingsValueUpdate{
   .path = "workflows.train.request.train_compiled_path",
   .value = *mmltk::frameworks::serialization::wire::FlatValue::text("/selected/compiled.mmltk", mmltk::frameworks::reflection::kMaximumPathBytes)
  },
 };
 REQUIRE(apply_gui_settings_values(state, updates));
 CHECK_FALSE(state.workflows.train.use_compiled_directory_defaults);
 CHECK(state.workflows.train.request.train_compiled_path == "/selected/compiled.mmltk");
 CHECK(state.workflows.train.request.test_compiled_path.empty());
 auto inferred = default_gui_settings_state();
 const std::array unrelated{SettingsValueUpdate{.path = "ui.dark_mode", .value = mmltk::frameworks::serialization::wire::FlatValue{true}}};
 REQUIRE(apply_gui_settings_values(inferred, unrelated));
 CHECK(inferred.workflows.train.request.test_compiled_path.empty());
}
TEST_CASE("validation source follows effective training split without persisting an override", "[gui][settings]") {
 auto state = default_gui_settings_state();
 state.workflows.train.compiled_dataset_dir = "/inferred";
 CHECK(resolve_validation_source(state) == "/inferred/val.bin");
 CHECK(state.workflows.validate.request.compiled_path.empty());
 state.workflows.train.use_compiled_directory_defaults = false;
 state.workflows.train.request.val_compiled_path = "/explicit/train-validation.bin";
 CHECK(resolve_validation_source(state) == "/explicit/train-validation.bin");
 state.workflows.validate.request.compiled_path = "/independent.bin";
 state.workflows.train.compiled_dataset_dir = "/changed";
 state.workflows.train.use_compiled_directory_defaults = true;
 CHECK(resolve_validation_source(state) == "/independent.bin");
 state.workflows.validate.request.compiled_path.clear();
 auto loaded = default_gui_settings_state();
 apply_gui_settings(snapshot_gui_settings(state), loaded);
 CHECK(loaded.workflows.validate.request.compiled_path.empty());
 CHECK(resolve_validation_source(loaded) == "/changed/val.bin");
}
TEST_CASE("optional test selection and persistence are independent of inferred training splits", "[gui][settings]") {
 auto state = default_gui_settings_state();
 const auto edit = [&](const char* path, const char* value) {
  const std::array updates{SettingsValueUpdate{.path = path, .value = *mmltk::frameworks::serialization::wire::FlatValue::text(value, mmltk::frameworks::reflection::kMaximumPathBytes)}};
  REQUIRE(apply_gui_settings_values(state, updates));
 };
 edit("workflows.train.request.test_compiled_path", "/independent/evaluation.bin");
 REQUIRE(state.workflows.train.use_compiled_directory_defaults);
 edit("workflows.train.compiled_dataset_dir", "/selected/compiled");
 CHECK(state.workflows.train.request.train_compiled_path == "/selected/compiled/train.bin");
 CHECK(state.workflows.train.request.val_compiled_path == "/selected/compiled/val.bin");
 CHECK(state.workflows.train.request.test_compiled_path == "/independent/evaluation.bin");
 mmltk::testsupport::ScopedTempDir temp{"optional-test-settings"};
 const auto path = temp.path() / "gui.json";
 auto loaded = roundtrip_settings(path, state);
 CHECK(loaded.workflows.train.use_compiled_directory_defaults);
 CHECK(loaded.workflows.train.request.test_compiled_path == state.workflows.train.request.test_compiled_path);
 edit("workflows.train.request.test_compiled_path", "");
 edit("workflows.train.compiled_dataset_dir", "/another/compiled");
 CHECK(state.workflows.train.use_compiled_directory_defaults);
 CHECK(state.workflows.train.request.test_compiled_path.empty());
 mmltk::testsupport::write_text_file(path, snapshot_gui_settings(state).dump());
 REQUIRE(load_settings(path, loaded));
 CHECK(loaded.workflows.train.request.test_compiled_path.empty());
 CHECK(loaded.workflows.train.use_compiled_directory_defaults);
}
TEST_CASE("GUI prediction loads batch one while backend requests retain batching", "[gui][settings]") {
 auto state = default_gui_settings_state();
 REQUIRE(state.workflows.predict.request.batch_size == 1U);
 auto saved = snapshot_gui_settings(state);
 saved["workflows"]["predict"]["predict"]["batch_size"] = 32U;
 saved["workflows"]["predict"]["model_artifacts"]["input"] = static_cast<int>(ModelArtifactInputKind::None);
 apply_gui_settings(saved, state);
 CHECK(state.workflows.predict.request.batch_size == 1U);
 CHECK(state.workflows.predict.model_input == ModelArtifactInputKind::Weights);
 mmltk::backend::models::rfdetr::PredictRequest cli;
 cli.batch_size = 32U;
 CHECK(cli.batch_size == 32U);
}
void test_model_input_load_normalizes_invalid_values_by_workflow() {
 SettingsViewStates states;
 GuiSettingsState& snapshot = make_snapshot(states);
 nlohmann::json saved = snapshot_gui_settings(snapshot);
 saved["workflows"]["predict"]["model_artifacts"]["input"] = 99;
 saved["workflows"]["annotate"]["model_artifacts"]["input"] = 99;
 saved["workflows"]["annotate"]["model_artifacts"]["weights_path"] = "/explicit/annotate.pt";
 apply_gui_settings(saved, snapshot);
 REQUIRE((states.workflows.predict.model_input == ModelArtifactInputKind::Weights));
 REQUIRE((states.workflows.annotate.model_input == ModelArtifactInputKind::None));
 REQUIRE((states.workflows.annotate.weights_path.empty()));
}
// Seeds view states with sentinel values, then requires that loading `path` fails and leaves them
// untouched.
void assert_load_rejected_and_state_preserved(const std::filesystem::path& path, const mmltk::controller::contracts::FeatureId view, const float ui_scale, const char* output_dir) {
 SettingsViewStates states;
 states.ui.ui_scale = ui_scale;
 states.workflows.train.output.directory = output_dir;
 states.current_view = view;
 REQUIRE((!load_settings(path, states)));
 REQUIRE((states.current_view == view));
 REQUIRE((states.ui.ui_scale == ui_scale));
 REQUIRE((states.workflows.train.output.directory == output_dir));
}
void test_persistence_rejects_unsupported_schema_and_malformed_files() {
 const std::filesystem::path temp_root = mmltk::testsupport::make_temp_root("mmltk-gui-settings-schema-test");
 const std::filesystem::path unsupported_path = temp_root / "unsupported-gui.json";
 {
  nlohmann::json unsupported;
  unsupported["schema_version"] = kGuiSettingsSchemaVersion - 1U;
  unsupported["current_view"] = 4;
  mmltk::testsupport::write_text_file(unsupported_path, unsupported.dump(2) + "\n");
 }
 assert_load_rejected_and_state_preserved(unsupported_path, mmltk::controller::contracts::FeatureId::Train, 3.0f, "/keep");
 const std::filesystem::path overflowing_schema_path = temp_root / "overflowing-schema-gui.json";
 {
  nlohmann::json overflowing_schema = default_gui_settings_document();
  overflowing_schema["schema_version"] = static_cast<std::uint64_t>(std::numeric_limits<std::uint32_t>::max()) + 1U;
  mmltk::testsupport::write_text_file(overflowing_schema_path, overflowing_schema.dump(2) + "\n");
 }
 assert_load_rejected_and_state_preserved(overflowing_schema_path, mmltk::controller::contracts::FeatureId::Validate, 2.5F, "/keep-overflowing-schema");
 const std::filesystem::path overflowing_view_path = temp_root / "overflowing-view-gui.json";
 {
  nlohmann::json overflowing_view = default_gui_settings_document();
  overflowing_view["current_view"] = static_cast<std::uint64_t>(std::numeric_limits<int>::max()) + 1U;
  mmltk::testsupport::write_text_file(overflowing_view_path, overflowing_view.dump(2) + "\n");
 }
 assert_load_rejected_and_state_preserved(overflowing_view_path, mmltk::controller::contracts::FeatureId::Predict, 2.25F, "/keep-overflowing-view");
 const std::filesystem::path malformed_path = temp_root / "malformed-gui.json";
 mmltk::testsupport::write_text_file(malformed_path, "{ this is not valid json");
 assert_load_rejected_and_state_preserved(malformed_path, mmltk::controller::contracts::FeatureId::Export, 4.0f, "/keep-malformed");
 const std::filesystem::path invalid_typed_path = temp_root / "invalid-typed-gui.json";
 nlohmann::json invalid_typed = default_gui_settings_document();
 invalid_typed["workflows"]["train"]["training"]["batch_size"] = 0;
 mmltk::testsupport::write_text_file(invalid_typed_path, invalid_typed.dump(2));
 assert_load_rejected_and_state_preserved(invalid_typed_path, mmltk::controller::contracts::FeatureId::Explore, 1.25F, "/keep-invalid-typed");
 std::error_code cleanup_error;
 std::filesystem::remove(unsupported_path, cleanup_error);
 std::filesystem::remove(overflowing_schema_path, cleanup_error);
 std::filesystem::remove(overflowing_view_path, cleanup_error);
 std::filesystem::remove(malformed_path, cleanup_error);
 std::filesystem::remove(invalid_typed_path, cleanup_error);
 std::filesystem::remove(temp_root, cleanup_error);
}
void test_persistence_repairs_catalog_and_compiled_directory_defaults() {
 const std::filesystem::path temp_root = mmltk::testsupport::make_temp_root("mmltk-gui-settings-default-repair-test");
 const std::filesystem::path settings_path = temp_root / "gui.json";
 nlohmann::json document = default_gui_settings_document();
 document["workflows"]["predict"]["model_artifacts"]["preset_name"] = "removed-preset";
 document["workflows"]["predict"]["model_artifacts"]["input"] = static_cast<int>(ModelArtifactInputKind::TensorRt);
 document["workflows"]["predict"]["model_artifacts"]["tensorrt_path"] = "/old/model.engine";
 document["workflows"]["validate"]["model_artifacts"]["preset_name"] = "rf-detr-seg-2xlarge";
 document["workflows"]["validate"]["model_artifacts"]["resolution"] = 768;
 document["workflows"]["train"]["dataset_paths"]["use_compiled_directory_defaults"] = true;
 document["workflows"]["train"]["dataset_paths"]["train_compiled_path"] = "/custom/train.bin";
 mmltk::testsupport::write_text_file(settings_path, document.dump(2));
 GuiSettingsState state = default_gui_settings_state();
 bool repair_required = false;
 REQUIRE(load_settings(settings_path, state, nullptr, &repair_required));
 CHECK(repair_required);
 CHECK(state.workflows.predict.request.preset_name == kDefaultModelPresetName);
 // CLEANUP-IGNORE: Initial load and canonical-source reselection independently require the same source kind before different retained engine paths.
 CHECK(state.workflows.predict.model_source == ModelSelectionSource::Canonical);
 CHECK(state.workflows.predict.model_input == ModelArtifactInputKind::Weights);
 CHECK(state.workflows.predict.request.tensorrt_path.empty());
 CHECK(state.workflows.validate.request.preset_name == "rf-detr-seg-xxlarge");
 CHECK_FALSE(state.workflows.train.use_compiled_directory_defaults);
 std::error_code cleanup_error;
 std::filesystem::remove(settings_path, cleanup_error);
 std::filesystem::remove(temp_root, cleanup_error);
}
void test_bounded_flat_settings_mutation_is_atomic() {
 GuiSettingsState state = default_gui_settings_state();
 state.workflows.predict.model_source = ModelSelectionSource::Custom;
 state.workflows.predict.model_input = ModelArtifactInputKind::TensorRt;
 state.workflows.predict.request.tensorrt_path = "/tmp/custom.engine";
 const auto& preset = mmltk::backend::models::rfdetr::kPresetCatalog.front();
 const auto preset_name = mmltk::frameworks::serialization::wire::FlatValue::text(preset.preset_name, mmltk::frameworks::reflection::kMaximumNameBytes);
 REQUIRE(preset_name.has_value());
 const std::vector<SettingsValueUpdate> canonical_selection{
  {.path = "workflows.predict.request.preset_name", .value = *preset_name},
  {.path = "workflows.predict.request.resolution", .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{preset.resolution}}},
  {.path = "workflows.predict.model_source", .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{0}}},
  {.path = "workflows.predict.model_input", .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{0}}},
 };
 REQUIRE(apply_gui_settings_values(state, canonical_selection));
 CHECK(state.workflows.predict.request.preset_name == preset.preset_name);
 CHECK(state.workflows.predict.request.resolution == preset.resolution);
 CHECK(state.workflows.predict.model_source == ModelSelectionSource::Canonical);
 CHECK(state.workflows.predict.model_input == ModelArtifactInputKind::Weights);
 const std::array device_id_values{mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{2}}, mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{4}}};
 const auto device_ids = mmltk::frameworks::serialization::wire::FlatValue::array(device_id_values, {.max_bytes = 16U, .max_items = device_id_values.size(), .max_depth = 1U});
 REQUIRE(device_ids.has_value());
 const bool previous_mode = state.ui.dark_mode;
 const std::array direct_flat_updates{
  SettingsValueUpdate{.path = "ui.dark_mode", .value = mmltk::frameworks::serialization::wire::FlatValue{!previous_mode}},
  SettingsValueUpdate{.path = "workflows.train.request.device_ids", .value = *device_ids},
 };
 REQUIRE(apply_gui_settings_values(state, direct_flat_updates));
 CHECK(state.ui.dark_mode != previous_mode);
 CHECK(state.workflows.train.request.device_ids == std::vector<int>({2, 4}));
 constexpr double browser_threshold = 0.42;
 const std::array browser_float_update{
  SettingsValueUpdate{.path = "workflows.annotate.threshold", .value = mmltk::frameworks::serialization::wire::FlatValue{browser_threshold}},
 };
 REQUIRE(apply_gui_settings_values(state, browser_float_update));
 CHECK(state.workflows.annotate.threshold == static_cast<float>(browser_threshold));
 const auto square_aspect = mmltk::frameworks::serialization::wire::FlatValue::text("Square", sizeof("Square") - 1U);
 REQUIRE(square_aspect.has_value());
 const std::array workspace_aspect_update{
  SettingsValueUpdate{.path = "ui.workspace_aspect_ratio", .value = *square_aspect},
 };
 REQUIRE(apply_gui_settings_values(state, workspace_aspect_update));
 CHECK(state.ui.workspace_aspect_ratio == WorkspaceAspectRatio::Square);
 const GuiSettingsState before_invalid_aspect = state;
 const std::array invalid_workspace_aspect{
  SettingsValueUpdate{.path = "ui.workspace_aspect_ratio", .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{-1}}},
 };
 CHECK_FALSE(apply_gui_settings_values(state, invalid_workspace_aspect));
 CHECK(state == before_invalid_aspect);
 const GuiSettingsState before_invalid_flat_array = state;
 const std::array<mmltk::frameworks::serialization::wire::FlatValue, 0U> no_device_ids{};
 const auto empty_device_ids = mmltk::frameworks::serialization::wire::FlatValue::array(no_device_ids, {.max_bytes = 1U, .max_items = 1U, .max_depth = 0U});
 REQUIRE(empty_device_ids.has_value());
 const std::array invalid_flat_array{
  SettingsValueUpdate{.path = "workflows.train.request.device_ids", .value = *empty_device_ids},
 };
 CHECK_FALSE(apply_gui_settings_values(state, invalid_flat_array));
 CHECK(state == before_invalid_flat_array);
 const GuiSettingsState before_invalid_batch = state;
 const std::array invalid_batch{
  SettingsValueUpdate{.path = "ui.dark_mode", .value = mmltk::frameworks::serialization::wire::FlatValue{previous_mode}},
  SettingsValueUpdate{.path = "workflows.predict.request.unknown", .value = mmltk::frameworks::serialization::wire::FlatValue{true}},
 };
 CHECK_FALSE(apply_gui_settings_values(state, invalid_batch));
 CHECK(state == before_invalid_batch);
 const std::array duplicate_batch{
  SettingsValueUpdate{.path = "ui.dark_mode", .value = mmltk::frameworks::serialization::wire::FlatValue{false}},
  SettingsValueUpdate{.path = "ui.dark_mode", .value = mmltk::frameworks::serialization::wire::FlatValue{true}},
 };
 CHECK_FALSE(apply_gui_settings_values(state, duplicate_batch));
 CHECK(state == before_invalid_batch);
 GuiSettingsState copy = state;
 CHECK(state == copy);
 copy.ui.dark_mode = !copy.ui.dark_mode;
 CHECK(state != copy);
}
void test_catalog_source_transition_normalizes_model_input_at_the_native_boundary() {
 GuiSettingsState state = default_gui_settings_state();
 state.workflows.validate.model_source = ModelSelectionSource::Custom;
 state.workflows.validate.model_input = ModelArtifactInputKind::Onnx;
 state.workflows.validate.request.onnx_path = "/tmp/validate.onnx";
 state.workflows.predict.model_source = ModelSelectionSource::Custom;
 state.workflows.predict.model_input = ModelArtifactInputKind::TensorRt;
 state.workflows.predict.request.tensorrt_path = "/tmp/predict.engine";
 REQUIRE(gui_settings_valid(state));
 const auto select_catalog_source = [&state](std::string path) {
  const std::array update{
   SettingsValueUpdate{.path = std::move(path), .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{0}}},
  };
  REQUIRE(apply_gui_settings_values(state, update));
 };
 const auto transition = [&](auto& view, std::string path) {
  view.model_source = ModelSelectionSource::Custom;
  view.model_input = ModelArtifactInputKind::None;
  REQUIRE(gui_settings_valid(state));
  select_catalog_source(std::move(path));
  CHECK(view.model_source == ModelSelectionSource::Canonical);
  CHECK(view.model_input == ModelArtifactInputKind::Weights);
 };
 transition(state.workflows.train, "workflows.train.model_source");
 transition(state.workflows.export_state, "workflows.export_state.model_source");
 transition(state.workflows.annotate, "workflows.annotate.model_source");
 transition(state.workflows.live, "workflows.live.model_source");
 select_catalog_source("workflows.validate.model_source");
 CHECK(state.workflows.validate.model_source == ModelSelectionSource::Canonical);
 CHECK(state.workflows.validate.model_input == ModelArtifactInputKind::Weights);
 CHECK(state.workflows.validate.request.onnx_path == "/tmp/validate.onnx");
 select_catalog_source("workflows.predict.model_source");
 // CLEANUP-IGNORE: Initial load and canonical-source reselection independently require the same source kind before different retained engine paths.
 CHECK(state.workflows.predict.model_source == ModelSelectionSource::Canonical);
 CHECK(state.workflows.predict.model_input == ModelArtifactInputKind::Weights);
 CHECK(state.workflows.predict.request.tensorrt_path == "/tmp/predict.engine");
 GuiSettingsState defaults = default_gui_settings_state();
 REQUIRE(defaults.ui.dark_mode);
 REQUIRE(defaults.workflows.validate.model_source == ModelSelectionSource::Canonical);
 REQUIRE(defaults.workflows.validate.model_input == ModelArtifactInputKind::Weights);
 const std::array unrelated{
  SettingsValueUpdate{.path = "ui.dark_mode", .value = mmltk::frameworks::serialization::wire::FlatValue{false}},
 };
 REQUIRE(apply_gui_settings_values(defaults, unrelated));
 CHECK_FALSE(defaults.ui.dark_mode);
 CHECK(defaults.workflows.validate.model_input == ModelArtifactInputKind::Weights);
 const GuiSettingsState before_invalid = defaults;
 const std::array invalid_custom_onnx{
  SettingsValueUpdate{.path = "workflows.validate.model_source", .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{1}}},
  SettingsValueUpdate{.path = "workflows.validate.model_input", .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{1}}},
 };
 CHECK_FALSE(apply_gui_settings_values(defaults, invalid_custom_onnx));
 CHECK(defaults == before_invalid);
}
TEST_CASE("Live selection and display settings persist independently of Predict and Export", "[gui][settings][live]") {
 auto settings = default_gui_settings_state();
 const auto defaults = snapshot_gui_settings(settings);
 auto& live = settings.workflows.live;
 CHECK(live.request.device_id == 0);
 CHECK(live.video_device_path == "/dev/video0");
 CHECK(live.request.preset_name == "rf-detr-seg-nano");
 CHECK(live.request.resolution == 312);
 CHECK(live.capture_transport.camera == mmltk::backend::media::capture::CaptureTransport::Auto);
 live.request.device_id = 3;
 live.video_device_path = "/dev/video72";
 CHECK_FALSE(live.enable_model);
 CHECK(live.engine == mmltk::backend::models::rfdetr::InferenceArtifactKind::TensorRt);
 live.rate_cap = {60000, 1001};
 live.enable_model = true;
 live.engine = mmltk::backend::models::rfdetr::InferenceArtifactKind::TensorRt;
 live.request.onnx_path = "/example/stream.onnx";
 live.model_input = ModelArtifactInputKind::Onnx;
 live.model_source = ModelSelectionSource::Custom;
 live.display = {.confidence = 0.85F, .labels = false, .masks = false, .boxes = false, .skeletons = true, .uncertainty = true};
 auto document = snapshot_gui_settings(settings);
 CHECK(document["workflows"]["predict"] == defaults["workflows"]["predict"]);
 CHECK(document["workflows"]["export"] == defaults["workflows"]["export"]);
 auto restored = default_gui_settings_state();
 apply_gui_settings(document, restored);
 CHECK(restored == settings);
 document["workflows"]["live"] = {{"display", {{"labels", false}}}, {"rate_cap", {{"numerator", 48}}}};
 restored = default_gui_settings_state();
 apply_gui_settings(document, restored);
 auto expected = default_gui_settings_state();
 expected.workflows.live.display.labels = false;
 expected.workflows.live.rate_cap.numerator = 48;
 CHECK(restored == expected);
 document["workflows"].erase("live");
 restored = default_gui_settings_state();
 apply_gui_settings(document, restored);
 CHECK(restored == default_gui_settings_state());
}
void test_model_selection_settings_validation_exhausts_canonical_compatibility() {
 const auto validate_case = [](const FeatureId workflow, const ModelSelectionSource source, const ModelArtifactInputKind input, const bool build_tensorrt) {
  GuiSettingsState state = default_gui_settings_state();
  const ModelArtifactSelectionState artifacts{
   .weights_path = "/tmp/model.pt",
   .onnx_path = "/tmp/model.onnx",
   .tensorrt_path = "/tmp/model.engine",
   .preset_name = std::string{kDefaultModelPresetName},
   .resolution = kDefaultModelResolution,
   .source = source,
   .input = input,
  };
  switch (workflow) {
   case FeatureId::Train: apply_model_artifacts(state.workflows.train, artifacts); break;
   case FeatureId::Validate: apply_model_artifacts(state.workflows.validate, artifacts); break;
   case FeatureId::Live: apply_model_artifacts(state.workflows.live, artifacts); break;
   case FeatureId::Predict: apply_model_artifacts(state.workflows.predict, artifacts); break;
   case FeatureId::Export:
    state.workflows.export_state.build_tensorrt = build_tensorrt;
    apply_model_artifacts(state.workflows.export_state, artifacts);
    break;
   case FeatureId::Annotate:
   case FeatureId::Explore: FAIL("test case requires a ModelSystem workflow");
  }
  const bool expected = input == ModelArtifactInputKind::None || model_selection_compatible(workflow, source, input);
  CHECK(gui_settings_valid(state) == expected);
 };
 for (const auto workflow : {FeatureId::Train, FeatureId::Validate, FeatureId::Predict, FeatureId::Live}) {
  for (const auto source : {ModelSelectionSource::Canonical, ModelSelectionSource::Custom}) {
   for (const auto input : {ModelArtifactInputKind::Weights, ModelArtifactInputKind::Onnx, ModelArtifactInputKind::TensorRt, ModelArtifactInputKind::None}) {
    validate_case(workflow, source, input, false);
   }
  }
 }
 for (const bool build_tensorrt : {false, true}) {
  for (const auto source : {ModelSelectionSource::Canonical, ModelSelectionSource::Custom}) {
   for (const auto input : {ModelArtifactInputKind::Weights, ModelArtifactInputKind::Onnx, ModelArtifactInputKind::TensorRt, ModelArtifactInputKind::None}) {
    validate_case(FeatureId::Export, source, input, build_tensorrt);
   }
  }
 }
 GuiSettingsState annotation = default_gui_settings_state();
 annotation.workflows.annotate.model_source = ModelSelectionSource::Custom;
 annotation.workflows.annotate.model_input = ModelArtifactInputKind::TensorRt;
 annotation.workflows.annotate.tensorrt_path = "/tmp/annotation.engine";
 CHECK(gui_settings_valid(annotation));
 CHECK_FALSE(model_selection_workflow_supported(FeatureId::Annotate));
 annotation.workflows.annotate.model_source = ModelSelectionSource::Canonical;
 CHECK_FALSE(gui_settings_valid(annotation));
 annotation.workflows.annotate.model_input = ModelArtifactInputKind::None;
 CHECK(gui_settings_valid(annotation));
}
void test_gui_json_persistence_enforces_reflected_field_policies() {
 const GuiSettingsState defaults = default_gui_settings_state();
 REQUIRE(gui_settings_valid(defaults));
 auto train = defaults.workflows.train.request;
 REQUIRE_FALSE(mmltk::frameworks::reflection::validate_reflected_fields(train).has_value());
 train.recipe.lr = std::numeric_limits<double>::quiet_NaN();
 CHECK(mmltk::frameworks::reflection::validate_reflected_fields(train).has_value());
 auto predict = defaults.workflows.predict.request;
 REQUIRE_FALSE(mmltk::frameworks::reflection::validate_reflected_fields(predict).has_value());
 predict.threshold = -0.01F;
 CHECK(mmltk::frameworks::reflection::validate_reflected_fields(predict).has_value());
 struct PersistenceCase {
  std::string_view name;
  void (*mutate)(nlohmann::json&);
  bool accepted;
  bool repaired;
 };
 const std::array persistence_cases{
  PersistenceCase{
   "legacy tooltip defaults",
   [](nlohmann::json& document) {
  document["ui"].erase("show_tooltips");
  document["ui"].erase("tooltip_delay_ms");
 }, true, true
  },
  PersistenceCase{"immediate tooltip", [](nlohmann::json& document) { document["ui"]["tooltip_delay_ms"] = 0; }, true, false},
  PersistenceCase{"negative tooltip delay", [](nlohmann::json& document) { document["ui"]["tooltip_delay_ms"] = -1; }, true, true},
  PersistenceCase{"fractional tooltip delay", [](nlohmann::json& document) { document["ui"]["tooltip_delay_ms"] = 0.5; }, false, false},
  PersistenceCase{"signed endpoint", [](nlohmann::json& document) { document["ui"]["annotation_brush_radius"] = kMaxAnnotationBrushRadius; }, true, false},
  PersistenceCase{"signed outside", [](nlohmann::json& document) { document["ui"]["annotation_brush_radius"] = kMaxAnnotationBrushRadius + 1; }, true, true},
  PersistenceCase{"unsigned endpoint", [](nlohmann::json& document) { document["workflows"]["explore"]["min_instances"] = 10'000U; }, true, false},
  PersistenceCase{"unsigned outside", [](nlohmann::json& document) { document["workflows"]["explore"]["min_instances"] = 10'001U; }, true, true},
  PersistenceCase{"unsigned conversion overflow", [](nlohmann::json& document) { document["workflows"]["explore"]["min_instances"] = std::numeric_limits<std::uint64_t>::max(); }, false, false},
  PersistenceCase{"float endpoint", [](nlohmann::json& document) { document["ui"]["ui_scale"] = 1.75F; }, true, false},
  PersistenceCase{"float outside", [](nlohmann::json& document) { document["ui"]["ui_scale"] = 1.7501F; }, true, true},
  PersistenceCase{"nonfinite JSON representation", [](nlohmann::json& document) { document["ui"]["ui_scale"] = nullptr; }, false, false},
  PersistenceCase{
   "path endpoint",
   [](nlohmann::json& document) {
  document["workflows"]["train"]["output"]["automatic"] = false;
  document["workflows"]["train"]["output"]["directory"] = std::string(mmltk::frameworks::reflection::kMaximumPathBytes, 'x');
 }, true, false
  },
  PersistenceCase{
   "path outside",
   [](nlohmann::json& document) {
  document["workflows"]["train"]["output"]["automatic"] = false;
  document["workflows"]["train"]["output"]["directory"] = std::string(mmltk::frameworks::reflection::kMaximumPathBytes + 1U, 'x');
 }, false, false
  },
  PersistenceCase{
   "container endpoint",
   [](nlohmann::json& document) {
  auto& ids = document["workflows"]["train"]["training"]["local_device_ids"];
  ids = nlohmann::json::array();
  for (std::size_t index = 0U; index < mmltk::backend::models::rfdetr::kMaximumTrainingDevices; ++index) { ids.push_back(index); }
 }, true, false
  },
  PersistenceCase{
   "container outside",
   [](nlohmann::json& document) {
  auto& ids = document["workflows"]["train"]["training"]["local_device_ids"];
  ids = nlohmann::json::array();
  for (std::size_t index = 0U; index <= mmltk::backend::models::rfdetr::kMaximumTrainingDevices; ++index) { ids.push_back(index); }
 }, false, false
  },
  PersistenceCase{
   "transport must not wrap into the native experiment",
   [](nlohmann::json& document) {
  auto& selection = document["workflows"]["train"]["training"];
  selection["local_device_ids"] = {0, 1};
  selection["worker_devices"] = {0, 0, 1, 1};
  selection["transport"] = 258;
 }, false, false
  },
  PersistenceCase{"unregistered training transport", [](nlohmann::json& document) { document["workflows"]["train"]["training"]["transport"] = 4; }, false, false},
  PersistenceCase{"container element conversion overflow", [](nlohmann::json& document) {
  document["workflows"]["train"]["training"]["local_device_ids"] = nlohmann::json::array({static_cast<std::uint64_t>(std::numeric_limits<int>::max()) + 1U});
 }, false, false},
 };
 mmltk::testsupport::ScopedTempDir persistence_root("mmltk-field-policy-persistence");
 std::size_t persistence_index = 0U;
 for (const auto& test : persistence_cases) {
  nlohmann::json document = default_gui_settings_document();
  test.mutate(document);
  const std::filesystem::path path = persistence_root.path() / ("case-" + std::to_string(persistence_index++) + ".json");
  mmltk::testsupport::write_text_file(path, document.dump());
  GuiSettingsState materialized = defaults;
  bool repaired = false;
  CAPTURE(test.name);
  CHECK(load_settings(path, materialized, nullptr, &repaired) == test.accepted);
  if (test.accepted) {
   CHECK(gui_settings_valid(materialized));
   CHECK(repaired == test.repaired);
  } else
   CHECK(materialized == defaults);
 }
}
void test_explore_class_capacity_is_canonical_across_persistence_and_reflection() {
 constexpr auto filter_policy = mmltk::frameworks::reflection::policy_of_member<&mmltk::controller::ExploreClassSelection::classes>();
 constexpr std::size_t sample_capacity = std::tuple_size_v<decltype(std::declval<ExploreViewState>().sample_classes)>;
 constexpr std::size_t overlay_capacity = std::tuple_size_v<decltype(std::declval<ExploreViewState>().overlay_classes)>;
 CHECK(filter_policy.maximum_items == mmltk::controller::kExploreClassCapacity);
 CHECK(sample_capacity == filter_policy.maximum_items);
 CHECK(overlay_capacity == filter_policy.maximum_items);
}
void test_explore_settings_projection_covers_every_scalar_in_both_directions() {
 for (std::size_t selected = 0U; selected < 4U; ++selected) {
  ExploreViewState one_hot;
  one_hot.require_boxes = selected == 0U;
  one_hot.require_masks = selected == 1U;
  one_hot.show_boxes = selected == 2U;
  one_hot.show_masks = selected == 3U;
  mmltk::controller::ExploreFilterUpdate projected;
  ExploreSettingsProjection::Project(one_hot, projected);
  CHECK(projected.filter.require_boxes == (selected == 0U));
  CHECK(projected.filter.require_masks == (selected == 1U));
  CHECK(projected.overlay.show_boxes == (selected == 2U));
  CHECK(projected.overlay.show_masks == (selected == 3U));
  ExploreViewState restored;
  ExploreSettingsProjection::Visit([&]<auto Setting, auto Filter>() {
   mmltk::frameworks::reflection::access<ExploreViewState, Setting>(restored) = mmltk::frameworks::reflection::access<const mmltk::controller::ExploreFilterUpdate, Filter>(projected);
  });
  CHECK(restored.require_boxes == (selected == 0U));
  CHECK(restored.require_masks == (selected == 1U));
  CHECK(restored.show_boxes == (selected == 2U));
  CHECK(restored.show_masks == (selected == 3U));
 }
 ExploreViewState settings;
 settings.require_boxes = true;
 settings.require_masks = false;
 settings.min_instances = 3U;
 settings.max_instances = 29U;
 settings.min_compiled_index = 41U;
 settings.max_compiled_index = 4'091U;
 settings.order = ExploreOrder::Shuffled;
 settings.shuffle_seed = 0x1234'5678U;
 settings.show_boxes = false;
 settings.show_masks = true;
 mmltk::controller::ExploreFilterUpdate filter;
 ExploreSettingsProjection::Visit([&]<auto Setting, auto Filter>() {
  mmltk::frameworks::reflection::access<mmltk::controller::ExploreFilterUpdate, Filter>(filter) = mmltk::frameworks::reflection::access<const ExploreViewState, Setting>(settings);
 });
 CHECK(filter.filter.require_boxes);
 CHECK_FALSE(filter.filter.require_masks);
 CHECK(filter.filter.minimum_instances == 3U);
 CHECK(filter.filter.maximum_instances == 29U);
 CHECK(filter.filter.minimum_compiled_index == 41U);
 CHECK(filter.filter.maximum_compiled_index == 4'091U);
 CHECK(filter.filter.order == ExploreOrder::Shuffled);
 CHECK(filter.filter.shuffle_seed == 0x1234'5678U);
 CHECK_FALSE(filter.overlay.show_boxes);
 CHECK(filter.overlay.show_masks);
 filter.filter.require_boxes = false;
 filter.filter.require_masks = true;
 filter.filter.minimum_instances = 5U;
 filter.filter.maximum_instances = 31U;
 filter.filter.minimum_compiled_index = 43U;
 filter.filter.maximum_compiled_index = 4'093U;
 filter.filter.order = ExploreOrder::Sequential;
 filter.filter.shuffle_seed = 0x8765'4321U;
 filter.overlay.show_boxes = true;
 filter.overlay.show_masks = false;
 ExploreSettingsProjection::Visit([&]<auto Setting, auto Filter>() {
  mmltk::frameworks::reflection::access<ExploreViewState, Setting>(settings) = mmltk::frameworks::reflection::access<const mmltk::controller::ExploreFilterUpdate, Filter>(filter);
 });
 CHECK_FALSE(settings.require_boxes);
 CHECK(settings.require_masks);
 CHECK(settings.min_instances == 5U);
 CHECK(settings.max_instances == 31U);
 CHECK(settings.min_compiled_index == 43U);
 CHECK(settings.max_compiled_index == 4'093U);
 CHECK(settings.order == ExploreOrder::Sequential);
 CHECK(settings.shuffle_seed == 0x8765'4321U);
 CHECK(settings.show_boxes);
 CHECK_FALSE(settings.show_masks);
}
void test_explore_class_catalog_identity_is_ordered_and_deterministic() {
 const std::array first{
  mmltk::backend::data::catalog::ClassName{.value = "person"},
  mmltk::backend::data::catalog::ClassName{.value = "vehicle"},
 };
 const std::array same = first;
 const std::array reordered{
  mmltk::backend::data::catalog::ClassName{.value = "vehicle"},
  mmltk::backend::data::catalog::ClassName{.value = "person"},
 };
 const std::array repartitioned{
  mmltk::backend::data::catalog::ClassName{.value = "personvehicle"},
 };
 CHECK(mmltk::controller::explore_class_catalog_identity(first) == mmltk::controller::explore_class_catalog_identity(same));
 CHECK(mmltk::controller::explore_class_catalog_identity(first) != mmltk::controller::explore_class_catalog_identity(reordered));
 CHECK(mmltk::controller::explore_class_catalog_identity(first) != mmltk::controller::explore_class_catalog_identity(repartitioned));
}
void test_explore_class_catalog_identity_rejects_generic_settings_mutation() {
 GuiSettingsState state = default_gui_settings_state();
 state.workflows.explore.class_catalog_identity = 0x1234U;
 const std::array update{
  SettingsValueUpdate{
   .path = "workflows.explore.class_catalog_identity",
   .value = mmltk::frameworks::serialization::wire::FlatValue{std::uint64_t{0x5678U}},
  },
 };
 CHECK_FALSE(apply_gui_settings_values(state, update));
 CHECK(state.workflows.explore.class_catalog_identity == 0x1234U);
}
void test_opaque_recipe_mask_rejects_generic_settings_mutation_atomically() {
 GuiSettingsState state = default_gui_settings_state();
 const GuiSettingsState before = state;
 const std::array update{
  SettingsValueUpdate{
   .path = "workflows.train.request.recipe.overrides.mask",
   .value = mmltk::frameworks::serialization::wire::FlatValue{std::uint64_t{1U}},
  },
 };
 CHECK_FALSE(apply_gui_settings_values(state, update));
 CHECK(state == before);
}
void test_training_supervision_relation_is_enforced_by_generic_settings_validity() {
 const auto match_free = mmltk::frameworks::serialization::wire::FlatValue::text("MatchFree", sizeof("MatchFree") - 1U);
 REQUIRE(match_free.has_value());
 const auto zero = mmltk::frameworks::serialization::wire::FlatValue{0.0};
 const auto one = mmltk::frameworks::serialization::wire::FlatValue{1.0};
 GuiSettingsState valid_ablation = default_gui_settings_state();
 const std::array one_zero_updates{
  SettingsValueUpdate{.path = "workflows.train.request.training_supervision.assignment", .value = *match_free},
  SettingsValueUpdate{.path = "workflows.train.request.training_supervision.match_free.correspondence_weight", .value = zero},
  SettingsValueUpdate{.path = "workflows.train.request.training_supervision.match_free.query_weight", .value = one},
 };
 REQUIRE(apply_gui_settings_values(valid_ablation, one_zero_updates));
 CHECK(gui_settings_valid(valid_ablation));
 CHECK(valid_ablation.workflows.train.request.training_supervision.match_free.correspondence_weight == 0.0F);
 const GuiSettingsState before_rejected_edit = valid_ablation;
 const std::array second_zero{
  SettingsValueUpdate{.path = "workflows.train.request.training_supervision.match_free.query_weight", .value = zero},
 };
 // CLEANUP-IGNORE: Distinct invalid edits independently assert atomic rejection of their own settings candidates.
 CHECK_FALSE(apply_gui_settings_values(valid_ablation, second_zero));
 CHECK(valid_ablation == before_rejected_edit);
 GuiSettingsState rejected_batch = default_gui_settings_state();
 const GuiSettingsState before_rejected_batch = rejected_batch;
 const std::array both_zero_updates{
  SettingsValueUpdate{.path = "workflows.train.request.training_supervision.assignment", .value = *match_free},
  SettingsValueUpdate{.path = "workflows.train.request.training_supervision.match_free.correspondence_weight", .value = zero},
  SettingsValueUpdate{.path = "workflows.train.request.training_supervision.match_free.query_weight", .value = zero},
 };
 // CLEANUP-IGNORE: Distinct invalid edits independently assert atomic rejection of their own settings candidates.
 CHECK_FALSE(apply_gui_settings_values(rejected_batch, both_zero_updates));
 CHECK(rejected_batch == before_rejected_batch);
 GuiSettingsState invalid_persistence_candidate = default_gui_settings_state();
 invalid_persistence_candidate.workflows.train.request.training_supervision.assignment = TrainAssignmentKind::MatchFree;
 invalid_persistence_candidate.workflows.train.request.training_supervision.match_free.correspondence_weight = 0.0F;
 invalid_persistence_candidate.workflows.train.request.training_supervision.match_free.query_weight = 0.0F;
 CHECK_FALSE(gui_settings_valid(invalid_persistence_candidate));
 mmltk::testsupport::ScopedTempDir persistence_root{"mmltk-training-supervision-settings"};
 auto [location, settings] = mmltk::controller::test_support::LoadedSettingsFixture{SettingsLocation{(persistence_root.path() / "gui.json").string()}};
 SettingsUpdateRequest persisted_ablation;
 persisted_ablation.updates.assign(one_zero_updates.begin(), one_zero_updates.end());
 const auto persisted = settings.Update(std::move(persisted_ablation));
 CHECK(persisted.settings_state == valid_ablation);
 mmltk::controller::SettingsSystem reloaded;
 REQUIRE(reloaded.Load(location).applied());
 CHECK(reloaded.snapshot().settings_state == valid_ablation);
 SettingsUpdateRequest rejected_persistence;
 rejected_persistence.updates.assign(second_zero.begin(), second_zero.end());
 CHECK_THROWS_AS(settings.Update(std::move(rejected_persistence)), mmltk::controller::contracts::InvalidIntentError);
 CHECK(settings.snapshot() == persisted);
 mmltk::controller::SettingsSystem reloaded_after_rejection;
 REQUIRE(reloaded_after_rejection.Load(location).applied());
 CHECK(reloaded_after_rejection.snapshot() == persisted);
}
void test_schema_v9_training_supervision_round_trip_defaults_and_atomic_rejection() {
 GuiSettingsState state = default_gui_settings_state();
 auto& supervision = state.workflows.train.request.training_supervision;
 supervision.assignment = TrainAssignmentKind::MatchFree;
 supervision.match_free = {.rho = 0.625F, .correspondence_weight = 0.75F, .query_weight = 1.25F};
 supervision.denoising = {
  .enabled = true,
  .groups = 10U,
  .label_noise_ratio = 0.3F,
  .center_noise_scale = 0.45F,
  .size_noise_scale = 0.35F,
 };
 const nlohmann::json saved = snapshot_gui_settings(state);
 const auto& persisted = saved.at("workflows").at("train").at("training").at("training_supervision");
 CHECK(persisted.at("assignment") == "match-free");
 CHECK(persisted.at("match_free").at("rho") == 0.625F);
 CHECK(persisted.at("denoising").at("enabled") == true);
 CHECK(persisted.at("denoising").at("groups") == 10U);
 GuiSettingsState round_trip = default_gui_settings_state();
 apply_gui_settings(saved, round_trip);
 CHECK(round_trip.workflows.train.request.training_supervision == supervision);
 nlohmann::json missing = saved;
 missing["workflows"]["train"]["training"].erase("training_supervision");
 apply_gui_settings(missing, round_trip);
 CHECK(round_trip.workflows.train.request.training_supervision == mmltk::backend::models::rfdetr::TrainingSupervisionConfig{});
 for (const nlohmann::json& malformed :
  {nlohmann::json{"not-an-object"},
   nlohmann::json{
    {"assignment", "match-free"}, {"match_free", {{"rho", 0.0}, {"correspondence_weight", 1.0}, {"query_weight", 1.0}}},
    {"denoising", {{"enabled", false}, {"groups", 5}, {"label_noise_ratio", 0.2}, {"center_noise_scale", 0.4}, {"size_noise_scale", 0.4}}}
   },
   nlohmann::json{
    {"assignment", "match-free"}, {"match_free", {{"rho", 0.5}, {"correspondence_weight", 0.0}, {"query_weight", 0.0}}},
    {"denoising", {{"enabled", false}, {"groups", 5}, {"label_noise_ratio", 0.2}, {"center_noise_scale", 0.4}, {"size_noise_scale", 0.4}}}
   }}) {
  nlohmann::json invalid = saved;
  invalid["workflows"]["train"]["training"]["training_supervision"] = malformed;
  const GuiSettingsState before = round_trip;
  CHECK_THROWS(apply_gui_settings(invalid, round_trip));
  CHECK(round_trip == before);
 }
}
void test_startup_transport_override_is_session_local_in_both_directions() {
 namespace rf = mmltk::backend::models::rfdetr;
 using mmltk::backend::data::SourceTransfer;
 for (const bool h2d : {false, true}) {
  mmltk::testsupport::ScopedTempDir persistence_root{"mmltk-startup-transport-settings"};
  const SettingsLocation location{(persistence_root.path() / "gui.json").string()};
  auto persisted_state = default_gui_settings_state();
  rf::DeploymentBuild build{
   .precision = rf::DeploymentPrecision::MixedInt8Float16,
   .calibration = rf::DeploymentCalibration{.source = rf::CalibrationSource::TrainingSplit, .path = {}, .source_transfer = SourceTransfer::DmaRequired}
  };
  persisted_state.workflows.train.request.deployment = build;
  persisted_state.workflows.train.request.source_transfer = mmltk::backend::data::legacy_transfer(!h2d);
  persisted_state.workflows.validate.request.source_transfer = mmltk::backend::data::legacy_transfer(!h2d);
  persisted_state.workflows.predict.request.source_transfer = mmltk::backend::data::legacy_transfer(!h2d);
  persisted_state.workflows.explore.source_transfer = mmltk::backend::data::legacy_transfer(!h2d);
  std::ofstream file{std::string{location.value()}};
  file << snapshot_gui_settings(persisted_state).dump();
  file.close();
  mmltk::controller::SettingsSystem persisted;
  REQUIRE(persisted.Load(location).applied());
  persisted_state = persisted.snapshot().settings_state;
  CHECK(persisted_state.workflows.train.request.deployment == build);
  mmltk::controller::SettingsSystem overridden;
  REQUIRE(overridden.Load(location, mmltk::backend::data::legacy_transfer(h2d)).applied());
  const auto inspected = overridden.Setup({});
  CHECK(inspected.source_override == mmltk::backend::data::legacy_transfer(h2d));
  CHECK(inspected.saved_explore.source_transfer == persisted_state.workflows.explore.source_transfer);
  const auto selected = overridden.snapshot().settings_state;
  build.calibration->source_transfer = mmltk::backend::data::legacy_transfer(h2d);
  CHECK(selected.workflows.train.request.deployment == build);
  CHECK_FALSE(selected.workflows.predict.request.deployment);
  CHECK(selected.workflows.train.request.source_transfer == mmltk::backend::data::legacy_transfer(h2d));
  CHECK(selected.workflows.validate.request.source_transfer == mmltk::backend::data::legacy_transfer(h2d));
  CHECK(selected.workflows.predict.request.source_transfer == mmltk::backend::data::legacy_transfer(h2d));
  CHECK(selected.workflows.explore.source_transfer == mmltk::backend::data::legacy_transfer(h2d));
  CHECK(overridden.explore_settings_candidate().loading.source_transfer == mmltk::backend::data::legacy_transfer(h2d));
  const auto facts = overridden.materialization_facts();
  CHECK(facts.settings.workflows.train.request.deployment == build);
  CHECK(facts.settings.workflows.train.request.source_transfer == mmltk::backend::data::legacy_transfer(h2d));
  SettingsUpdateRequest edit;
  edit.updates.push_back({.path = "ui.dark_mode", .value = mmltk::frameworks::serialization::wire::FlatValue{false}});
  REQUIRE(apply_gui_settings_values(persisted_state, std::span{edit.updates}));
  static_cast<void>(overridden.Update(std::move(edit)));
  mmltk::controller::SettingsSystem reloaded;
  REQUIRE(reloaded.Load(location).applied());
  CHECK(reloaded.snapshot().settings_state == persisted_state);
  CHECK(overridden.snapshot().settings_state.workflows.explore.source_transfer == mmltk::backend::data::legacy_transfer(h2d));
 }
}
void test_explore_preview_candidate_is_atomic_and_persists_native_modes() {
 mmltk::testsupport::ScopedTempDir persistence_root{"mmltk-explore-preview-settings"};
 auto [location, settings] = mmltk::controller::test_support::LoadedSettingsFixture{SettingsLocation{(persistence_root.path() / "gui.json").string()}};
 const auto initial = settings.explore_settings_candidate();
 CHECK_FALSE(initial.augmentation_preview_enabled);
 CHECK_FALSE(initial.show_original_dimensions);
 CHECK(mmltk::backend::models::rfdetr::gpu_augmentation_config_valid(initial.augmentation));
 const auto preview = settings.Update(initial, {.augmentation_enabled = true});
 CHECK(preview.version > initial.version);
 CHECK(preview.augmentation_preview_enabled);
 CHECK(preview.augmentation.enabled == initial.augmentation.enabled);
 CHECK_THROWS_AS(settings.Update(initial, {.show_original_dimensions = true}), mmltk::controller::contracts::BusyError);
 const auto detail = settings.Update(preview, {.show_original_dimensions = true});
 CHECK(detail.version > preview.version);
 CHECK(detail.augmentation_preview_enabled);
 CHECK(detail.show_original_dimensions);
 CHECK_THROWS_AS(settings.Update(initial, {.preferences = mmltk::controller::ExploreFilterUpdate{}}), mmltk::controller::contracts::BusyError);
 const auto filtered = settings.Update(detail, {.preferences = mmltk::controller::ExploreFilterUpdate{.filter = {.minimum_instances = 1U}, .overlay = {.show_boxes = false, .show_labels = false}}});
 CHECK(filtered.version > detail.version);
 CHECK(filtered.preferences.policy.filter.minimum_instances == 1U);
 CHECK_FALSE(filtered.preferences.policy.overlay.show_boxes);
 CHECK_FALSE(filtered.preferences.policy.overlay.show_labels);
 mmltk::controller::SettingsSystem reloaded;
 REQUIRE(reloaded.Load(location).applied());
 const auto restored = reloaded.explore_settings_candidate();
 CHECK(restored.augmentation_preview_enabled);
 CHECK(restored.show_original_dimensions);
 CHECK_FALSE(restored.preferences.policy.overlay.show_labels);
}
void test_copy_paste_default_and_persisted_overrides() {
 mmltk::testsupport::ScopedTempDir root{"mmltk-copy-paste-settings"};
 auto [location, settings] = mmltk::controller::test_support::LoadedSettingsFixture{SettingsLocation{(root.path() / "gui.json").string()}};
 CHECK(settings.explore_settings_candidate().augmentation.copy_paste_probability == .80F);
 for (const float probability : {0.F, .30F, .50F, 1.F}) {
  SettingsUpdateRequest request;
  request.updates.push_back({.path = "workflows.train.request.gpu_augmentation.copy_paste_probability", .value = mmltk::frameworks::serialization::wire::FlatValue{static_cast<double>(probability)}});
  (void)settings.Update(std::move(request));
  mmltk::controller::SettingsSystem reloaded;
  REQUIRE(reloaded.Load(location).applied());
  CHECK(reloaded.explore_settings_candidate().augmentation.copy_paste_probability == probability);
 }
 (void)settings.Reset({});
 CHECK(settings.explore_settings_candidate().augmentation.copy_paste_probability == .80F);
 mmltk::controller::SettingsSystem reset_reloaded;
 REQUIRE(reset_reloaded.Load(location).applied());
 CHECK(reset_reloaded.explore_settings_candidate().augmentation.copy_paste_probability == .80F);
}
void test_apply_current_copy_paste_preference() {
 const auto* gate = std::getenv("MMLTK_ACCEPT_APPLY_COPY_PASTE_DEFAULT");
 if (gate == nullptr || std::string_view{gate} != "1") SKIP("current saved preferences require explicit acceptance authorization");
 const auto path = std::filesystem::current_path() / ".mmltk-data" / "gui.json";
 REQUIRE(std::filesystem::is_regular_file(path));
 const SettingsLocation location{path.string()};
 mmltk::controller::SettingsSystem settings;
 REQUIRE(settings.Load(location).applied());
 auto expected = settings.snapshot().settings_state;
 expected.workflows.train.request.gpu_augmentation.copy_paste_probability = .80F;
 SettingsUpdateRequest request;
 request.updates.push_back({.path = "workflows.train.request.gpu_augmentation.copy_paste_probability", .value = mmltk::frameworks::serialization::wire::FlatValue{static_cast<double>(.80F)}});
 const bool updated_only_requested_preference = settings.Update(std::move(request)).settings_state == expected;
 REQUIRE(updated_only_requested_preference);
 mmltk::controller::SettingsSystem reloaded;
 REQUIRE(reloaded.Load(location).applied());
 const bool persisted_only_requested_preference = reloaded.snapshot().settings_state == expected;
 CHECK(persisted_only_requested_preference);
}
}  // namespace
TEST_CASE("canonical recipe and independent overrides persist without flat copies", "[gui][settings]") { test_canonical_recipe_round_trip_and_scoped_overrides(); }
TEST_CASE("schema nine recipe masks retain every exact field meaning", "[gui][settings]") { test_recipe_override_masks_keep_the_schema_nine_meanings(); }
TEST_CASE("partial current recipe preserves every member and repairs unknowns", "[gui][settings]") { test_partial_current_recipe_preserves_each_missing_member_and_repairs_unknowns(); }
TEST_CASE("current recipe rejects invalid values and historical encodings atomically", "[gui][settings]") { test_current_recipe_malformed_values_and_historical_encodings_reject_atomically(); }
TEST_CASE("test_ui_settings_round_trip", "[gui][settings]") { test_ui_settings_round_trip(); }
TEST_CASE("test_fresh_defaults_use_capture_only_annotate", "[gui][settings]") { test_fresh_defaults_use_capture_only_annotate(); }
TEST_CASE("test_model_input_load_normalizes_invalid_values_by_workflow", "[gui][settings]") { test_model_input_load_normalizes_invalid_values_by_workflow(); }
TEST_CASE("test_persistence_rejects_unsupported_schema_and_malformed_files", "[gui][settings]") { test_persistence_rejects_unsupported_schema_and_malformed_files(); }
// CLEANUP-IGNORE: Each named settings behavior remains independently registered with the native test inventory.
TEST_CASE("test_persistence_repairs_catalog_and_compiled_directory_defaults", "[gui][settings]") { test_persistence_repairs_catalog_and_compiled_directory_defaults(); }
TEST_CASE("test_bounded_flat_settings_mutation_is_atomic", "[gui][settings]") { test_bounded_flat_settings_mutation_is_atomic(); }
TEST_CASE("test_catalog_source_transition_normalizes_model_input_at_the_native_boundary", "[gui][settings]") { test_catalog_source_transition_normalizes_model_input_at_the_native_boundary(); }
TEST_CASE("test_model_selection_settings_validation_exhausts_canonical_compatibility", "[gui][settings]") { test_model_selection_settings_validation_exhausts_canonical_compatibility(); }
TEST_CASE("test_gui_json_persistence_enforces_reflected_field_policies", "[gui][settings]") { test_gui_json_persistence_enforces_reflected_field_policies(); }
TEST_CASE("test_explore_class_capacity_is_canonical_across_persistence_and_reflection", "[gui][settings]") { test_explore_class_capacity_is_canonical_across_persistence_and_reflection(); }
TEST_CASE("test_explore_settings_projection_covers_every_scalar_in_both_directions", "[gui][settings]") { test_explore_settings_projection_covers_every_scalar_in_both_directions(); }
TEST_CASE("test_explore_class_catalog_identity_is_ordered_and_deterministic", "[gui][settings]") { test_explore_class_catalog_identity_is_ordered_and_deterministic(); }
TEST_CASE("test_explore_class_catalog_identity_rejects_generic_settings_mutation", "[gui][settings]") { test_explore_class_catalog_identity_rejects_generic_settings_mutation(); }
TEST_CASE("test_opaque_recipe_mask_rejects_generic_settings_mutation_atomically", "[gui][settings]") { test_opaque_recipe_mask_rejects_generic_settings_mutation_atomically(); }
TEST_CASE("test_training_supervision_relation_is_enforced_by_generic_settings_validity", "[gui][settings][training_supervision]") {
 test_training_supervision_relation_is_enforced_by_generic_settings_validity();
}
TEST_CASE("test_schema_v9_training_supervision_round_trip_defaults_and_atomic_rejection", "[gui][settings][training_supervision]") {
 test_schema_v9_training_supervision_round_trip_defaults_and_atomic_rejection();
}
TEST_CASE("test_startup_transport_override_is_session_local_in_both_directions", "[gui][settings]") { test_startup_transport_override_is_session_local_in_both_directions(); }
TEST_CASE("test_explore_preview_candidate_is_atomic_and_persists_native_modes", "[gui][settings][explore]") { test_explore_preview_candidate_is_atomic_and_persists_native_modes(); }
TEST_CASE("Historical loader choices migrate once without overriding current source intent", "[gui][settings][transport]") {
 using namespace mmltk::backend::data;
 for (const bool h2d : {true, false}) {
  auto state = default_gui_settings_state();
  auto saved = snapshot_gui_settings(state);
  auto& workflows = saved.at("workflows");
  auto old = [&](nlohmann::json& fields) {
   fields.erase("source_transfer");
   fields.erase("legacy_preference");
   fields["h2d_dataloader"] = h2d;
  };
  for (const auto* name : {"train", "validate", "predict"}) old(workflows.at(name).at("execution"));
  old(workflows.at("explore"));
  apply_gui_settings(saved, state);
  auto check = [&](const DataLoadingOptions& options) {
   CHECK(options.source_transfer == SourceTransfer::Auto);
   CHECK(options.legacy_preference == legacy_transfer(h2d));
   CHECK(options.comparison() == legacy_transfer(h2d));
  };
  check(state.workflows.train.request);
  check(state.workflows.validate.request);
  check(state.workflows.predict.request);
  check(state.workflows.explore);
  const auto migrated = snapshot_gui_settings(state);
  CHECK(migrated.dump().find("h2d_dataloader") == std::string::npos);
  workflows.at("explore")["source_transfer"] = static_cast<int>(SourceTransfer::DmaRequired);
  apply_gui_settings(saved, state);
  CHECK(state.workflows.explore.source_transfer == SourceTransfer::DmaRequired);
  workflows.at("explore")["legacy_preference"] = static_cast<int>(SourceTransfer::Auto);
  CHECK_THROWS(apply_gui_settings(saved, state));
 }
}
TEST_CASE("Capture confirmation rejects lost or replaced receipts and withdrawn presentation", "[gui][settings][dma_settings]") {
 using namespace mmltk::frameworks::gpu;
 mmltk::testsupport::ScopedTempDir root{"capture-receipt"};
 std::stop_source display;
 CaptureReceipt proof;
 proof.evidence.identity.route = DmaRoute::Desktop;
 proof.evidence.identity.graphics_session = "original";
 const auto path = root.path() / "receipt";
 std::ofstream(path) << "proof";
 proof.publication = mmltk::common::io::FileSnapshot::Read(path);
 CHECK_FALSE(proof.current({"changed", display.get_token()}));
 std::filesystem::remove(path);
 CHECK_THROWS(proof.publication.RequireUnchanged(path));
 CHECK_FALSE(proof.current({"original", display.get_token()}));
 std::ofstream(path) << "replacement";
 CHECK_THROWS(proof.publication.RequireUnchanged(path));
 CHECK_FALSE(proof.current({"original", display.get_token()}));
 display.request_stop();
 CHECK_FALSE(proof.current({"original", display.get_token()}));
}
TEST_CASE("System Info never materializes a source or replays setup from a stale view", "[gui][settings][dma_settings]") {
 using namespace mmltk::frameworks::gpu;
 mmltk::testsupport::ScopedTempDir root{"system-info"};
 std::promise<SystemInfo> completion;
 mmltk::controller::SettingsSystem settings{[&](mmltk::controller::SettingsSystem::event_type event) {
  if (auto* setup = std::get_if<mmltk::controller::SetupChanged>(&event)) completion.set_value(std::move(setup->info));
 }};
 REQUIRE(settings.Load(mmltk::controller::test_support::install_settings(root.path())).applied());
 const auto saved = settings.snapshot();
 const auto first = settings.Setup({});
 CHECK(first.phase == SetupPhase::Idle);
 CHECK(first.operation == 0);
 CHECK(first.devices.empty());
 CHECK(first.readers.empty());
 CHECK(first.slot_count == kDmaSlots);
 CHECK(first.slot_bytes == kDmaSlotBytes);
 const auto refreshed = settings.Setup({});
 CHECK(refreshed.revision > first.revision);
 CHECK_THROWS_AS(settings.Setup({SetupAction::Install, first.revision}), InvalidIntentError);
 CHECK_THROWS_AS(settings.Setup({SetupAction::Restore, first.revision}), InvalidIntentError);
 CHECK_THROWS_AS(settings.Setup({SetupAction::Cancel, refreshed.revision, 1}), InvalidIntentError);
 CHECK_THROWS_AS(settings.Setup({SetupAction::Capture, refreshed.revision}), UnavailableError);
 const auto checking = settings.Setup({SetupAction::Check, refreshed.revision});
 CHECK(checking.phase == SetupPhase::Checking);
 const auto checked = completion.get_future().get();
 CHECK(checked.phase == SetupPhase::Complete);
 CHECK(checked.operation == checking.operation);
 CHECK(checked.revision > checking.revision);
 CHECK(checked.detail.empty());
 CHECK(checked.devices.empty());
 CHECK(checked.readers.empty());
 CHECK_FALSE(checked.live_verified);
 CHECK_FALSE(checked.armed_trial);
 CHECK_FALSE(checked.reboot_required);
 const auto reopen = settings.Setup({});
 CHECK(reopen.phase == checked.phase);
 CHECK(reopen.operation == checked.operation);
 CHECK(reopen.readers.empty());
 CHECK(settings.snapshot() == saved);
 settings.StopSetup();
 settings.JoinSetup();
 CHECK_THROWS_AS(settings.Setup({}), UnavailableError);
}
TEST_CASE("Explore labels and inherited loading preferences survive durable updates", "[gui][settings][explore][dma_settings]") {
 mmltk::testsupport::ScopedTempDir root{"explore-persisted-controls"};
 const auto path = root.path() / "gui.json";
 const SettingsLocation location{path.string()};
 mmltk::controller::SettingsSystem settings;
 REQUIRE(settings.Load(location).applied());
 CHECK(settings.snapshot().settings_state.workflows.explore.show_labels);
 using Value = mmltk::frameworks::serialization::wire::FlatValue;
 for (const bool labels : {false, true}) {
  SettingsUpdateRequest edit;
  edit.updates = {
   {.path = "workflows.explore.show_labels", .value = Value{labels}},
   {.path = "workflows.explore.source_transfer", .value = Value{static_cast<std::int64_t>(mmltk::backend::data::SourceTransfer::GdrCopy)}},
   {.path = "workflows.explore.numa_node", .value = Value{std::int64_t{2}}}
  };
  const auto changed = settings.Update(std::move(edit));
  CHECK(changed.settings_state.workflows.explore.show_labels == labels);
  std::ifstream file(path);
  const auto document = nlohmann::json::parse(file);
  CHECK(document.at("schema_version") == 9);
  const auto& explore = document.at("workflows").at("explore");
  CHECK(explore.size() == 25U);
  CHECK(explore.at("show_labels") == labels);
  CHECK(explore.at("show_keypoints") == true);
  CHECK(explore.at("source_transfer") == static_cast<int>(mmltk::backend::data::SourceTransfer::GdrCopy));
  CHECK(explore.at("numa_node") == 2);
  mmltk::controller::SettingsSystem reloaded;
  REQUIRE(reloaded.Load(location).applied());
  CHECK(reloaded.snapshot() == changed);
  CHECK(reloaded.explore_settings_candidate().preferences.policy.overlay.show_labels == labels);
 }
}
TEST_CASE("Explore missing keys retain defaults and invalid labels reject the whole document", "[gui][settings][explore]") {
 mmltk::testsupport::ScopedTempDir root{"explore-settings-admission"};
 const auto path = root.path() / "gui.json";
 nlohmann::json document{{"schema_version", 9}, {"ui", {{"dark_mode", true}}}, {"workflows", {{"explore", {{"grid_width", 7}}}}}};
 mmltk::testsupport::write_text_file(path, document.dump());
 auto state = default_gui_settings_state();
 REQUIRE(load_settings(path, state));
 CHECK(state.workflows.explore.show_labels);
 CHECK(state.workflows.explore.source_transfer == mmltk::backend::data::SourceTransfer::Auto);
 CHECK(state.workflows.explore.numa_node == -1);
 CHECK(state.workflows.explore.grid_width == 7);
 state.workflows.explore.show_labels = false;
 state.workflows.explore.source_transfer = mmltk::backend::data::SourceTransfer::GdrCopy;
 state.workflows.explore.numa_node = 3;
 const auto retained = state;
 REQUIRE(load_settings(path, state));
 CHECK(state == retained);
 document["ui"]["dark_mode"] = false;
 document["workflows"]["explore"]["grid_width"] = 9;
 for (const auto& invalid : nlohmann::json::array({nullptr, 0, 1, 1.0, "false", nlohmann::json::object(), nlohmann::json::array()})) {
  CAPTURE(invalid);
  document["workflows"]["explore"]["show_labels"] = invalid;
  CHECK_THROWS(apply_gui_settings(document, state));
  CHECK(state == retained);
  mmltk::testsupport::write_text_file(path, document.dump());
  CHECK_FALSE(load_settings(path, state));
  CHECK(state == retained);
 }
}
TEST_CASE("test_copy_paste_default_and_persisted_overrides", "[gui][settings][copy_paste]") { test_copy_paste_default_and_persisted_overrides(); }
TEST_CASE("test_apply_current_copy_paste_preference", "[.][acceptance][settings]") { test_apply_current_copy_paste_preference(); }
TEST_CASE("checkpoint restore preserves output policy and installs explicit inherited splits", "[gui][settings][train]") {
 namespace c = mmltk::controller::contracts;
 using Value = mmltk::frameworks::serialization::wire::FlatValue;
 for (const bool automatic : {false, true}) {
  for (const bool independent : {false, true}) {
   mmltk::testsupport::ScopedTempDir root{"training-restore-settings"};
   const mmltk::controller::services::SettingsLocation location{(root.path() / "gui.json").string()};
   mmltk::controller::SettingsSystem settings;
   REQUIRE(settings.Load(location).applied());
   c::SettingsUpdateRequest selected;
   selected.updates = {
    {.path = "workflows.train.output.automatic", .value = Value{automatic}},
    {.path = "workflows.train.output.directory", .value = Value::text(automatic ? "" : "/selected/output", mmltk::frameworks::reflection::kMaximumPathBytes).value()},
    {.path = "workflows.validate.request.compiled_path", .value = Value::text(independent ? "/independent/val.bin" : "", mmltk::frameworks::reflection::kMaximumPathBytes).value()},
   };
   (void)settings.Update(std::move(selected));
   auto request = settings.snapshot().settings_state.workflows.train.request;
   request.train_compiled_path = "/restored/train.bin";
   request.val_compiled_path = "/restored/val.bin";
   request.output_dir = "/saved/old-output";
   request.from_scratch = true;
   request.encoder_weights_path = "/removed/base.safetensors";
   request.device_ids = {0, 1};
   request.worker_devices = {0, 0, 1, 1};
   request.batch_size = 8;
   request.workers = 4;
   request.transport = mmltk::backend::models::rfdetr::TrainingTransport::VulkanTransfer;
   request.worker_plan = {{0, 4, 0, 1, 0, 0, "GPU-A", "0"}, {1, 4, 0, 1, 0, 1, "GPU-A", "1"}, {2, 4, 1, 1, 1, 0, "GPU-B", "2"}, {3, 4, 1, 1, 1, 1, "GPU-B", "3"}};
   settings.RestoreTrainingCheckpoint(request, "/saved/checkpoint.pt");
   const auto verify = [&](const auto& snapshot) {
    const auto& train = snapshot.settings_state.workflows.train;
    CHECK_FALSE(train.use_compiled_directory_defaults);
    CHECK_FALSE(train.request.from_scratch);
    CHECK(train.request.encoder_weights_path.empty());
    CHECK(train.request.class_layout_path.empty());
    CHECK(train.request.resume_path == "/saved/checkpoint.pt");
    CHECK(train.request.worker_plan == request.worker_plan);
    CHECK(train.request.worker_devices == request.worker_devices);
    CHECK(train.request.transport == request.transport);
    CHECK(train.request.weights_path == "/saved/checkpoint.pt");
    CHECK(train.request.train_compiled_path == request.train_compiled_path);
    CHECK(train.request.val_compiled_path == request.val_compiled_path);
    CHECK(train.output.automatic == automatic);
    CHECK(train.output.directory == (automatic ? "" : "/selected/output"));
    CHECK(snapshot.validation_source == (independent ? "/independent/val.bin" : "/restored/val.bin"));
   };
   verify(settings.snapshot());
   c::SettingsUpdateRequest unrelated;
   unrelated.updates.push_back({.path = "workflows.train.request.epochs", .value = Value{std::int64_t{20}}});
   verify(settings.Update(std::move(unrelated)));
   mmltk::controller::SettingsSystem reloaded;
   REQUIRE(reloaded.Load(location).applied());
   verify(reloaded.snapshot());
  }
 }
}
TEST_CASE("explicit output selections preserve independent policies and transactional updates", "[gui][settings][output]") {
 using Value = mmltk::frameworks::serialization::wire::FlatValue;
 for (const std::string workflow : {"train", "validate", "predict", "export_state"}) {
  CAPTURE(workflow);
  auto state = default_gui_settings_state();
  const std::string prefix = "workflows." + workflow + ".output.";
  const SettingsValueUpdate selected{.path = prefix + "directory", .value = *Value::text("/selected/output", mmltk::frameworks::reflection::kMaximumPathBytes)};
  const auto output = [&]() -> const WorkflowOutputSelection& {
   if (workflow == "train") return state.workflows.train.output;
   if (workflow == "validate") return state.workflows.validate.output;
   if (workflow == "predict") return state.workflows.predict.output;
   return state.workflows.export_state.output;
  };
  for (int repeat = 0; repeat < 2; ++repeat) {
   REQUIRE(apply_gui_settings_values(state, std::span{&selected, 1}));
   CHECK_FALSE(output().automatic);
   CHECK(output().directory == "/selected/output");
   const auto manual = state;
   REQUIRE(apply_gui_settings_values(state, std::span{&selected, 1}));
   CHECK(state == manual);
   for (const bool automatic : {false, true}) {
    const SettingsValueUpdate policy{.path = prefix + "automatic", .value = Value{automatic}};
    REQUIRE(apply_gui_settings_values(state, std::span{&policy, 1}));
    CHECK(output().automatic == automatic);
    CHECK(output().directory == "/selected/output");
   }
  }
  for (const bool automatic : {false, true}) {
   for (const bool directory_first : {false, true}) {
    for (const std::string_view directory : {"/other/output", "/selected/output"}) {
     const SettingsValueUpdate policy{.path = prefix + "automatic", .value = Value{automatic}};
     const SettingsValueUpdate destination{.path = selected.path, .value = *Value::text(directory, mmltk::frameworks::reflection::kMaximumPathBytes)};
     std::array edits{destination, policy};
     if (!directory_first) std::swap(edits[0], edits[1]);
     REQUIRE(apply_gui_settings_values(state, edits));
     CHECK(output().automatic == automatic);
     CHECK(output().directory == directory);
    }
   }
  }
  const auto accepted = state;
  const SettingsValueUpdate unrelated{.path = "workflows.train.request.epochs", .value = Value{std::int64_t{20}}};
  REQUIRE(apply_gui_settings_values(state, std::span{&unrelated, 1}));
  CHECK(output().automatic);
  CHECK(output().directory == "/selected/output");
  state = accepted;
  for (const SettingsValueUpdate& invalid :
   {selected, SettingsValueUpdate{.path = prefix + "automatic", .value = Value{std::int64_t{1}}}, SettingsValueUpdate{.path = prefix + "unknown", .value = Value{true}},
    SettingsValueUpdate{.path = "workflows.train.request.epochs", .value = Value{std::int64_t{-1}}}}) {
   const std::array edits{selected, invalid};
   CHECK_FALSE(apply_gui_settings_values(state, edits));
   CHECK(state == accepted);
  }
  auto expected = default_gui_settings_state();
  if (workflow == "train") expected.workflows.train.output = output();
  if (workflow == "validate") expected.workflows.validate.output = output();
  if (workflow == "predict") expected.workflows.predict.output = output();
  if (workflow == "export_state") expected.workflows.export_state.output = output();
  CHECK(state == expected);
  auto restored = default_gui_settings_state();
  apply_gui_settings(snapshot_gui_settings(state), restored);
  CHECK(restored == state);
  REQUIRE(apply_gui_settings_values(restored, std::span{&selected, 1}));
  REQUIRE(apply_gui_settings_values(state, std::span{&selected, 1}));
  CHECK(restored == state);
  CHECK_FALSE(output().automatic);
 }
}
TEST_CASE("partial training settings retain an unspecified output policy", "[gui][settings][train]") {
 for (const bool automatic : {false, true}) {
  auto settings = default_gui_settings_state();
  settings.workflows.train.output.automatic = automatic;
  settings.workflows.train.output.directory = automatic ? "" : "/selected/output";
  const auto expected = settings;
  apply_gui_settings({{"schema_version", kGuiSettingsSchemaVersion}, {"workflows", {{"train", {{"training", nlohmann::json::object()}}}}}}, settings);
  CHECK(settings == expected);
 }
}
TEST_CASE("benchmark selections persist as one canonical nested value and reject invalid numbers", "[gui][settings][benchmark]") {
 namespace data = mmltk::backend::data;
 auto state = default_gui_settings_state();
 CHECK(state.workflows.train.benchmark_selection == data::BenchmarkDatasetSelection{});
 CHECK_FALSE(state.workflows.train.benchmark_selection.recover_dropped_masks);
 mmltk::testsupport::ScopedTempDir root{"benchmark-settings"};
 const auto path = root.path() / "gui.json";
 for (const auto dataset : {data::BenchmarkDatasetVariant::CocoCustom, data::BenchmarkDatasetVariant::Coconut, data::BenchmarkDatasetVariant::Coco}) {
  for (const auto validation : {data::CoconutValidation::Coconut, data::CoconutValidation::Stock, data::CoconutValidation::CoconutStock}) {
   const auto dataset_name = mmltk::frameworks::reflection::enum_name(dataset);
   const auto validation_name = mmltk::frameworks::reflection::enum_name(validation);
   const std::array edits{
    SettingsValueUpdate{.path = "workflows.train.benchmark_selection.dataset", .value = *mmltk::frameworks::serialization::wire::FlatValue::text(dataset_name, dataset_name.size())},
    SettingsValueUpdate{.path = "workflows.train.benchmark_selection.validation", .value = *mmltk::frameworks::serialization::wire::FlatValue::text(validation_name, validation_name.size())}
   };
   REQUIRE(apply_gui_settings_values(state, edits));
   const std::array recovery_edit{SettingsValueUpdate{.path = "workflows.train.benchmark_selection.recover_dropped_masks", .value = mmltk::frameworks::serialization::wire::FlatValue{true}}};
   REQUIRE(apply_gui_settings_values(state, recovery_edit));
   CHECK(state.workflows.train.benchmark_selection == data::BenchmarkDatasetSelection{dataset, validation, true});
   auto previous_format = snapshot_gui_settings(state);
   previous_format["workflows"]["train"]["dataset_paths"]["benchmark_selection"].erase("recover_dropped_masks");
   auto migrated = state;
   apply_gui_settings(previous_format, migrated);
   CHECK(migrated.workflows.train.benchmark_selection == data::BenchmarkDatasetSelection{dataset, validation, false});
   for (const bool enabled : {false, true}) {
    state.workflows.train.compile_benchmark_dataset_override = enabled;
    auto restored = default_gui_settings_state();
    apply_gui_settings(snapshot_gui_settings(state), restored);
    CHECK(restored.workflows.train.benchmark_selection == state.workflows.train.benchmark_selection);
    CHECK(restored.workflows.train.compile_benchmark_dataset_override == enabled);
    auto reloaded = roundtrip_settings(path, state);
    CHECK(reloaded.workflows.train.benchmark_selection == state.workflows.train.benchmark_selection);
    const nlohmann::json flat = state.workflows.train;
    auto flat_restored = flat.get<TrainViewState>();
    CHECK(flat_restored.benchmark_selection == state.workflows.train.benchmark_selection);
   }
  }
 }
 const data::BenchmarkDatasetSelection combined{data::BenchmarkDatasetVariant::Coco, data::CoconutValidation::CoconutStock, true, true, true, true};
 state.workflows.train.benchmark_selection = combined;
 CHECK(roundtrip_settings(path, state).workflows.train.benchmark_selection == combined);
 auto old = snapshot_gui_settings(default_gui_settings_state());
 old["workflows"]["train"]["dataset_paths"].erase("benchmark_selection");
 auto loaded = default_gui_settings_state();
 apply_gui_settings(old, loaded);
 CHECK(loaded.workflows.train.benchmark_selection == data::BenchmarkDatasetSelection{});
 const data::BenchmarkDatasetSelection retained{data::BenchmarkDatasetVariant::Coconut, data::CoconutValidation::Stock, true};
 const auto selection_document = [](const nlohmann::json& dataset_paths) {
  return nlohmann::json{{"schema_version", kGuiSettingsSchemaVersion}, {"workflows", {{"train", {{"dataset_paths", dataset_paths}}}}}};
 };
 struct PartialSelectionCase {
  nlohmann::json members;
  data::BenchmarkDatasetSelection expected;
 };
 for (const auto& partial : {
       PartialSelectionCase{{{"dataset", 0}}, {data::BenchmarkDatasetVariant::CocoCustom, data::CoconutValidation::Stock, false}},
       PartialSelectionCase{{{"validation", 2}}, {data::BenchmarkDatasetVariant::Coconut, data::CoconutValidation::CoconutStock, false}},
       PartialSelectionCase{{{"recover_dropped_masks", true}}, retained},
       PartialSelectionCase{{{"recover_dropped_masks", false}}, {retained.dataset, retained.validation, false}},
       PartialSelectionCase{nlohmann::json::object(), {retained.dataset, retained.validation, false}},
      }) {
  CAPTURE(partial.members);
  loaded.workflows.train.benchmark_selection = retained;
  const nlohmann::json fields{{"benchmark_selection", partial.members}};
  auto flat = loaded.workflows.train;
  apply_gui_settings(selection_document(fields), loaded);
  CHECK(loaded.workflows.train.benchmark_selection == partial.expected);
  fields.get_to(flat);
  CHECK(flat.benchmark_selection == partial.expected);
 }
 loaded.workflows.train.benchmark_selection = retained;
 auto flat_absent = loaded.workflows.train;
 apply_gui_settings(selection_document(nlohmann::json::object()), loaded);
 CHECK(loaded.workflows.train.benchmark_selection == retained);
 nlohmann::json::object().get_to(flat_absent);
 CHECK(flat_absent.benchmark_selection == retained);
 for (const char* field : {"dataset", "validation"}) {
  for (const std::int64_t invalid : {-1LL, 3LL, 255LL, 256LL, 257LL, 258LL, 512LL, 4294967296LL}) {
   auto malformed = snapshot_gui_settings(state);
   malformed["workflows"]["train"]["dataset_paths"]["benchmark_selection"][field] = invalid;
   auto before = loaded;
   CHECK_THROWS(apply_gui_settings(malformed, loaded));
   CHECK(loaded == before);
   const std::array edit{SettingsValueUpdate{.path = std::string{"workflows.train.benchmark_selection."} + field, .value = mmltk::frameworks::serialization::wire::FlatValue{invalid}}};
   CHECK_FALSE(apply_gui_settings_values(loaded, edit));
   CHECK(loaded == before);
   nlohmann::json flat = state.workflows.train;
   flat["benchmark_selection"][field] = invalid;
   auto flat_loaded = loaded.workflows.train;
   CHECK_THROWS(flat.get_to(flat_loaded));
   CHECK(flat_loaded.benchmark_selection == retained);
  }
 }
 for (const char* field : {"dataset", "validation", "recover_dropped_masks", "coconut_masks", "include_unlabeled", "include_objects365"}) {
  auto invalid_values = nlohmann::json::array({nullptr, "1", 1.0, nlohmann::json::object(), nlohmann::json::array()});
  if (std::string_view{field} != "dataset" && std::string_view{field} != "validation") {
   invalid_values.push_back(0);
   invalid_values.push_back(1);
  } else {
   invalid_values.push_back(true);
   invalid_values.push_back(false);
  }
  for (const auto& invalid : invalid_values) {
   CAPTURE(field, invalid);
   const auto before = loaded;
   nlohmann::json fields{{"benchmark_selection", {{"dataset", 0}, {"validation", 0}, {"recover_dropped_masks", false}}}};
   fields["benchmark_selection"][field] = invalid;
   fields["overwrite"] = !loaded.workflows.train.overwrite_compiled_dataset;
   CHECK_THROWS(apply_gui_settings(selection_document(fields), loaded));
   CHECK(loaded == before);
   auto flat = loaded.workflows.train;
   CHECK_THROWS(fields.get_to(flat));
   CHECK(flat.benchmark_selection == retained);
  }
 }
}
TEST_CASE("validation display confidence has exact independent persisted settings", "[gui][settings][validation]") {
 auto state = default_gui_settings_state();
 CHECK(state.workflows.validate.display.confidence_threshold == 0.4F);
 const auto request = snapshot_gui_settings(state)["workflows"]["validate"]["validation"];
 for (const double threshold : {0.0, 1.0, 0.437}) {
  const std::array edits{SettingsValueUpdate{.path = "workflows.validate.display.confidence_threshold", .value = mmltk::frameworks::serialization::wire::FlatValue{threshold}}};
  REQUIRE(apply_gui_settings_values(state, edits));
  CHECK(state.workflows.validate.display.confidence_threshold == static_cast<float>(threshold));
  const auto stored = snapshot_gui_settings(state);
  CHECK(stored["workflows"]["validate"]["validation"] == request);
  CHECK(stored["workflows"]["validate"]["display"]["confidence_threshold"].get<float>() == static_cast<float>(threshold));
  auto restored = default_gui_settings_state();
  apply_gui_settings(stored, restored);
  CHECK(restored.workflows.validate.display == state.workflows.validate.display);
  const nlohmann::json flat = state.workflows.validate;
  CHECK(flat.get<ValidateViewState>().display == state.workflows.validate.display);
 }
 const auto accepted = snapshot_gui_settings(state);
 for (const double invalid : {-0.01, 1.01, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
  const std::array edits{SettingsValueUpdate{.path = "workflows.validate.display.confidence_threshold", .value = mmltk::frameworks::serialization::wire::FlatValue{invalid}}};
  CHECK_FALSE(apply_gui_settings_values(state, edits));
  CHECK(snapshot_gui_settings(state) == accepted);
 }
 auto legacy = accepted;
 legacy["workflows"]["validate"].erase("display");
 auto restored = default_gui_settings_state();
 apply_gui_settings(legacy, restored);
 CHECK(restored.workflows.validate.display.confidence_threshold == 0.4F);
}
TEST_CASE("all workflow output selections persist current controls and independent defaults", "[gui][settings][output]") {
 auto state = default_gui_settings_state();
 CHECK(state.workflows.train.output.automatic);
 CHECK(state.workflows.validate.output.automatic);
 CHECK(state.workflows.predict.output.automatic);
 CHECK(state.workflows.export_state.output.automatic);
 using Value = mmltk::frameworks::serialization::wire::FlatValue;
 const std::array directories{
  SettingsValueUpdate{.path = "workflows.train.output.directory", .value = *Value::text("train-runs", mmltk::frameworks::reflection::kMaximumPathBytes)},
  SettingsValueUpdate{.path = "workflows.validate.output.directory", .value = *Value::text("../validation-runs", mmltk::frameworks::reflection::kMaximumPathBytes)},
  SettingsValueUpdate{.path = "workflows.predict.output.directory", .value = *Value::text("/prediction-runs", mmltk::frameworks::reflection::kMaximumPathBytes)},
  SettingsValueUpdate{.path = "workflows.export_state.output.directory", .value = *Value::text("export-runs", mmltk::frameworks::reflection::kMaximumPathBytes)}
 };
 REQUIRE(apply_gui_settings_values(state, directories));
 CHECK_FALSE(state.workflows.train.output.automatic);
 CHECK_FALSE(state.workflows.predict.output.automatic);
 const std::array policies{
  SettingsValueUpdate{.path = "workflows.train.output.automatic", .value = mmltk::frameworks::serialization::wire::FlatValue{true}},
  SettingsValueUpdate{.path = "workflows.predict.output.automatic", .value = mmltk::frameworks::serialization::wire::FlatValue{true}}
 };
 REQUIRE(apply_gui_settings_values(state, policies));
 CHECK(state.workflows.train.output.directory == "train-runs");
 CHECK(state.workflows.predict.output.directory == "/prediction-runs");
 CHECK_FALSE(state.workflows.validate.output.automatic);
 CHECK_FALSE(state.workflows.export_state.output.automatic);
 state.workflows.predict.write_report_json = false;
 auto restored = default_gui_settings_state();
 const auto document = snapshot_gui_settings(state);
 apply_gui_settings(document, restored);
 CHECK(restored == state);
 mmltk::testsupport::ScopedTempDir root("mmltk-current-output-settings");
 const auto path = root.path() / "settings.json";
 mmltk::testsupport::write_text_file(path, document.dump());
 bool repaired = true;
 restored = default_gui_settings_state();
 REQUIRE(load_settings(path, restored, nullptr, &repaired));
 CHECK_FALSE(repaired);
 CHECK(restored == state);
 for (const std::string_view destination : {"workflows.train.request.output_dir", "workflows.validate.request.report_json_path", "workflows.predict.request.output_path"}) {
  CAPTURE(destination);
  const std::array edits{
   SettingsValueUpdate{.path = "workflows.train.output.automatic", .value = mmltk::frameworks::serialization::wire::FlatValue{true}},
   SettingsValueUpdate{.path = std::string(destination), .value = *mmltk::frameworks::serialization::wire::FlatValue::text("ignored-output", mmltk::frameworks::reflection::kMaximumPathBytes)}
  };
  CHECK_FALSE(apply_gui_settings_values(restored, edits));
  CHECK(restored == state);
 }
 CHECK_FALSE(document["workflows"]["train"]["training"].contains("output_dir"));
 CHECK_FALSE(document["workflows"]["export"]["export"].contains("output_path"));
 CHECK_FALSE(document["workflows"]["predict"]["predict"].contains("output_path"));
 CHECK_FALSE(document["workflows"]["validate"]["validation"].contains("report_json_path"));
}
TEST_CASE("workflow GPU preferences persist independently of immutable CUDA inventory", "[gui][settings][gpu]") {
 mmltk::testsupport::ScopedTempDir root{"workflow-gpu-settings"};
 const SettingsLocation location{(root.path() / "gui.json").string()};
 const std::vector<mmltk::frameworks::gpu::CudaDeviceFact> devices{{0, "First CUDA device", 12ULL << 30U}, {1, "Second CUDA device", 24ULL << 30U}};
 mmltk::controller::SettingsSystem settings({}, devices);
 REQUIRE(settings.Load(location).applied());
 SettingsUpdateRequest update;
 using Value = mmltk::frameworks::serialization::wire::FlatValue;
 update.updates = {
  {.path = "workflows.validate.request.device_id", .value = Value{std::int64_t{7}}}, {.path = "workflows.predict.request.device_id", .value = Value{std::int64_t{5}}},
  {.path = "workflows.export_state.device_id", .value = Value{std::int64_t{3}}}
 };
 const auto changed = settings.Update(std::move(update));
 CHECK(changed.cuda_devices == devices);
 CHECK(changed.settings_state.workflows.validate.request.device_id == 7);
 mmltk::controller::SettingsSystem reloaded;
 // CLEANUP-IGNORE: Independent persistence scenarios verify their own expected state after reopening; loading already belongs to the shared Settings owner.
 REQUIRE(reloaded.Load(location).applied());
 CHECK(reloaded.snapshot().settings_state == changed.settings_state);
 CHECK(reloaded.snapshot().cuda_devices.empty());
 CHECK(settings.materialization_facts().settings.workflows.predict.request.device_id == 5);
 const auto persisted = snapshot_gui_settings(changed.settings_state).dump();
 CHECK(persisted.find("CUDA device") == std::string::npos);
 CHECK(persisted.find("cuda_devices") == std::string::npos);
}
TEST_CASE("validation lane count survives flat and nested settings persistence", "[gui][settings][validation]") {
 auto state = default_gui_settings_state();
 state.workflows.validate.request.lanes = 7;
 const nlohmann::json flat = state.workflows.validate;
 CHECK(flat.get<ValidateViewState>().request.lanes == 7);
 auto restored = default_gui_settings_state();
 apply_gui_settings(snapshot_gui_settings(state), restored);
 CHECK(restored.workflows.validate.request.lanes == 7);
}
TEST_CASE("Deployment recipes round trip independently of native workflow precision and legacy export flags", "[settings][deployment]") {
 namespace rf = mmltk::backend::models::rfdetr;
 auto state = default_gui_settings_state();
 const rf::DeploymentBuild build{
  .precision = rf::DeploymentPrecision::MixedInt8Float16, .batch_size = 2, .calibration = rf::DeploymentCalibration{rf::CalibrationSource::NormalizedArray, "/representative.npy", 17}
 };
 state.workflows.train.request.deployment = state.workflows.predict.request.deployment = state.workflows.validate.request.deployment = state.workflows.live.request.deployment = build;
 auto& exported = state.workflows.export_state;
 exported.model_source = ModelSelectionSource::Custom;
 exported.model_input = ModelArtifactInputKind::Onnx;
 exported.onnx_path = "/models/selected.onnx";
 exported.class_layout_path = "/models/catalog.json";
 exported.output = {.automatic = false, .directory = "/output/custom"};
 exported.export_onnx = true;
 exported.build_tensorrt = false;
 exported.deployment = build;
 const auto check_export = [&](const ExportViewState& value) {
  CHECK(value.model_source == exported.model_source);
  CHECK(value.model_input == exported.model_input);
  CHECK(value.onnx_path == exported.onnx_path);
  CHECK(value.class_layout_path == exported.class_layout_path);
  CHECK(value.export_onnx == exported.export_onnx);
  CHECK(value.build_tensorrt == exported.build_tensorrt);
  CHECK(value.output == exported.output);
  CHECK(value.deployment == build);
 };
 const nlohmann::json flat = exported;
 check_export(flat.get<ExportViewState>());
 auto json = snapshot_gui_settings(state);
 auto restored = default_gui_settings_state();
 const auto check_deployments = [&] {
  CHECK(restored.workflows.train.request.deployment == build);
  CHECK(restored.workflows.predict.request.deployment == build);
  CHECK(restored.workflows.validate.request.deployment == build);
  CHECK(restored.workflows.live.request.deployment == build);
 };
 apply_gui_settings(json, restored);
 check_deployments();
 check_export(restored.workflows.export_state);
 nlohmann::json partial{{"schema_version", json.at("schema_version")}};
 auto& workflows = partial["workflows"];
 workflows["train"]["training"] = nlohmann::json::object();
 workflows["predict"]["predict"]["threshold"] = 0.5;
 workflows["validate"]["validation"] = nlohmann::json::object();
 workflows["live"]["request"] = nlohmann::json::object();
 workflows["export"]["export"]["simplify"] = true;
 workflows["export"]["export"]["build_tensorrt"] = false;
 apply_gui_settings(partial, restored);
 check_deployments();
 CHECK(restored.workflows.predict.request.threshold == 0.5F);
 CHECK(restored.workflows.export_state.simplify);
 check_export(restored.workflows.export_state);
 auto& deployment = workflows["train"]["training"]["deployment"];
 deployment = json.at("workflows").at("train").at("training").at("deployment");
 auto& calibration = deployment.at("calibration");
 CHECK(calibration.at("source_transfer") == "Auto");
 calibration.erase("source_transfer");
 apply_gui_settings(partial, restored);
 check_deployments();
 calibration["source_transfer"] = static_cast<int>(mmltk::backend::data::SourceTransfer::H2d);
 CHECK_THROWS(apply_gui_settings(partial, restored));
 check_deployments();
 workflows["train"]["training"]["deployment"] = nullptr;
 workflows["predict"]["predict"]["deployment"] = nullptr;
 workflows["validate"]["validation"]["deployment"] = nullptr;
 workflows["live"]["request"]["deployment"] = nullptr;
 apply_gui_settings(partial, restored);
 CHECK_FALSE(restored.workflows.train.request.deployment);
 CHECK_FALSE(restored.workflows.predict.request.deployment);
 CHECK_FALSE(restored.workflows.validate.request.deployment);
 CHECK_FALSE(restored.workflows.live.request.deployment);
 using Value = mmltk::frameworks::serialization::wire::FlatValue;
 const std::string prefix = "workflows.predict.request.deployment";
 const std::array disable{SettingsValueUpdate{prefix, Value{false}}};
 REQUIRE(apply_gui_settings_values(restored, disable));
 CHECK_FALSE(restored.workflows.predict.request.deployment);
 const std::array enable{SettingsValueUpdate{prefix, Value{true}}};
 REQUIRE(apply_gui_settings_values(restored, enable));
 REQUIRE(restored.workflows.predict.request.deployment);
 CHECK(*restored.workflows.predict.request.deployment == rf::DeploymentBuild{});
 REQUIRE(apply_gui_settings_values(restored, disable));
 const auto path = Value::text("/new.npy", mmltk::frameworks::reflection::kMaximumPathBytes);
 REQUIRE(path);
 const std::array descendant_edits{
  SettingsValueUpdate{prefix + ".precision", Value{static_cast<std::uint64_t>(rf::DeploymentPrecision::MixedInt8Float16)}},
  SettingsValueUpdate{prefix + ".calibration.path", *path},
  SettingsValueUpdate{prefix + ".calibration.source", Value{static_cast<std::uint64_t>(rf::CalibrationSource::NormalizedArray)}},
 };
 REQUIRE(apply_gui_settings_values(restored, descendant_edits));
 const auto edited = restored.workflows.predict.request.deployment;
 REQUIRE(edited);
 REQUIRE(edited->calibration);
 CHECK(edited->calibration->path == "/new.npy");
 CHECK(edited->calibration->image_limit == rf::DeploymentCalibration{}.image_limit);
 CHECK(edited->calibration->source == rf::CalibrationSource::NormalizedArray);
 const std::array enable_again{enable[0], SettingsValueUpdate{prefix + ".calibration", Value{true}}};
 REQUIRE(apply_gui_settings_values(restored, enable_again));
 CHECK(restored.workflows.predict.request.deployment == edited);
 for (bool engine : {false, true})
  for (bool allow : {false, true}) {
   auto old = snapshot_gui_settings(default_gui_settings_state());
   auto& feature = old["workflows"]["export"];
   feature["export"].erase("deployment");
   feature["export"]["build_tensorrt"] = engine;
   feature["execution"]["allow_fp16"] = allow;
   auto historical = default_gui_settings_state();
   apply_gui_settings(old, historical);
   CHECK(historical.workflows.export_state.deployment.precision == (engine && allow ? rf::DeploymentPrecision::Float16 : rf::DeploymentPrecision::Float32));
   CHECK_FALSE(historical.workflows.train.request.deployment);
  }
}
TEST_CASE("Persisted Predict backend spellings restore a typed automatic or explicit selection", "[gui][settings][deployment]") {
 namespace rf = mmltk::backend::models::rfdetr;
 using Kind = rf::InferenceArtifactKind;
 auto state = default_gui_settings_state();
 auto& predict = state.workflows.predict;
 predict.request.threshold = 0.58F;
 predict.model_source = ModelSelectionSource::Custom;
 predict.model_input = ModelArtifactInputKind::Weights;
 predict.request.weights_path = "/models/input.pt";
 auto document = snapshot_gui_settings(state);
 auto& preference = document["workflows"]["predict"]["predict"]["backend"];
 struct Choice {
  const char* stored;
  std::optional<Kind> expected;
  const char* canonical;
 };
 for (const auto& choice :
  {Choice{"ONNX", Kind::Onnx, "onnx"}, Choice{"WEIGHTS", Kind::Weights, "weights"}, Choice{"NATIVE", Kind::Weights, "weights"}, Choice{"TrT", Kind::TensorRt, "tensorrt"},
   Choice{"TensorRT", Kind::TensorRt, "tensorrt"}, Choice{"AUTO", {}, "auto"}, Choice{"", {}, "auto"}}) {
  preference = choice.stored;
  auto restored = default_gui_settings_state();
  apply_gui_settings(document, restored);
  const auto& selected = restored.workflows.predict;
  CHECK(selected.request.backend == choice.expected);
  CHECK(selected.request.weights_path == predict.request.weights_path);
  CHECK(selected.request.threshold == predict.request.threshold);
  const nlohmann::json flat = selected;
  CHECK(flat.at("backend") == choice.canonical);
  CHECK(flat.get<PredictViewState>().request.backend == choice.expected);
 }
 using Value = mmltk::frameworks::serialization::wire::FlatValue;
 const std::string path = "workflows.predict.request.backend";
 const std::array explicit_target{SettingsValueUpdate{path, Value{static_cast<std::uint64_t>(Kind::Onnx)}}};
 REQUIRE(apply_gui_settings_values(state, explicit_target));
 CHECK(predict.request.backend == Kind::Onnx);
 const std::array automatic{SettingsValueUpdate{path, Value{}}};
 REQUIRE(apply_gui_settings_values(state, automatic));
 CHECK_FALSE(predict.request.backend);
}
TEST_CASE("Workflow precision persists explicit choices and migrates prior AMP flags", "[settings][precision]") {
 namespace rf = mmltk::backend::models::rfdetr;
 const auto check_precision = [](const auto& restored, rf::ComputePrecision expected) {
  CHECK(restored.workflows.train.request.precision == expected);
  CHECK(restored.workflows.validate.request.precision == expected);
  CHECK(restored.workflows.predict.request.precision == expected);
 };
 for (const auto precision : {rf::ComputePrecision::Float32, rf::ComputePrecision::Float16, rf::ComputePrecision::BFloat16}) {
  auto state = default_gui_settings_state();
  state.workflows.train.request.precision = state.workflows.validate.request.precision = state.workflows.predict.request.precision = precision;
  const auto json = snapshot_gui_settings(state);
  auto restored = default_gui_settings_state();
  apply_gui_settings(json, restored);
  check_precision(restored, precision);
 }
 for (const bool enabled : {false, true}) {
  auto json = snapshot_gui_settings(default_gui_settings_state());
  auto& workflows = json["workflows"];
  for (const auto* feature : {"train", "validate", "predict"}) {
   auto& section = workflows[feature][std::string_view(feature) == "train" ? "training" : "execution"];
   section.erase("precision");
   section[std::string_view(feature) == "train" ? "amp" : "allow_fp16"] = enabled;
  }
  auto restored = default_gui_settings_state();
  apply_gui_settings(json, restored);
  const auto expected = enabled ? rf::ComputePrecision::Float16 : rf::ComputePrecision::Float32;
  check_precision(restored, expected);
 }
}
namespace mmltk::controller {
TEST_CASE("Live authoring bounds admit the native limits and preserve recipe ordering", "[gui][settings][live]") {
 namespace live = backend::media::live;
 namespace imaging = backend::imaging;
 using frameworks::reflection::policy_of_member;
 STATIC_REQUIRE(policy_of_member<&live::LiveDetectionPolicy::classes>().maximum_items == backend::data::catalog::kClassCatalogCapacity);
 STATIC_REQUIRE(policy_of_member<&live::LiveDetectionPolicy::regions>().maximum_items == live::kLiveRegionCapacity);
 STATIC_REQUIRE(policy_of_member<&live::LiveDetectionPolicy::layers>().maximum_items == live::kLiveLayerCapacity);
 STATIC_REQUIRE(policy_of_member<&imaging::ImageAssistRecipe::seeds>().maximum_items == imaging::kAssistSeedCapacity);
 live::LiveDetectionPolicy policy;
 CHECK(policy.gain == live::LiveGainEdit{}.gain);
 constexpr auto gain = policy_of_member<&live::LiveDetectionPolicy::gain>();
 for (const auto bound : {gain.minimum, gain.maximum}) CHECK(contracts::apply_live_policy_edit(policy, live::LiveGainEdit{static_cast<float>(bound)}));
 CHECK_FALSE(contracts::apply_live_policy_edit(policy, live::LiveGainEdit{static_cast<float>(gain.maximum) + 1}));
 imaging::ImageAssistRecipe recipe;
 CHECK_FALSE(recipe.cleans_mask());
 const auto check_width = [&]<auto Member>() {
  constexpr auto limits = policy_of_member<Member>();
  auto& width = recipe.*Member;
  CHECK(width == 0);
  width = static_cast<std::uint16_t>(limits.maximum);
  CHECK(recipe.cleans_mask());
  CHECK(recipe.valid());
  ++width;
  CHECK_FALSE(recipe.valid());
  width = 0;
 };
 check_width.template operator()<&imaging::ImageAssistRecipe::minimum_segment_width>();
 check_width.template operator()<&imaging::ImageAssistRecipe::maximum_segment_width>();
 recipe.minimum_segment_width = 1;
 CHECK_FALSE(recipe.cleans_mask());
 recipe.minimum_segment_width = 0;
 using Color = imaging::AnnotationColor;
 const auto check_channel = [&]<float Color::* Channel>(float maximum) {
  auto& value = recipe.color.swatch.*Channel;
  for (const float bound : {0.0F, maximum}) {
   value = bound;
   CHECK(recipe.valid());
  }
  for (const float invalid : {-1.0F, maximum + 1, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
   value = invalid;
   CHECK_FALSE(recipe.valid());
  }
  value = maximum;
 };
 check_channel.template operator()<&Color::hue>(360);
 check_channel.template operator()<&Color::saturation>(1);
 check_channel.template operator()<&Color::value>(1);
 recipe.color.swatch = {};
 recipe.color.core_minus.value = .5F;
 CHECK_FALSE(recipe.valid());
 recipe.color.outer_minus.value = .5F;
 CHECK(recipe.valid());
 for (const auto entry : frameworks::reflection::enum_entries<imaging::AssistEdgeAlgorithm>()) {
  recipe.edge.algorithm = entry.value;
  const auto choices = imaging::AssistEdgeSelection::kernels(entry.value);
  for (const auto kernel : {1, 3, 5, 7}) {
   recipe.edge.kernel = static_cast<std::uint8_t>(kernel);
   CHECK(recipe.valid() == std::ranges::contains(choices, kernel));
  }
 }
 recipe.edge = {.algorithm = imaging::AssistEdgeAlgorithm::Canny, .low = .8F, .high = .5F};
 CHECK_FALSE(recipe.valid());
 recipe.edge.high = recipe.edge.low;
 CHECK(recipe.valid());
}
TEST_CASE("Named Live profiles restore only Live settings and reject invalid records atomically", "[gui][settings][live][profiles]") {
 namespace live = backend::media::live;
 testsupport::ScopedTempDir root{"live-profiles"};
 auto initial = contracts::default_gui_settings_state();
 auto& setup = initial.workflows.live;
 setup.source = live::LiveSource::VideoDevice;
 setup.video_device_path = "/dev/video7";
 REQUIRE(setup.capture_regions.empty());
 setup.capture_regions = {{0, -80}, {-400, 0}, {400, 0}};
 setup.policy.classes = {{{7, {"scope"}}, .35F, 1, 2}};
 const live::LiveSpatialBinding binding{setup.source, {9, 3}, {640, 480}, {0, 0, 432, 432}};
 setup.policy.regions = {{{1}, live::LiveRuleKind::Allowed, true, setup.policy.classes[0].key, binding, {10, 10, 300, 300}, true}};
 live::LiveAssistLayer layer{.id = {1}, .target = setup.policy.classes[0].key, .binding = binding, .domain = setup.policy.regions[0].area, .allow_cutoff = true};
 layer.recipe.color.enabled = true;
 layer.name = "Scope color";
 setup.policy.layers = {layer};
 const auto location = test_support::install_settings(root.path(), initial);
 test_support::LoadedSettingsFixture fixture{location};
 auto& settings = fixture.settings;
 const auto saved = settings.LiveProfile({contracts::LiveProfileOperation::Save, {"Scope"}});
 REQUIRE(saved.live_profiles == std::vector<contracts::LiveProfileName>{{"Scope"}});
 const auto file = root.path() / "live-profiles/Scope.json";
 REQUIRE(std::filesystem::is_regular_file(file));
 SECTION("current fields retain their saved values") {}
 SECTION("missing display and nested assist fields use declaration defaults") {
  std::ifstream input(file);
  auto record = nlohmann::json::parse(input);
  auto& live_record = record["live"];
  live_record["display"].erase("neon_masks");
  live_record["display"].erase("mask_opacity");
  live_record["policy"]["layers"][0].erase("touching_mask_only");
  auto& recipe = live_record["policy"]["layers"][0]["recipe"];
  for (const auto* key :
   {"closed_only", "smooth_mask", "contour_radius", "density_threshold", "remove_islands", "maximum_islands", "minimum_island_area", "minimum_segment_width", "maximum_segment_width",
    "width_from_inside", "fill_holes", "hint"})
   recipe.erase(key);
  recipe["edge"].erase("gap_radius");
  recipe["edge"].erase("fill_white");
  mmltk::testsupport::write_text_file(file, record.dump());
  auto document = contracts::snapshot_gui_settings(saved.settings_state);
  document["workflows"]["live"] = live_record;
  auto restored = contracts::default_gui_settings_state();
  contracts::apply_gui_settings(document, restored);
  INFO(nlohmann::json::diff(contracts::snapshot_gui_settings(saved.settings_state), contracts::snapshot_gui_settings(restored)).dump());
  CHECK(restored == saved.settings_state);
 }
 REQUIRE(settings.Reset({}).settings_state.workflows.live.capture_regions.empty());
 contracts::SettingsUpdateRequest edits;
 edits.updates.push_back({"workflows.live.display.confidence", .9});
 edits.updates.push_back({"workflows.train.request.batch_size", std::uint64_t{2}});
 const auto changed = settings.Update(std::move(edits));
 settings.LockTrainingConfiguration(changed.revision);
 const auto loaded = settings.LiveProfile({contracts::LiveProfileOperation::Load, {"Scope"}});
 settings.UnlockTrainingConfiguration();
 auto expected = changed.settings_state;
 expected.workflows.live = saved.settings_state.workflows.live;
 expected.workflows.live.reuse_spatial_bindings = true;
 CHECK(loaded.settings_state == expected);
 CHECK(loaded.settings_state.workflows.live.capture_regions == setup.capture_regions);
 CHECK(loaded.settings_state.workflows.live.policy.regions[0].allow_cutoff);
 CHECK(loaded.settings_state.workflows.live.policy.layers[0].allow_cutoff);
 CHECK(loaded.settings_state.workflows.live.policy.regions[0].binding.geometry.session == 0);
 const auto stable = settings.snapshot();
 std::ifstream input(file);
 const auto valid_record = nlohmann::json::parse(input);
 for (const auto invalid_patch : {R"({"version":99})", R"({"live":{"display":{"mask_opacity":1.5}}})", R"({"live":{"display":{"unknown":true}}})", R"({"live":{"policy":{"layers":false}}})"}) {
  auto invalid_record = valid_record;
  invalid_record.merge_patch(nlohmann::json::parse(invalid_patch));
  const auto invalid_text = invalid_record.dump();
  mmltk::testsupport::write_text_file(file, invalid_text);
  CHECK_THROWS(settings.LiveProfile({contracts::LiveProfileOperation::Load, {"Scope"}}));
  CHECK(settings.snapshot() == stable);
  CHECK(mmltk::testsupport::read_text_file(file) == invalid_text);
 }
 CHECK_THROWS(settings.LiveProfile({contracts::LiveProfileOperation::Save, {"../escape"}}));
 CHECK(settings.snapshot() == stable);
 (void)settings.LiveProfile({contracts::LiveProfileOperation::Save, {"Scope"}});
 test_support::LoadedSettingsFixture reopened{location};
 CHECK(reopened.settings.snapshot().live_profiles == stable.live_profiles);
 CHECK(reopened.settings.snapshot().settings_state == expected);
}
TEST_CASE("Live policy edits preserve independent settings and bind class and pixel meaning", "[gui][settings][live]") {
 namespace live = backend::media::live;
 testsupport::ScopedTempDir root{"live-policy-settings"};
 test_support::LoadedSettingsFixture fixture{services::SettingsLocation{(root.path() / "settings.json").string()}};
 auto& settings = fixture.settings;
 const auto materialized = settings.materialization_facts();
 auto selection_state = materialized.settings;
 const auto selected = contracts::live_save_selection(selection_state, {47, 35});
 CHECK_FALSE(selected.explicit_bin);
 CHECK(selected.source == contracts::resolve_explore_source(selection_state));
 selection_state.workflows.live.samples.bin_override = "/other/custom.bin";
 const auto explicit_source = contracts::live_save_selection(selection_state, {47, 35});
 CHECK(explicit_source.explicit_bin);
 CHECK(explicit_source.source.compiled_source == selection_state.workflows.live.samples.bin_override);
 CHECK(explicit_source.source.selection == contracts::ExploreDatasetSource::Custom);
 const auto original = settings.live_policy_candidate();
 CHECK(original.inherited_confidence == live::kDefaultLiveConfidence);
 const live::LiveClassOverride first{{7, {"red"}}, .42F, 1, 2};
 const live::LiveClassOverride second{{8, {"red"}}, .84F};
 live::LiveClassEdit insert;
 insert.value = first;
 auto unrelated = std::async(std::launch::async, [&] {
  contracts::SettingsUpdateRequest request;
  request.updates.push_back({"workflows.live.capture_crop.width", std::uint64_t{909}});
  return settings.Update(std::move(request));
 });
 auto accepted = settings.CommitLivePolicy(original.version, insert);
 (void)unrelated.get();
 CHECK(settings.snapshot().settings_state.workflows.live.capture_crop.width == 909);
 CHECK_THROWS_AS(settings.CommitLivePolicy(original.version, insert), contracts::BusyError);
 CHECK_THROWS_AS(settings.CommitLivePolicy(accepted.version, insert), contracts::InvalidIntentError);
 contracts::SettingsUpdateRequest threshold;
 threshold.updates.push_back({"workflows.live.display.confidence", .625});
 const auto updated = settings.Update(std::move(threshold));
 CHECK(updated.live_policy_version == accepted.version);
 const auto inherited = settings.live_policy_candidate();
 CHECK(inherited.version == accepted.version);
 CHECK(inherited.policy == accepted.policy);
 CHECK(inherited.inherited_confidence == .625F);
 CHECK(accepted.inherited_confidence == original.inherited_confidence);
 insert.index = 1;
 insert.value = second;
 accepted = settings.CommitLivePolicy(accepted.version, insert);
 CHECK(accepted.policy.classes == std::vector<live::LiveClassOverride>{first, second});
 live::LiveRegionEdit region;
 region.value = live::LivePolicyRegion{.id = {4}, .target = first.key, .binding = {live::LiveSource::Screen, {9, 3}, {400, 300}, {25, 60, 120, 90}}, .area = {25, 65, 12, 13}};
 accepted = settings.CommitLivePolicy(accepted.version, region);
 const auto binding = region.value->binding;
 auto moved_crop = binding;
 ++moved_crop.sampled.x;
 CHECK_FALSE(binding.matches(moved_crop));
 live::LiveAssistLayer layer{.id = {12}, .target = first.key, .binding = binding};
 layer.recipe.connected = true;
 layer.recipe.color.enabled = true;
 layer.recipe.minimum_segment_width = 6;
 layer.recipe.maximum_segment_width = 4;
 layer.recipe.width_from_inside = true;
 live::LiveLayerEdit add_layer;
 add_layer.value = layer;
 accepted = settings.CommitLivePolicy(accepted.version, add_layer);
 {
  auto scoped = add_layer;
  scoped.operation = live::LiveListOperation::Replace;
  scoped.value->domain = region.value->area;
  auto policy = accepted.policy;
  REQUIRE(contracts::apply_live_policy_edit(policy, scoped));
  auto independent = *scoped.value;
  independent.id.value += 1;
  independent.domain->x += 1;
  policy.layers.push_back(independent);
  auto& scoped_layer = policy.layers.front();
  scoped_layer.recipe.seeds.push_back({backend::imaging::AssistSeedOperation::Add, 6, 14});
  const auto preserved = scoped_layer.recipe;
  auto resized = region;
  resized.operation = live::LiveListOperation::Replace;
  resized.value->area.width += 7;
  resized.value->area.x += 3;
  REQUIRE(contracts::apply_live_policy_edit(policy, resized));
  CHECK(policy.layers.front().domain == resized.value->area);
  CHECK(policy.layers.front().recipe == preserved);
  CHECK(policy.layers.back() == independent);
  auto undo = region;
  undo.operation = live::LiveListOperation::Replace;
  REQUIRE(contracts::apply_live_policy_edit(policy, undo));
  CHECK(policy.layers.front().domain == region.value->area);
  CHECK(policy.layers.front().recipe == preserved);
 }
 auto invalid_layer = add_layer;
 invalid_layer.value->id.value += 1;
 invalid_layer.value->recipe.color.swatch.hue = 361;
 CHECK_THROWS_AS(settings.CommitLivePolicy(original.version, invalid_layer), contracts::BusyError);
 CHECK_THROWS_AS(settings.CommitLivePolicy(accepted.version, invalid_layer), contracts::InvalidIntentError);
 CHECK(settings.live_policy_candidate().policy == accepted.policy);
 live::LiveSeedEdit seed;
 seed.layer = layer.id;
 seed.value = backend::imaging::AssistSeed{backend::imaging::AssistSeedOperation::Add, 6, 14};
 accepted = settings.CommitLivePolicy(accepted.version, seed);
 seed.index = 1;
 seed.value = backend::imaging::AssistSeed{backend::imaging::AssistSeedOperation::Subtract, 11, 18};
 accepted = settings.CommitLivePolicy(accepted.version, seed);
 seed.value.reset();
 seed.operation = live::LiveListOperation::Move;
 accepted = settings.CommitLivePolicy(accepted.version, seed);
 CHECK(accepted.policy.layers.front().recipe.seeds.front().operation == backend::imaging::AssistSeedOperation::Subtract);
 accepted = settings.CommitLivePolicy(accepted.version, live::LiveCropRuleEdit{2, {true, true}});
 CHECK(accepted.policy.crops == std::vector<live::LiveCropRule>{{}, {}, {true, true}});
 accepted = settings.CommitLivePolicy(accepted.version, live::LiveCropRuleEdit{1, {true, true}});
 CHECK_FALSE(accepted.policy.crops.front().save_false_positives);
 CHECK_THROWS_AS(settings.CommitLivePolicy(accepted.version, live::LiveCropRuleEdit{16, {true, true}}), contracts::InvalidIntentError);
 const auto saved = services::SettingsStore::load(fixture.location.value());
 REQUIRE(saved.succeeded());
 CHECK(saved.settings->workflows.live.policy == accepted.policy);
 SettingsSystem restarted;
 REQUIRE(restarted.Load(fixture.location).applied());
 const auto restored = restarted.live_policy_candidate();
 CHECK(restored.inherited_confidence == inherited.inherited_confidence);
 REQUIRE(restored.policy.regions.size() == 1);
 CHECK(restored.policy.classes == accepted.policy.classes);
 CHECK(restored.policy.crops == accepted.policy.crops);
 CHECK_FALSE(restored.policy.regions.front().binding.matches(binding));
 CHECK_FALSE(restored.policy.layers.front().binding->matches(binding));
 CHECK(restored.policy.layers.front().recipe == accepted.policy.layers.front().recipe);
 contracts::SettingsUpdateRequest model;
 model.updates.push_back({"workflows.live.engine", static_cast<std::uint64_t>(backend::models::rfdetr::InferenceArtifactKind::Onnx)});
 (void)settings.Update(std::move(model));
 CHECK_THROWS_AS(settings.CommitLivePolicy(accepted.version, live::LivePolicyReset{}), contracts::BusyError);
 accepted = settings.live_policy_candidate();
 const auto before = accepted;
 add_layer.operation = live::LiveListOperation::Replace;
 add_layer.value->recipe.seeds.resize(backend::imaging::kAssistSeedCapacity + 1);
 CHECK_THROWS_AS(settings.CommitLivePolicy(accepted.version, add_layer), contracts::InvalidIntentError);
 CHECK_THROWS_AS(settings.CommitLivePolicy(accepted.version, live::LiveGainEdit{std::numeric_limits<float>::quiet_NaN()}), contracts::InvalidIntentError);
 CHECK(settings.live_policy_candidate().version == before.version);
 CHECK(settings.live_policy_candidate().policy == before.policy);
 const auto reset = settings.CommitLivePolicy(accepted.version, live::LivePolicyReset{});
 CHECK(reset.policy == live::LiveDetectionPolicy{});
 CHECK(reset.inherited_confidence == inherited.inherited_confidence);
}
TEST_CASE("Live accepts the last reloadable escaped preference and preserves the file after overflow", "[gui][settings][live]") {
 namespace live = backend::media::live;
 namespace serial = frameworks::serialization;
 testsupport::ScopedTempDir root{"live-policy-json-bound"};
 const auto path = root.path() / "settings.json";
 const services::SettingsLocation location{path.string()};
 auto draft = contracts::default_gui_settings_state();
 draft.ui.dark_mode = !draft.ui.dark_mode;
 auto& record = draft.workflows.live;
 const auto limits = contracts::kLiveSettingsPersistenceLimits;
 std::vector<std::byte> scratch(limits.max_bytes);
 const auto encoded_json_size = [&] { return serial::reflected_json(record, scratch, limits).dump().size(); };
 const std::string escaped_name(backend::data::catalog::kClassNameCapacity, '\1');
 live::LiveClassOverride next;
 for (std::uint64_t catalog = 1; catalog <= 48; ++catalog) {
  next = {{catalog, {escaped_name}}, .5F};
  record.policy.classes.push_back(next);
  if (encoded_json_size() > limits.max_bytes) break;
 }
 REQUIRE(encoded_json_size() > limits.max_bytes);
 REQUIRE(serial::measure(record, limits));
 record.policy.classes.pop_back();
 REQUIRE_FALSE(record.policy.classes.empty());
 const auto last = record.policy.classes.back();
 record.policy.classes.pop_back();
 test_support::ObservedSettingsFixture fixture{location, draft};
 auto& settings = fixture.settings;
 const auto& published = fixture.published;
 auto candidate = settings.live_policy_candidate();
 live::LiveClassEdit insert;
 insert.index = static_cast<std::uint16_t>(candidate.policy.classes.size());
 insert.value = last;
 candidate = settings.CommitLivePolicy(candidate.version, insert);
 const auto accepted = settings.snapshot();
 const auto before = testsupport::read_text_file(path);
 const auto events = published;
 ++insert.index;
 insert.value = next;
 CHECK_THROWS_AS(settings.CommitLivePolicy(candidate.version, insert), contracts::InvalidIntentError);
 CHECK(published == events);
 CHECK(settings.snapshot() == accepted);
 CHECK(testsupport::read_text_file(path) == before);
 SettingsSystem reopened;
 REQUIRE(reopened.Load(location).applied());
 CHECK(reopened.snapshot().settings_state == accepted.settings_state);
 CHECK(reopened.snapshot().settings_state.ui.dark_mode == draft.ui.dark_mode);
 CHECK(testsupport::read_text_file(path) == before);
}
TEST_CASE("A Live edit preserves independently pending settings and refuses an incompatible retry base", "[gui][settings][live]") {
 namespace live = backend::media::live;
 testsupport::ScopedTempDir root{"live-policy-retry"};
 const services::SettingsLocation location{(root.path() / "settings.json").string()};
 const live::LiveClassOverride first{{1, {"red"}}, .4F}, last{{1, {"blue"}}, .8F};
 auto initial = contracts::default_gui_settings_state();
 initial.workflows.live.policy.classes = {first, last};
 test_support::ObservedSettingsFixture fixture{location, initial};
 auto& settings = fixture.settings;
 const auto& published = fixture.published;
 const auto load_events = published;
 const auto original = settings.live_policy_candidate();
 auto expected = original.policy;
 const auto blocked = root.path() / "settings.json.tmp";
 REQUIRE(std::filesystem::create_directory(blocked));
 testsupport::write_text_file(blocked / "occupied", "preserve the simulated failure across attempts");
 const auto unblock = [&] { REQUIRE(std::filesystem::remove_all(blocked) == 2); };
 contracts::SettingsUpdateRequest pending;
 pending.updates.push_back({"workflows.live.capture_crop.width", std::uint64_t{781}});
 pending.updates.push_back({"workflows.live.display.confidence", .75});
 SECTION("unrelated fields survive a successful merged commit") {
  REQUIRE_THROWS_AS(settings.Update(std::move(pending)), contracts::FailedError);
  CHECK(settings.snapshot().settings_state.workflows.live.capture_crop.width != 781);
  CHECK(settings.live_policy_candidate().inherited_confidence == original.inherited_confidence);
  unblock();
  CHECK(settings.CommitLivePolicy(original.version, live::LiveGainEdit{4}).policy.gain == 4.F);
  expected.gain = 4;
 }
 SECTION("an ordered edit recovers through identical resubmission") {
  live::LiveClassEdit edit;
  SECTION("insert between two entries") {
   const live::LiveClassOverride middle{{1, {"green"}}, .6F};
   edit.index = 1;
   edit.value = middle;
   expected.classes = {first, middle, last};
  }
  SECTION("move the first entry to the end") {
   edit.operation = live::LiveListOperation::Move;
   edit.destination = 1;
   expected.classes = {last, first};
  }
  REQUIRE_THROWS_AS(settings.Update(std::move(pending)), contracts::FailedError);
  REQUIRE_THROWS_AS(settings.CommitLivePolicy(original.version, edit), contracts::FailedError);
  REQUIRE_THROWS_AS(settings.CommitLivePolicy(original.version, edit), contracts::FailedError);
  CHECK(settings.live_policy_candidate().policy == original.policy);
  CHECK(settings.live_policy_candidate().version == original.version);
  CHECK(settings.live_policy_candidate().inherited_confidence == original.inherited_confidence);
  unblock();
  REQUIRE_THROWS_AS(settings.CommitLivePolicy(original.version, live::LiveGainEdit{6}), contracts::BusyError);
  CHECK(published == load_events);
  const auto recovered = settings.CommitLivePolicy(original.version, edit);
  CHECK(recovered.policy == expected);
  CHECK(recovered.version > original.version);
  CHECK_THROWS_AS(settings.CommitLivePolicy(original.version, edit), contracts::BusyError);
 }
 SECTION("a pending model selection keeps its policy base") {
  const auto selected = backend::models::rfdetr::InferenceArtifactKind::Onnx;
  pending.updates.push_back({"workflows.live.engine", static_cast<std::uint64_t>(selected)});
  REQUIRE_THROWS_AS(settings.Update(std::move(pending)), contracts::FailedError);
  unblock();
  REQUIRE_THROWS_AS(settings.CommitLivePolicy(original.version, live::LiveGainEdit{6}), contracts::BusyError);
  REQUIRE_THROWS_AS(settings.CommitLivePolicy(original.version, live::LiveGainEdit{original.policy.gain}), contracts::BusyError);
  REQUIRE(settings.Retry().applied());
  CHECK(settings.snapshot().settings_state.workflows.live.engine == selected);
 }
 const auto applied = settings.snapshot();
 CHECK(published == load_events + 1);
 CHECK(applied.live_policy_version > original.version);
 CHECK(applied.settings_state.workflows.live.capture_crop.width == 781);
 CHECK(settings.live_policy_candidate().inherited_confidence == .75F);
 CHECK(applied.settings_state.workflows.live.policy == expected);
 SettingsSystem reopened;
 REQUIRE(reopened.Load(location).applied());
 CHECK(reopened.snapshot().settings_state == applied.settings_state);
}
}  // namespace mmltk::controller
