#include "support/settings_test_fixture.h"
#include "test_support/async/async_test_utils.hpp"
#include "controller/services/file_dialog/file_dialog_catalog.h"
#include "support/file_dialog_fixture.h"
#include "controller/services/settings/settings_system.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/contracts/settings/gui_settings.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "test_support/filesystem_test_utils.hpp"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <atomic>
#include <array>
#include <barrier>
#include <concepts>
#include <cstdint>
#include <filesystem>
#include <future>
#include <fstream>
#include <algorithm>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <initializer_list>
#include <vector>
using namespace mmltk::controller::test_support;

namespace mmltk::controller {
namespace {
namespace test = mmltk::testsupport;
namespace reflect = mmltk::frameworks::reflection;
using Value = mmltk::frameworks::serialization::wire::FlatValue;
namespace rf = mmltk::backend::models::rfdetr;

bool queue_failed_dark_mode_update(SettingsSystem& settings, const std::filesystem::path& root) {
  const bool requested = !settings.snapshot().settings_state.ui.dark_mode;
  const auto settings_path = root / "settings.json";
  REQUIRE(std::filesystem::remove(settings_path));
  REQUIRE(std::filesystem::create_directory(settings_path));
  contracts::SettingsUpdateRequest request;
  request.updates.emplace_back(contracts::SettingsValueUpdate{
    .path = "ui.dark_mode",
    .value = Value{requested},
  });
  CHECK_THROWS_AS(settings.Update(std::move(request)), contracts::FailedError);
  CHECK(settings.snapshot().settings_state.ui.dark_mode != requested);
  return requested;
}

contracts::SettingsUpdateRequest model_count_update(std::uint32_t count) {
  contracts::SettingsUpdateRequest request;
  request.training_model_count = count;
  return request;
}

TEST_CASE(
    "System Info selections persist independently of setup progress and reject unsupported clean "
    "channel order",
    "[controller][settings][dma_settings]") {
  using namespace backend::media::capture;
  using backend::data::SourceTransfer;
  using frameworks::gpu::SourceChannels;
  const test::ScopedTempDir root("dma-settings");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const auto value = [](auto choice) {
    return Value{static_cast<std::uint64_t>(choice)};
  };
  contracts::SettingsUpdateRequest edit;
  edit.updates = {{"workflows.explore.source_transfer", value(SourceTransfer::DmaRequired)},
                  {"workflows.live.capture_transport.camera", value(CaptureTransport::UsbVramDma)},
                  {"workflows.live.capture_transport.desktop", value(DesktopTransport::PipeWire)},
                  {"workflows.live.capture_transport.clean_order", value(SourceChannels::Rgb)}};
  const auto saved = settings.Update(edit);
  CHECK(saved.settings_state.workflows.live.capture_transport ==
        CaptureSelection{CaptureTransport::UsbVramDma, DesktopTransport::PipeWire,
                         SourceChannels::Rgb});
  for (const auto order : {SourceChannels::Yuv, SourceChannels::Scalar}) {
    edit.updates.back().value = value(order);
    CHECK_THROWS_AS(settings.Update(edit), contracts::InvalidIntentError);
  }
  LoadedSettingsFixture reopened(location);
  CHECK(reopened.settings.snapshot().settings_state == saved.settings_state);
  const auto status = reopened.settings.Setup({});
  CHECK(status.saved_explore.source_transfer == SourceTransfer::DmaRequired);
  CHECK_FALSE(status.source_override);
  CHECK(status.operation == 0);
  CHECK(status.phase == contracts::SetupPhase::Idle);
}

TEST_CASE("Unequal worker placement and normalization persist as one validated training edit",
          "[controller][settings][training]") {
  const test::ScopedTempDir root("training-worker-settings");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const auto integers = [](std::initializer_list<int> values) {
    std::vector<Value> items;
    for (const auto n : values)
      items.emplace_back(std::int64_t{n});
    auto result =
        Value::array(items, {.max_bytes = 64U, .max_items = values.size(), .max_depth = 1U});
    REQUIRE(result);
    return *result;
  };
  contracts::SettingsUpdateRequest edit;
  const auto add = [&](const char* field, Value value) {
    edit.updates.push_back({std::string("workflows.train.request.") + field, std::move(value)});
  };
  add("batch_size", Value{std::uint64_t{30}});
  add("device_ids", integers({0, 1}));
  add("worker_devices", integers({0, 0, 1, 1}));
  add("transport", Value{static_cast<std::uint64_t>(rf::TrainingTransport::CudaStore)});
  add("rank_batches", integers({10, 10, 5, 5}));
  add("rank_caps", integers({12, 12, 7, 7}));
  add("automatic_batches", Value{true});
  add("normalization",
      Value{static_cast<std::uint64_t>(rf::TrainingNormalization::AlternateCardGlobal)});
  add("desktop_reserve_mib", Value{std::int64_t{1024}});
  add("execution_lanes", Value{std::int64_t{1}});
  const auto saved = settings.Update(edit).settings_state.workflows.train.request;
  REQUIRE(saved.rank_batches == std::vector<int>{10, 10, 5, 5});
  REQUIRE(saved.rank_caps == std::vector<int>{12, 12, 7, 7});
  REQUIRE(saved.normalization == rf::TrainingNormalization::AlternateCardGlobal);
  edit.updates.clear();
  add("rank_caps", integers({9, 12, 7, 7}));
  CHECK_THROWS_AS(settings.Update(edit), contracts::InvalidIntentError);
  LoadedSettingsFixture restored(location);
  CHECK(restored.settings.snapshot().settings_state.workflows.train.request == saved);
  auto old = contracts::snapshot_gui_settings(restored.settings.snapshot().settings_state);
  auto& training = old.at("workflows").at("train").at("training");
  reflect::visit_materialized_members<rf::TrainingBatchPolicy>([&]<class Field>(const auto&) {
    REQUIRE(training.erase(std::string(reflect::materialized_member_name<Field::pointer>())) == 1);
  });
  auto migrated = contracts::default_gui_settings_state();
  contracts::apply_gui_settings(old, migrated);
  CHECK(static_cast<const rf::TrainingBatchPolicy&>(migrated.workflows.train.request) ==
        rf::TrainingBatchPolicy{});
}

TEST_CASE(
    "loading Train models applies catalog hyperparameters while later edits and Resume retain "
    "their settings",
    "[controller][settings][model_defaults]") {
  const test::ScopedTempDir root("model-training-defaults");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  auto configure = model_count_update(2);
  configure.updates.push_back({"workflows.train.compile_output.format", Value{std::uint64_t{13}}});
  configure.updates.push_back({"workflows.train.compile_output.shards", Value{std::uint64_t{2}}});
  configure.updates.push_back(
      {"workflows.train.compile_output.byte_budget", Value{std::uint64_t{500000000000ULL}}});
  configure.updates.push_back(
      {"workflows.train.request.recipe.optimizer", Value{std::uint64_t{1}}});
  configure.updates.push_back({"workflows.train.request.recipe.lr", Value{0.003}});
  configure.updates.push_back({"workflows.train.request.epochs", Value{std::int64_t{7}}});
  const auto configured = settings.Update(std::move(configure)).settings_state;
  REQUIRE(configured.workflows.train.compile_output.shards == 2);
  REQUIRE(configured.workflows.train.compile_output.format ==
          backend::data::CompileFormat::Tensor13);
  REQUIRE(configured.workflows.train.compile_output.byte_budget == 500000000000ULL);
  const auto models = configured.workflows.train.request.lane_configuration.models;
  for (const auto& preset : rf::kPresetCatalog) {
    contracts::SettingsUpdateRequest select;
    select.updates.push_back({"workflows.train.model_source", Value{std::uint64_t{0}}});
    select.updates.push_back(
        {"workflows.train.request.preset_name", *Value::text(preset.preset_name, 256)});
    select.updates.push_back(
        {"workflows.train.request.resolution", Value{std::int64_t{preset.resolution}}});
    const auto loaded = settings.Update(select).settings_state;
    const auto& request = loaded.workflows.train.request;
    CHECK(static_cast<const rf::TrainHyperparameters&>(request) == preset.training_defaults);
    CHECK(static_cast<const rf::TrainRecipeValues&>(request.recipe) ==
          preset.training_defaults.recipe);
    CHECK(request.recipe.optimizer == rf::TrainOptimizerKind::AdamW);
    CHECK(request.recipe.lr == 1e-4);
    CHECK(request.recipe.lr_encoder == 1.5e-4);
    CHECK(request.recipe.weight_decay == 1e-4);
    CHECK(request.recipe.encoder_layer_decay == 0.8);
    CHECK(request.recipe.lr_component_decay == 0.7);
    CHECK(request.epochs == 100);
    CHECK(request.batch_size == 4);
    CHECK(request.val_batch_size == 0);
    CHECK(request.grad_accum_steps == 1);
    CHECK(request.use_ema);
    CHECK(request.eval_max_dets == 500);
    REQUIRE(request.lane_configuration.models.size() == models.size());
    for (std::size_t index = 0; index < models.size(); ++index) {
      CHECK(request.lane_configuration.models[index].model_id == models[index].model_id);
      CHECK(request.lane_configuration.models[index].seed == models[index].seed);
      CHECK(request.lane_configuration.models[index].recipe == request.recipe);
    }
    CHECK(request.train_compiled_path == configured.workflows.train.request.train_compiled_path);
    CHECK(loaded.workflows.train.output == configured.workflows.train.output);
    CHECK(loaded.workflows.train.compile_output == configured.workflows.train.compile_output);
    CHECK(nlohmann::json(loaded.workflows.validate) ==
          nlohmann::json(configured.workflows.validate));
    // One atomic selection can include deliberate user values, in either order.
    select.updates.insert(select.updates.begin(),
                          {"workflows.train.request.recipe.lr", Value{0.00023}});
    select.updates.push_back({"workflows.train.request.epochs", Value{std::int64_t{9}}});
    const auto edited = settings.Update(std::move(select)).settings_state;
    CHECK(edited.workflows.train.request.recipe.lr == 0.00023);
    CHECK(edited.workflows.train.request.epochs == 9);
    contracts::SettingsUpdateRequest unrelated;
    unrelated.updates.push_back({"ui.dark_mode", Value{!edited.ui.dark_mode}});
    const auto retained = settings.Update(std::move(unrelated)).settings_state;
    CHECK(retained.ui.dark_mode != edited.ui.dark_mode);
    CHECK(retained.workflows.train.request == edited.workflows.train.request);
  }
  auto continuation = settings.snapshot().settings_state.workflows.train.request;
  continuation.epochs = 17;
  continuation.batch_size = 3;
  continuation.use_ema = false;
  settings.RestoreTrainingCheckpoint(continuation, "/saved/session.json");
  const auto restored = settings.snapshot().settings_state.workflows.train.request;
  CHECK(static_cast<const rf::TrainHyperparameters&>(restored) ==
        static_cast<const rf::TrainHyperparameters&>(continuation));
  CHECK(restored.recipe == continuation.recipe);
  LoadedSettingsFixture reloaded(location);
  CHECK(reloaded.settings.snapshot().settings_state == settings.snapshot().settings_state);
  contracts::SettingsUpdateRequest custom;
  custom.updates.push_back(
      {"workflows.train.request.weights_path", *Value::text("/new/model.pt", 256)});
  const auto transferred =
      settings.Update(std::move(custom)).settings_state.workflows.train.request;
  CHECK(static_cast<const rf::TrainHyperparameters&>(transferred) ==
        rf::kPresetCatalog.back().training_defaults);
  CHECK(transferred.resume_path.empty());
  CHECK(transferred.weights_path == "/new/model.pt");
  LoadedSettingsFixture reopened(location);
  CHECK(reopened.settings.snapshot().settings_state == settings.snapshot().settings_state);
}

TEST_CASE("Resume distinguishes persisted epoch edits from fresh selection defaults",
          "[controller][settings][training]") {
  const test::ScopedTempDir root("resume-epochs");
  LoadedSettingsFixture fixture(install_settings(root.path()));
  const auto session = root / "session.json";
  contracts::SettingsUpdateRequest select;
  select.updates.push_back(
      {"workflows.train.request.weights_path", *Value::text(session.string(), 256)});
  auto saved = fixture.settings.Update(select).settings_state.workflows.train.request;
  REQUIRE(saved.epochs > 11);
  REQUIRE(saved.resume_path.empty());
  saved.epochs = 7;
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back({"workflows.train.request.epochs", Value{std::int64_t{11}}});
  (void)fixture.settings.Update(std::move(edit));
  LoadedSettingsFixture reopened(fixture.location);
  reopened.settings.RestoreTrainingCheckpoint(saved, session);
  CHECK(reopened.settings.snapshot().settings_state.workflows.train.request.epochs == 11);
  (void)reopened.settings.Update(std::move(select));
  LoadedSettingsFixture fresh(fixture.location);
  fresh.settings.RestoreTrainingCheckpoint(saved, session);
  CHECK(fresh.settings.snapshot().settings_state.workflows.train.request.epochs == 7);
}

TEST_CASE(
    "Training settlement retains the published session with independent output edits and atomic "
    "retry",
    "[controller][settings][training]") {
  const test::ScopedTempDir root("training-selection");
  const services::SettingsLocation location{(root / "settings.json").string()};
  auto initial = contracts::default_gui_settings_state();
  auto& request = initial.workflows.train.request;
  request.from_scratch = true;
  request.epochs = 17;
  ObservedSettingsFixture fixture{location, initial};
  auto& settings = fixture.settings;
  settings.LockTrainingConfiguration(settings.snapshot().revision);
  contracts::SettingsUpdateRequest output;
  output.updates = {
    {"workflows.train.output.automatic", Value{false}},
    {"workflows.train.output.directory", *Value::text("/next/output", 256)},
  };
  const auto edited = settings.Update(std::move(output));
  const auto published = root / "output/train/run-0001/session.json";
  settings.UnlockTrainingConfiguration(published);
  const auto saved = settings.snapshot();
  CHECK(saved.revision == edited.revision + 1);
  CHECK(fixture.published == 3);
  const auto& train = saved.settings_state.workflows.train;
  CHECK(train.output == edited.settings_state.workflows.train.output);
  CHECK(train.model_source == contracts::ModelSelectionSource::Custom);
  CHECK(train.request.weights_path == published);
  CHECK_FALSE(train.request.from_scratch);
  CHECK(train.request.epochs == 17);
  LoadedSettingsFixture reopened(location);
  CHECK(reopened.settings.snapshot().settings_state == saved.settings_state);
  auto checkpoint = train.request;
  checkpoint.epochs = 9;
  reopened.settings.RestoreTrainingCheckpoint(checkpoint, published);
  CHECK(reopened.settings.snapshot().settings_state.workflows.train.request.epochs == 17);
  settings.LockTrainingConfiguration(saved.revision);
  settings.UnlockTrainingConfiguration();
  CHECK(settings.snapshot().revision == saved.revision);
  settings.LockTrainingConfiguration(saved.revision);
  const auto file = root / "settings.json";
  REQUIRE(std::filesystem::remove(file));
  REQUIRE(std::filesystem::create_directory(file));
  const auto next = root / "next/session.json";
  CHECK_THROWS_AS(settings.UnlockTrainingConfiguration(next), contracts::FailedError);
  CHECK(settings.snapshot().revision == saved.revision);
  CHECK(settings.snapshot().settings_state == saved.settings_state);
  CHECK(fixture.published == 3);
  REQUIRE(std::filesystem::remove(file));
  REQUIRE(settings.Retry().applied());
  CHECK(fixture.published == 4);
  const auto retried = settings.snapshot();
  CHECK(retried.revision == saved.revision + 1U);
  CHECK(retried.settings_state.workflows.train.request.weights_path == next);
  LoadedSettingsFixture verified(location);
  CHECK(verified.settings.snapshot() == retried);
}

TEST_CASE("scratch Train choice persists with legacy off and ordinary Resume restoration",
          "[controller][settings][encoder_pretraining]") {
  const test::ScopedTempDir root("scratch-settings");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  CHECK_FALSE(settings.snapshot().settings_state.workflows.train.request.from_scratch);
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back({.path = "workflows.train.request.from_scratch", .value = Value{true}});
  static_cast<void>(settings.Update(std::move(edit)));
  LoadedSettingsFixture restored{location};
  auto request = restored.settings.snapshot().settings_state.workflows.train.request;
  CHECK(request.from_scratch);
  request.encoder_weights_path = "/missing/source.safetensors";
  restored.settings.RestoreTrainingCheckpoint(request, "/saved/session.json");
  const auto resume = restored.settings.snapshot().settings_state.workflows.train;
  CHECK_FALSE(resume.request.from_scratch);
  CHECK(resume.request.encoder_weights_path.empty());
  CHECK(resume.request.resume_path == "/saved/session.json");
  CHECK(resume.request.weights_path == "/saved/session.json");
  CHECK(resume.model_source == contracts::ModelSelectionSource::Custom);
  auto document = contracts::snapshot_gui_settings(restored.settings.snapshot().settings_state);
  CHECK_FALSE(document["workflows"]["train"]["training"].contains("validation_loss"));
  document["workflows"]["train"]["training"]["validation_loss"] = true;
  document["workflows"]["train"]["training"].erase("from_scratch");
  auto legacy = contracts::default_gui_settings_state();
  contracts::apply_gui_settings(document, legacy);
  CHECK_FALSE(legacy.workflows.train.request.from_scratch);
  CHECK_FALSE(contracts::snapshot_gui_settings(legacy)["workflows"]["train"]["training"].contains(
      "validation_loss"));
}

TEST_CASE("prediction source saving choices persist independently",
          "[controller][systems][settings][prediction]") {
  const test::ScopedTempDir root("prediction-saving-settings");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const auto defaults = settings.snapshot().settings_state.workflows.predict.saving;
  CHECK(defaults.single_enabled);
  CHECK(defaults.compiled_enabled);
  CHECK(defaults.compiled_percent == 10U);
  CHECK(defaults.video_enabled);
  CHECK(defaults.video_mode == contracts::PredictionVideoSaving::Full);
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back(
      {.path = "workflows.predict.saving.single_enabled", .value = Value{false}});
  edit.updates.push_back(
      {.path = "workflows.predict.saving.compiled_percent", .value = Value{std::uint64_t{37}}});
  edit.updates.push_back(
      {.path = "workflows.predict.saving.compiled_total", .value = Value{std::uint64_t{3}}});
  edit.updates.push_back(
      {.path = "workflows.predict.saving.video_samples", .value = Value{std::uint64_t{17}}});
  // CLEANUP-IGNORE: The existing loading fixture owns deserialization; each distinct settings mutation must be persisted before creating its independent restoration owner.
  static_cast<void>(settings.Update(std::move(edit)));
  LoadedSettingsFixture restored(location);
  const auto saved = restored.settings.snapshot().settings_state.workflows.predict.saving;
  CHECK_FALSE(saved.single_enabled);
  CHECK(saved.compiled_enabled);
  CHECK(saved.compiled_percent == 37U);
  CHECK(saved.compiled_total == 3U);
  CHECK(saved.video_samples == 17U);
  CHECK(saved.video_mode == contracts::PredictionVideoSaving::Full);
}

TEST_CASE("Shared native inference compilation policies survive settings reconstruction",
          "[controller][settings][compilation]") {
  const test::ScopedTempDir root("compilation-settings");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back(
      {.path = "workflows.predict.request.compilation_mode", .value = Value{std::uint64_t{0}}});
  edit.updates.push_back(
      {.path = "workflows.validate.request.compilation_mode", .value = Value{std::uint64_t{0}}});
  // CLEANUP-IGNORE: The existing loading fixture owns deserialization; each distinct settings mutation must be persisted before creating its independent restoration owner.
  static_cast<void>(settings.Update(std::move(edit)));
  LoadedSettingsFixture restored(location);
  const auto state = restored.settings.snapshot().settings_state;
  CHECK(state.workflows.predict.request.compilation_mode == rf::CompilationMode::kNone);
  CHECK(state.workflows.validate.request.compilation_mode == rf::CompilationMode::kNone);
}

TEST_CASE("accepted display confidence survives Settings reconstruction",
          "[controller][systems][settings]") {
  const test::ScopedTempDir root("validation-display-settings");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  CHECK(settings.validation_display_settings().confidence_threshold == 0.4F);
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back(
      {.path = "workflows.validate.display.confidence_threshold", .value = Value{0.437}});
  // CLEANUP-IGNORE: The existing loading fixture owns deserialization; each distinct settings mutation must be persisted before creating its independent restoration owner.
  static_cast<void>(settings.Update(std::move(edit)));
  LoadedSettingsFixture restored(location);
  CHECK(restored.settings.validation_display_settings().confidence_threshold == 0.437F);
}

TEST_CASE("ordinary settings and file dialog expose direct state, Busy, Stop, and reconstruction",
          "[controller][systems][services]") {
  const test::ScopedTempDir root("ordinary-services");
  std::size_t settings_events = 0U;
  SettingsSystem settings{[&settings_events](SettingsSystem::event_type) { ++settings_events; }};
  REQUIRE(settings.Load(install_settings(root.path())).applied());
  CHECK(settings.snapshot().revision == 1U);
  CHECK(settings_events == 1U);
  const auto explore_preferences = settings.explore_settings_candidate().preferences.policy;
  CHECK(explore_preferences.filter.minimum_instances == 0U);
  CHECK(explore_preferences.filter.maximum_instances == 10'000U);
  CHECK(explore_preferences.filter.order == ExploreOrder::Sequential);
  CHECK(explore_preferences.filter.minimum_compiled_index == 0U);
  CHECK(explore_preferences.filter.maximum_compiled_index ==
        std::numeric_limits<std::uint64_t>::max());
  CHECK(explore_preferences.overlay.class_selection.mode == ExploreClassSelectionMode::All);
  FileDialogFixture fixture{settings, root.path()};
  fixture.throw_after_first_event = true;
  const auto entries = services::file_dialog_catalog().entries();
  const auto input = std::ranges::find_if(entries, [](const auto& d) {
    return d.field_path.view() == "workflows.predict.source.compiled_path";
  });
  REQUIRE(input != entries.end());
  const services::FileDialogTarget target{services::SettingsFieldTarget{input->stable_id}};
  const auto missing_root = root / "not-yet-present";
  FileDialogFixture recovered{settings, missing_root};
  const auto unavailable = recovered.Open(target);
  CHECK_FALSE(unavailable.active);
  CHECK_FALSE(unavailable.selection);
  REQUIRE(std::filesystem::create_directory(missing_root));
  const auto retry = recovered.Open(target);
  REQUIRE(retry.page);
  CHECK(retry.page->entries.empty());
  REQUIRE_FALSE(recovered.Cancel(retry).selection->selected());
  const auto first = fixture.Open(target);
  REQUIRE(first.page);
  CHECK(first.valid());
  CHECK(first.generation == 1);
  CHECK_THROWS_AS(fixture.dialog.Open({target}), contracts::BusyError);
  const auto failed = fixture.Act(first, services::FileDialogAction::Navigate, "missing");
  REQUIRE(failed.page);
  CHECK(failed.revision > first.revision);
  CHECK_FALSE(failed.page->error.empty());
  CHECK(failed.page->location == first.page->location);
  CHECK_THROWS_AS(fixture.dialog.Browse(
                      {first.generation, first.revision, services::FileDialogAction::Refresh}),
                  contracts::BusyError);
  const auto refreshed = fixture.Act(failed, services::FileDialogAction::Refresh);
  REQUIRE(refreshed.page);
  CHECK_FALSE(refreshed.page->loading);
  CHECK(refreshed.revision > failed.revision);
  const auto listing = fixture.dialog.Browse(
      {refreshed.generation, refreshed.revision, services::FileDialogAction::Refresh});
  CHECK(listing.page->loading);
  CHECK(listing.revision > refreshed.revision);
  // A caller that has only observed the earlier ready page can still stop this generation.
  const auto stopping = fixture.dialog.Stop({failed.generation});
  CHECK(stopping.cancellation_requested);
  CHECK(stopping.revision > listing.revision);
  const auto cancelled = fixture.Wait(stopping.generation, stopping.revision, true);
  REQUIRE(cancelled.selection);
  CHECK_FALSE(cancelled.selection->selected());
  CHECK(cancelled.valid());
  CHECK(cancelled.revision > stopping.revision);
  const auto admission = fixture.dialog.Open({target});
  CHECK(admission.revision > cancelled.revision);
  const auto second = fixture.Wait(admission.generation, admission.revision);
  REQUIRE(second.page);
  CHECK_FALSE(second.page->loading);
  CHECK(second.revision > admission.revision);
  CHECK(second.revision > refreshed.revision);
  CHECK(second.generation > first.generation);
  CHECK_THROWS_AS(fixture.dialog.Stop({first.generation}), contracts::InvalidIntentError);
  std::ofstream(root / "input.bin") << "data";
  const auto accepted = fixture.Act(second, services::FileDialogAction::Select, "input.bin");
  REQUIRE(accepted.selection);
  CHECK(accepted.selection->valid_for(target));
  CHECK(std::get<services::FileDialogSelected>(accepted.selection->result).path ==
        (root / "input.bin").string());
  CHECK(settings.snapshot().settings_state.workflows.predict.source.compiled_path ==
        (root / "input.bin").string());
  const auto revision = settings.snapshot().revision;
  CHECK_THROWS_AS(fixture.dialog.Browse({second.generation, second.revision,
                                         services::FileDialogAction::Select, "input.bin"}),
                  contracts::BusyError);
  CHECK(settings.snapshot().revision == revision);
}

TEST_CASE("settings serializes competing durable updates", "[controller][systems][settings]") {
  const test::ScopedTempDir root("ordinary-settings-concurrent");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const bool requested = !settings.snapshot().settings_state.ui.dark_mode;
  std::barrier start{3};
  std::atomic_int applied = 0;
  auto update = [&](contracts::SettingsValueUpdate value) {
    start.arrive_and_wait();
    try {
      contracts::SettingsUpdateRequest request;
      request.updates.emplace_back(std::move(value));
      static_cast<void>(settings.Update(std::move(request)));
      ++applied;
    } catch (...) {
    }
  };
  std::jthread first{
    update, contracts::SettingsValueUpdate{.path = "ui.dark_mode", .value = Value{requested}}};
  std::jthread second{update, contracts::SettingsValueUpdate{.path = "ui.annotation_brush_radius",
                                                             .value = Value{std::int64_t{9}}}};
  start.arrive_and_wait();
  first.join();
  second.join();
  CHECK(applied == 2);
  const auto snapshot = settings.snapshot();
  CHECK(snapshot.revision == 3U);
  CHECK(snapshot.settings_state.ui.dark_mode == requested);
  CHECK(snapshot.settings_state.ui.annotation_brush_radius == 9);
}

TEST_CASE("settings rejects empty updates without persisting and accepts relation clears",
          "[controller][systems][settings]") {
  using TrainRecipeSettings = rf::TrainRecipeSettings;
  using TrainRecipeRelation = reflect::catalog_provider_relation<rf::TrainRecipeCatalog>;
  constexpr auto lr = reflect::member_path<&TrainRecipeSettings::lr>;
  const test::ScopedTempDir root("ordinary-settings-empty-update");
  const services::SettingsLocation location{(root / "gui.json").string()};
  std::size_t events = 0U;
  SettingsSystem settings{[&events](SettingsSystem::event_type) { ++events; }};
  REQUIRE(settings.Load(location).applied());
  const auto before = settings.snapshot();
  const auto events_before = events;
  CHECK_THROWS_AS(settings.Update({}), contracts::InvalidIntentError);
  CHECK(settings.snapshot() == before);
  CHECK(events == events_before);
  LoadedSettingsFixture reloaded(location);
  CHECK(reloaded.settings.snapshot() == before);
  contracts::SettingsUpdateRequest pin;
  pin.updates.emplace_back(contracts::SettingsValueUpdate{
    .path = "workflows.train.request.recipe.lr",
    .value = Value{0.002},
  });
  const auto pinned = settings.Update(std::move(pin));
  CHECK(TrainRecipeRelation::template overridden<lr>(
      pinned.settings_state.workflows.train.request.recipe.overrides));
  contracts::SettingsUpdateRequest clear;
  clear.updates.emplace_back(contracts::SettingsValueUpdate{
    .path = "workflows.train.request.recipe.lr",
    .value = Value{std::monostate{}},
  });
  const auto published = events;
  for (const bool null_first : {false, true}) {
    contracts::SettingsUpdateRequest duplicate = clear;
    auto explicit_value = duplicate.updates.front();
    explicit_value.value = Value{0.003};
    duplicate.updates.push_back(explicit_value);
    if (!null_first)
      std::ranges::reverse(duplicate.updates);
    CHECK_THROWS_AS(settings.Update(std::move(duplicate)), contracts::InvalidIntentError);
  }
  for (const auto* path :
       {"workflows.train.request.recipe.lr.", "workflows.predict.request.backend",
        "workflows.train.request.recipe.optimizer"}) {
    auto invalid = clear;
    invalid.updates.front().path = path;
    CHECK_THROWS_AS(settings.Update(std::move(invalid)), contracts::InvalidIntentError);
  }
  CHECK(settings.snapshot() == pinned);
  CHECK(events == published);
  const auto cleared = settings.Update(std::move(clear));
  CHECK(cleared.revision == pinned.revision + 1U);
  CHECK(events == published + 1U);
  CHECK_FALSE(TrainRecipeRelation::template overridden<lr>(
      cleared.settings_state.workflows.train.request.recipe.overrides));
  CHECK(cleared.settings_state.workflows.train.request.recipe.lr ==
        rf::train_recipe(cleared.settings_state.workflows.train.request.recipe.optimizer).lr);
}

TEST_CASE("all recipe field clears resolve the selected catalog and preserve model recipes",
          "[controller][systems][settings]") {
  using Relation = reflect::catalog_provider_relation<rf::TrainRecipeCatalog>;
  for (const auto& row : rf::kTrainRecipeCatalog) {
    const test::ScopedTempDir root("scoped-recipe-clears");
    auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
    auto grow = model_count_update(1);
    auto lanes = settings.Update(grow).settings_state.workflows.train.request.lane_configuration;
    lanes.models.front().recipe.lr = .031;
    Relation::set_override<reflect::member_path<&rf::TrainRecipeSettings::lr>>(
        lanes.models.front().recipe.overrides);
    contracts::SettingsUpdateRequest select;
    select.lane_configuration = lanes;
    select.updates.push_back(
        {"workflows.train.request.recipe.optimizer",
         *Value::text(reflect::enum_name(row.optimizer), reflect::kMaximumNameBytes)});
    const auto selected = settings.Update(std::move(select));
    CHECK(static_cast<const rf::TrainRecipeValues&>(
              selected.settings_state.workflows.train.request.recipe) ==
          static_cast<const rf::TrainRecipeValues&>(row));
    Relation::VisitMembers([&]<class Entry>() {
      constexpr auto relative =
          reflect::reflected_member_path<rf::TrainRecipeSettings, Entry::destination>();
      const std::string path = "workflows.train.request.recipe." + std::string(relative.view());
      const auto field = reflect::access<const rf::TrainRecipeCatalogEntry, Entry::source>(row);
      const auto wire = [&] {
        using Field = std::remove_cvref_t<decltype(field)>;
        if constexpr (std::is_enum_v<Field>)
          return *Value::text(reflect::enum_name(field), reflect::kMaximumNameBytes);
        else if constexpr (std::same_as<Field, int>)
          return Value{static_cast<std::int64_t>(field)};
        else
          return Value{field};
      }();
      contracts::SettingsUpdateRequest pin;
      pin.updates.push_back({path, wire});
      const auto pinned = settings.Update(std::move(pin));
      CHECK(Relation::overridden<Entry::destination>(
          pinned.settings_state.workflows.train.request.recipe.overrides));
      contracts::SettingsUpdateRequest clear;
      clear.updates.push_back({path, Value{std::monostate{}}});
      const auto cleared = settings.Update(std::move(clear));
      CHECK(cleared.revision == pinned.revision + 1U);
      CHECK_FALSE(Relation::overridden<Entry::destination>(
          cleared.settings_state.workflows.train.request.recipe.overrides));
      CHECK(static_cast<const rf::TrainRecipeValues&>(
                cleared.settings_state.workflows.train.request.recipe) ==
            static_cast<const rf::TrainRecipeValues&>(row));
      CHECK(cleared.settings_state.workflows.train.request.lane_configuration == lanes);
    });
    LoadedSettingsFixture restored(location);
    CHECK(restored.settings.snapshot().settings_state == settings.snapshot().settings_state);
  }
}

void persist_catalog_identity(SettingsSystem& settings, ExploreClassCatalogIdentity identity) {
  const auto candidate = settings.explore_settings_candidate();
  static_cast<void>(settings.Update(candidate, {.preferences = candidate.preferences.policy,
                                                .class_catalog_identity = identity}));
}

TEST_CASE("Explore catalog identity changes only through successful catalog persistence",
          "[controller][systems][settings][explore]") {
  const test::ScopedTempDir root("ordinary-settings-explore-catalog");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const auto before = settings.snapshot();
  contracts::SettingsUpdateRequest request;
  request.updates.emplace_back(contracts::SettingsValueUpdate{
    .path = "workflows.explore.class_catalog_identity",
    .value = Value{std::uint64_t{0x1234U}},
  });
  CHECK_THROWS_AS(settings.Update(std::move(request)), contracts::InvalidIntentError);
  CHECK(settings.snapshot() == before);
  constexpr ExploreClassCatalogIdentity identity = 0x9123'4567'89ab'cdefULL;
  persist_catalog_identity(settings, identity);
  CHECK(settings.snapshot().settings_state.workflows.explore.class_catalog_identity == identity);
  LoadedSettingsFixture reloaded(location);
  CHECK(reloaded.settings.snapshot().settings_state.workflows.explore.class_catalog_identity ==
        identity);
}

TEST_CASE("successful Explore catalog persistence includes a pending Settings recovery",
          "[controller][systems][settings][explore]") {
  const test::ScopedTempDir root("ordinary-settings-explore-catalog-pending");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const bool pending_dark_mode = queue_failed_dark_mode_update(settings, root.path());
  REQUIRE(std::filesystem::remove(root / "settings.json"));
  constexpr ExploreClassCatalogIdentity identity = 0x1234'5678U;
  persist_catalog_identity(settings, identity);
  const auto committed = settings.snapshot();
  CHECK(committed.settings_state.ui.dark_mode == pending_dark_mode);
  CHECK(committed.settings_state.workflows.explore.class_catalog_identity == identity);
  LoadedSettingsFixture reloaded(location);
  CHECK(reloaded.settings.snapshot() == committed);
}

TEST_CASE("failed Explore catalog persistence preserves the exact pending Settings recovery",
          "[controller][systems][settings][explore]") {
  const test::ScopedTempDir root("ordinary-settings-explore-catalog-retry");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const bool pending_dark_mode = queue_failed_dark_mode_update(settings, root.path());
  constexpr ExploreClassCatalogIdentity rejected_identity = 0x8765'4321U;
  const auto candidate = settings.explore_settings_candidate();
  CHECK_THROWS_AS(settings.Update(candidate, {.preferences = candidate.preferences.policy,
                                              .class_catalog_identity = rejected_identity}),
                  contracts::FailedError);
  REQUIRE(std::filesystem::remove(root / "settings.json"));
  REQUIRE(settings.Retry().applied());
  const auto recovered = settings.snapshot();
  CHECK(recovered.settings_state.ui.dark_mode == pending_dark_mode);
  CHECK(recovered.settings_state.workflows.explore.class_catalog_identity == 0U);
  LoadedSettingsFixture reloaded(location);
  CHECK(reloaded.settings.snapshot() == recovered);
}

TEST_CASE("settings retry cannot overwrite a newer committed update",
          "[controller][systems][settings]") {
  const test::ScopedTempDir root("ordinary-settings-retry");
  std::atomic_bool block_changed = false;
  std::promise<void> update_committed;
  std::promise<void> release_update;
  auto release = release_update.get_future().share();
  SettingsSystem settings{[&](SettingsSystem::event_type event) {
    if (block_changed && std::holds_alternative<SettingsChanged>(event)) {
      update_committed.set_value();
      release.wait();
    }
  }};
  REQUIRE(settings.Load(install_settings(root.path())).applied());
  const bool pending_dark_mode = queue_failed_dark_mode_update(settings, root.path());
  REQUIRE(std::filesystem::remove(root / "settings.json"));
  block_changed = true;
  std::jthread update{[&] {
    contracts::SettingsUpdateRequest request;
    request.updates.emplace_back(contracts::SettingsValueUpdate{
      .path = "ui.annotation_brush_radius", .value = Value{std::int64_t{9}}});
    static_cast<void>(settings.Update(std::move(request)));
  }};
  update_committed.get_future().wait();
  std::promise<void> retry_started;
  std::jthread retry{[&] {
    retry_started.set_value();
    static_cast<void>(settings.Retry());
  }};
  retry_started.get_future().wait();
  release_update.set_value();
  update.join();
  retry.join();
  const auto snapshot = settings.snapshot();
  CHECK(snapshot.revision == 2U);
  CHECK(snapshot.settings_state.ui.dark_mode != pending_dark_mode);
  CHECK(snapshot.settings_state.ui.annotation_brush_radius == 9);
}

TEST_CASE("Native model count resolves accompanying global recipe before atomic growth",
          "[controller][settings][training]") {
  const test::ScopedTempDir root("native-model-count");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  auto grow = model_count_update(2);
  grow.updates.push_back({"workflows.train.request.recipe.optimizer",
                          *Value::text("SGD", reflect::kMaximumNameBytes)});
  grow.updates.push_back({"workflows.train.request.recipe.lr", Value{.025}});
  const auto initial = settings.snapshot();
  grow.updates.push_back({"workflows.train.request.lanes", Value{std::int64_t{3}}});
  CHECK_THROWS_MATCHES(settings.Update(grow), contracts::InvalidIntentError,
                       Catch::Matchers::Message("training model count and lane edits conflict"));
  CHECK(settings.snapshot() == initial);
  grow.updates.pop_back();
  const auto grown = settings.Update(grow);
  CHECK(grown.revision == initial.revision + 1);
  const auto& training = grown.settings_state.workflows.train.request;
  REQUIRE(training.lane_configuration.models.size() == 2);
  for (const auto& model : training.lane_configuration.models) {
    CHECK(model.recipe == training.recipe);
    CHECK(model.seed == rf::training_stochastic_key(training.seed, model.model_id, 0, 0));
  }
  grow.training_model_count = 3;
  grow.updates.back().value = Value{.05};
  const auto appended = settings.Update(grow);
  CHECK(appended.settings_state.workflows.train.request.lane_configuration.models.front() ==
        training.lane_configuration.models.front());
  CHECK(
      appended.settings_state.workflows.train.request.lane_configuration.models.back().recipe.lr ==
      .05);
  contracts::SettingsUpdateRequest mode;
  mode.lane_configuration = appended.settings_state.workflows.train.request.lane_configuration;
  mode.lane_configuration->mode = rf::TrainLaneMode::PeriodicAveraging;
  const auto changed = settings.Update(mode);
  CHECK(changed.settings_state.workflows.train.request.lane_configuration.models ==
        appended.settings_state.workflows.train.request.lane_configuration.models);
  for (const auto count : {0U, 17U}) {
    auto invalid = model_count_update(count);
    CHECK_THROWS(settings.Update(invalid));
    CHECK(settings.snapshot().revision == changed.revision);
  }
}

TEST_CASE(
    "Admitted training rejects queued execution changes but preserves independent settings "
    "progress",
    "[controller][settings][training]") {
  const test::ScopedTempDir root("locked-model-count");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const auto initial = settings.snapshot();
  settings.LockTrainingConfiguration(initial.revision);
  auto grow = model_count_update(2);
  CHECK_THROWS_AS(settings.Update(grow), contracts::BusyError);
  for (const auto& update : std::array{
         contracts::SettingsValueUpdate{"workflows.train.compiled_dataset_dir",
                                        *Value::text("/next/dataset", reflect::kMaximumPathBytes)},
         contracts::SettingsValueUpdate{"workflows.train.model_source", Value{std::int64_t{0}}},
         contracts::SettingsValueUpdate{"workflows.train.request.from_scratch", Value{true}},
         contracts::SettingsValueUpdate{"workflows.train.request.automatic_batches", Value{true}},
         contracts::SettingsValueUpdate{"workflows.train.request.execution_lanes",
                                        Value{std::int64_t{1}}}}) {
    contracts::SettingsUpdateRequest locked;
    locked.updates.push_back(update);
    CHECK_THROWS_AS(settings.Update(locked), contracts::BusyError);
    CHECK(settings.snapshot().revision == initial.revision);
    CHECK(settings.snapshot().settings_state.workflows.train.request ==
          initial.settings_state.workflows.train.request);
  }
  CHECK_THROWS_AS(settings.Load(location, mmltk::backend::data::SourceTransfer::H2d),
                  contracts::BusyError);
  contracts::SettingsUpdateRequest independent;
  independent.updates.push_back({"ui.dark_mode", Value{!initial.settings_state.ui.dark_mode}});
  independent.updates.push_back({"workflows.train.output.automatic", Value{false}});
  const auto changed = settings.Update(independent);
  CHECK(changed.revision == initial.revision + 1);
  CHECK(changed.settings_state.ui.dark_mode != initial.settings_state.ui.dark_mode);
  CHECK_FALSE(changed.settings_state.workflows.train.output.automatic);
  CHECK(changed.settings_state.workflows.train.request ==
        initial.settings_state.workflows.train.request);
  CHECK_THROWS_AS(settings.Reset({}), contracts::BusyError);
  settings.UnlockTrainingConfiguration();
  CHECK_NOTHROW(settings.Update(grow));
  CHECK_THROWS_AS(settings.LockTrainingConfiguration(initial.revision), contracts::BusyError);
}
}  // namespace
}  // namespace mmltk::controller

namespace mmltk::controller {
namespace {
TEST_CASE("export formats persist independently without changing weights selection",
          "[controller][systems][settings][export]") {
  test::ScopedTempDir root{"export-format-settings"};
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  const auto before = contracts::model_settings_projection(settings.snapshot().settings_state,
                                                           contracts::FeatureId::Export);
  REQUIRE(before);
  for (const bool onnx : {false, true}) {
    for (const bool engine : {false, true}) {
      contracts::SettingsUpdateRequest edit;
      edit.updates = {{.path = "workflows.export_state.export_onnx", .value = Value{onnx}},
                      {.path = "workflows.export_state.build_tensorrt", .value = Value{engine}}};
      static_cast<void>(settings.Update(std::move(edit)));
      LoadedSettingsFixture restored(location);
      const auto state = restored.settings.snapshot().settings_state;
      CHECK(state.workflows.export_state.export_onnx == onnx);
      CHECK(state.workflows.export_state.build_tensorrt == engine);
      CHECK(contracts::model_settings_projection(state, contracts::FeatureId::Export) == before);
      CHECK_FALSE(std::filesystem::exists(root / "export"));
    }
  }
}

TEST_CASE(
    "Typed lane replacement and scalar edits publish one checked revision and persist stable "
    "recipes",
    "[controller][settings][training]") {
  const test::ScopedTempDir root("typed-training-lanes");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  auto grow = model_count_update(2);
  const auto initial = settings.Update(grow);
  auto lanes = initial.settings_state.workflows.train.request.lane_configuration;
  lanes.mode = rf::TrainLaneMode::Independent;
  lanes.models[1].recipe.optimizer = rf::TrainOptimizerKind::SGD;
  contracts::SettingsUpdateRequest request;
  request.lane_configuration = lanes;
  request.updates.push_back({"workflows.train.request.lanes", Value{int64_t{2}}});
  request.updates.push_back({"workflows.train.request.batch_size", Value{uint64_t{3}}});
  request.updates.push_back({"workflows.train.request.grad_accum_steps", Value{int64_t{4}}});
  request.updates.push_back({"workflows.train.request.validation_lanes", Value{int64_t{5}}});
  request.updates.push_back({"workflows.train.request.val_batch_size", Value{uint64_t{2}}});
  const auto saved = settings.Update(request);
  CHECK(saved.revision == initial.revision + 1);
  CHECK(saved.train_execution.settings_revision == saved.revision);
  CHECK(saved.train_execution.logical_models == 2);
  CHECK(saved.train_execution.microbatches_per_attempt == 4);
  CHECK(saved.train_execution.effective_batch_per_model == 12);
  CHECK(saved.train_execution.aggregate_round_images == 24);
  CHECK(saved.training_validation_execution.effective_batch_per_model == 10);
  CHECK(saved.training_validation_execution.settings_revision == saved.revision);
  CHECK(saved.prediction_execution.settings_revision == saved.revision);
  CHECK(saved.validation_execution.settings_revision == saved.revision);
  CHECK(saved.settings_state.workflows.train.request.lane_configuration.models[1].recipe.lr == .01);
  CHECK(saved.settings_state.workflows.train.request.recipe.optimizer ==
        rf::TrainOptimizerKind::AdamW);
  CHECK(rf::effective_final_policy(lanes) == rf::TrainFinalPolicy::ValidationGreedy);
  LoadedSettingsFixture restored(location);
  CHECK(restored.settings.snapshot().settings_state == saved.settings_state);
  for (int fault = 0; fault < 6; ++fault) {
    auto invalid = request;
    switch (fault) {
      case 0:
        invalid.lane_configuration->models.pop_back();
        break;
      case 1:
        invalid.lane_configuration->models[1].model_id =
            invalid.lane_configuration->models[0].model_id;
        break;
      case 2:
        invalid.lane_configuration->models[0].coefficient = std::numeric_limits<double>::infinity();
        break;
      case 3:
        invalid.lane_configuration->next_model_id = 1;
        break;
      case 4:
        invalid.lane_configuration->final_policy = rf::TrainFinalPolicy::Explicit;
        for (auto& model : invalid.lane_configuration->models)
          model.coefficient = 0;
        break;
      case 5:
        invalid.updates.push_back(
            {"workflows.train.request.lane_configuration.models.0.recipe.lr", Value{.1}});
        break;
    }
    CHECK_THROWS(settings.Update(std::move(invalid)));
    CHECK(settings.snapshot().settings_state == saved.settings_state);
    CHECK(settings.snapshot().revision == saved.revision);
  }
  lanes = saved.settings_state.workflows.train.request.lane_configuration;
  const auto retired = lanes.models[1];
  auto shrink = model_count_update(1);
  const auto shrunk = settings.Update(shrink);
  lanes = shrunk.settings_state.workflows.train.request.lane_configuration;
  lanes.models.push_back(retired);
  contracts::SettingsUpdateRequest reuse;
  reuse.lane_configuration = lanes;
  CHECK_THROWS(settings.Update(reuse));
  shrink.training_model_count = 2;
  const auto regrown = settings.Update(shrink);
  CHECK(regrown.settings_state.workflows.train.request.lane_configuration.models.back().model_id >
        retired.model_id);
  CHECK(regrown.settings_state.workflows.train.request.lane_configuration.models.front() ==
        saved.settings_state.workflows.train.request.lane_configuration.models.front());
}
}  // namespace
}  // namespace mmltk::controller
