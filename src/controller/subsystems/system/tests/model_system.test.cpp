#include "application_data_test_support.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include "test_support/process/linux_process_test_utils.hpp"
#include "common/io/poll.h"
#include "common/io/path_publication.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "pch_std.h"
#include "pch_linux.h"
#include "test_support/filesystem_test_utils.hpp"
#include "controller/subsystems/system/model_system.h"
#include "controller/subsystems/system/compute_intent_materializer.h"
#include "controller/contracts/workflow/view_state.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/services/settings/settings_system.h"
#include "controller/services/tests/support/settings_test_fixture.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/core/tests/class_artifact_fixture.h"
#include "frameworks/serialization/serialization.h"
#include <catch2/catch_test_macros.hpp>
#include "test_support/async/async_test_assertions.hpp"
#include <catch2/matchers/catch_matchers.hpp>
using namespace mmltk::controller::test_support;

namespace mmltk::controller {
namespace {
namespace test = mmltk::testsupport;
namespace rf = mmltk::backend::models::rfdetr;
namespace io = mmltk::common::io;
using Materializer = subsystems::system::ComputeIntentMaterializer;
using std::chrono_literals::operator""s;

[[nodiscard]] contracts::ModelSelection export_model_selection(
    const contracts::GuiSettingsState& settings, const contracts::ModelArtifactInputKind input,
    std::string artifact) {
  auto projection = contracts::model_settings_projection(settings, contracts::FeatureId::Export);
  REQUIRE(projection);
  projection->key.source = contracts::ModelSelectionSource::Custom;
  projection->key.input = input;
  return {.key = std::move(projection->key), .artifact = std::move(artifact)};
}

[[nodiscard]] contracts::ModelSelection selected_model(const contracts::GuiSettingsState& settings,
                                                       const contracts::FeatureId workflow) {
  const auto input =
      subsystems::system::ComputeIntentMaterializer::ModelInputFor(settings, workflow);
  REQUIRE(input);
  return {
    .key = input->key, .inspection_device = input->inspection_device, .artifact = input->artifact};
}

TEST_CASE(
    "Engine artifacts share one immutable destination across callers and repair damaged bundles",
    "[controller][model][artifacts]") {
  using Kind = rf::InferenceArtifactKind;
  const test::ScopedTempDir root("shared-engine-artifacts");
  services::ArtifactStore live(root / "weights"), exporter(root / "weights");
  std::atomic_uint builds{};
  const auto build = [&](const std::filesystem::path& path) {
    ++builds;
    test::write_text_file(path, "model bytes");
    test::write_text_file(rf::class_companion_path(path), "class layout");
  };
  test::TestGate conversion{"same-key conversion"};
  auto first = test::launch_async([&] {
    return live.prepared_engine("weights/config", Kind::Onnx, {}, [&](const auto& path) {
      build(path);
      conversion.ArriveAndWait();
    });
  });
  const test::AwaitedTestGate pending(conversion, 2s);
  // A waiting consumer can cancel while both the converter and an unrelated key still run.
  std::stop_source waiter;
  std::promise<void> started;
  auto waiting = test::launch_async([&] {
    started.set_value();
    return exporter.prepared_engine("weights/config", Kind::Onnx, waiter.get_token(), build);
  });
  const auto release = release_on_exit(conversion);
  test::await_test_promise(started, "second cache claimant");
  const auto other = exporter.prepared_engine("other-weights/config", Kind::Onnx, {}, build);
  MMLTK_EXPECT_PENDING(CHECK, waiting);
  waiter.request_stop();
  MMLTK_EXPECT_FUTURE_FAILURE(CHECK_THROWS_WITH, waiting, "cancelled cache claimant", 2s,
                              "Artifact preparation cancelled");
  conversion.Release();
  const auto second = exporter.prepared_engine("weights/config", Kind::Onnx, {}, build);
  const auto created = first.get();
  REQUIRE(created.path == second.path);
  CHECK(created.file.snapshot == second.file.snapshot);
  CHECK(created.file.sha256 == io::sha256_file(second.path));
  REQUIRE(second.companion);
  CHECK(second.companion->bytes == "class layout");
  CHECK(second.companion->file.sha256 == io::sha256_file(rf::class_companion_path(second.path)));
  CHECK(other.path != second.path);
  CHECK(live.prepared_engine("weights/config", Kind::TensorRt, {}, build).path != second.path);
  CHECK(builds == 3);
  const auto manifest = second.path.parent_path() / "integrity";
  auto first_line = test::read_text_file(manifest);
  REQUIRE(first_line.ends_with('\n'));
  first_line.pop_back();
  for (const auto& suffix : {std::string{}, std::string{"\nignored legacy trailing record\n"}}) {
    test::write_text_file(manifest, first_line + suffix);
    CHECK(live.prepared_engine("weights/config", Kind::Onnx, {}, build).file.snapshot ==
          second.file.snapshot);
    CHECK(builds == 3);
  }
  for (const auto& damaged : {second.path, rf::class_companion_path(second.path)}) {
    const auto previous = builds.load();
    test::write_text_file(damaged, "truncated");
    const auto repaired = live.prepared_engine("weights/config", Kind::Onnx, {}, build);
    CHECK(repaired.path == second.path);
    CHECK(repaired.file.snapshot == io::FileSnapshot::Read(second.path));
    CHECK(builds == previous + 1);
  }
  std::stop_source cancelled;
  CHECK_THROWS(
      live.prepared_engine("cancel", Kind::TensorRt, cancelled.get_token(), [&](const auto& path) {
        build(path);
        cancelled.request_stop();
      }));
  const auto before_retry = builds.load();
  CHECK(std::filesystem::is_regular_file(
      exporter.prepared_engine("cancel", Kind::TensorRt, {}, build).path));
  CHECK(builds == before_retry + 1);
}

void engine_race_signal(int socket) {
  const char signal = '!';
  if (::send(socket, &signal, 1, MSG_NOSIGNAL) != 1)
    throw std::runtime_error("engine producer signal failed");
}

void await_engine_race_signal(int socket) {
  pollfd event{socket, POLLIN, 0};
  char signal{};
  if (io::poll_descriptors({&event, 1}, 15000) != 1 || ::recv(socket, &signal, 1, 0) != 1 ||
      signal != '!')
    throw std::runtime_error("engine producer rendezvous failed");
}

TEST_CASE("Independent engine producers retain the same winner after cold publication and repair",
          "[controller][model][engine_process_race]") {
  const auto produce = [](const std::filesystem::path& root, std::string_view name,
                          std::string_view key = "process-race", std::stop_token stop = {}) {
    return services::ArtifactStore(root / "weights")
        .prepared_engine(key, rf::InferenceArtifactKind::Onnx, stop, [&](const auto& staged) {
          test::write_text_file(staged, name);
          const rf::ModelClassDescriptor descriptor{
            1, io::sha256_hex(io::sha256_file(staged)),
            rf::native_training_class_layout(
                backend::data::catalog::ClassCatalog({std::string(name)}))};
          rf::test_support::write_class_descriptor_fixture(rf::class_companion_path(staged),
                                                           descriptor);
        });
  };
  const auto check_winner = [](const services::PreparedEngine& held) {
    REQUIRE(held.companion);
    CHECK(held.file.snapshot == io::FileSnapshot::Read(held.path));
    CHECK(held.file.sha256 == io::sha256_file(held.path));
    CHECK(held.companion->file.snapshot ==
          io::FileSnapshot::Read(rf::class_companion_path(held.path)));
    CHECK(held.companion->file.sha256 == io::sha256_file(rf::class_companion_path(held.path)));
    rf::ClassArtifactAdmission admitted(held.file, held.path, held.companion, {});
    REQUIRE(admitted.companion_descriptor());
    CHECK(admitted.companion_digest() == held.companion->file.sha256);
    CHECK(admitted.companion_descriptor()->artifact_sha256 == io::sha256_hex(held.file.sha256));
  };
  if (const char* root = std::getenv("MMLTK_TEST_ENGINE_PRODUCER_ROOT")) {
    const int socket = std::stoi(std::getenv("MMLTK_TEST_ENGINE_PRODUCER_SOCKET"));
    if (const char* action = std::getenv("MMLTK_TEST_ENGINE_LOCK_OWNER")) {
      const std::string_view operation = action;
      const auto original = produce(root, "old");
      const auto directory = original.path.parent_path();
      auto commit = test::probe_file_lock(directory.string() + ".lock");
      REQUIRE(commit.available);
      std::filesystem::path provisional;
      if (operation.starts_with("rollback")) {
        const bool damaged_manifest = operation == "rollback-manifest";
        provisional =
            produce(root, damaged_manifest ? "old" : "provisional", "other-key").path.parent_path();
        if (damaged_manifest)
          test::write_text_file(directory / "integrity", "damaged integrity record\n");
        REQUIRE(io::commit_staged_path_atomically(provisional, directory, true));
      } else if (operation == "cancel") {
        test::write_text_file(original.path, "damage");
      }
      engine_race_signal(socket);
      await_engine_race_signal(socket);
      if (operation.starts_with("rollback"))
        REQUIRE(io::commit_staged_path_atomically(provisional, directory, true));
      return;
    }
    const auto held = produce(root, "child");
    // Both preparations have returned before either caller checks its retained evidence.
    engine_race_signal(socket);
    await_engine_race_signal(socket);
    check_winner(held);
    return;
  }
  const test::ScopedTempDir root("engine-process-race");
  const auto old = produce(root.path(), "old");
  const auto directory = old.path.parent_path();
  std::optional<std::string_view> owner_action;
  SECTION("cold cache") {
    std::filesystem::remove_all(directory);
  }
  SECTION("damaged generation") {
    test::write_text_file(old.path, "damage");
  }
  SECTION("a verified reader waits for the publisher to roll back") {
    owner_action = "rollback";
  }
  SECTION("rollback restores a damaged manifest with identical payload digests") {
    owner_action = "rollback-manifest";
  }
  SECTION("a cancelled repair leaves the external owner engaged") {
    owner_action = "cancel";
  }
  SECTION("an exited lock owner releases waiting readers") {
    owner_action = "exit";
  }
  const auto lock_path = directory.string() + ".lock";
  std::optional<test::FileLockProbe> commit;
  if (!owner_action) {
    commit.emplace(test::probe_file_lock(lock_path));
    REQUIRE(commit->available);
  }
  std::optional<test::FileOpenWatch> watch;
  if (!owner_action)
    watch.emplace(lock_path);
  const test::ScopedEnvironmentVariable child_action("MMLTK_TEST_ENGINE_LOCK_OWNER", owner_action);
  std::array<int, 2> sockets{};
  REQUIRE(::socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets.data()) == 0);
  io::ScopedFd parent_socket{sockets[0]}, child_socket{sockets[1]};
  const test::ScopedEnvironmentVariable child_root("MMLTK_TEST_ENGINE_PRODUCER_ROOT",
                                                   root.path().string());
  const test::ScopedEnvironmentVariable child_fd("MMLTK_TEST_ENGINE_PRODUCER_SOCKET",
                                                 std::to_string(child_socket.get()));
  const auto pid = ::fork();
  if (pid == 0) {
    ::close(parent_socket.get());
    ::execl("/proc/self/exe", "engine-producer", "[engine_process_race]",
            static_cast<char*>(nullptr));
    ::_exit(127);
  }
  REQUIRE(pid > 0);
  test::ScopedTestChild child(pid);
  child_socket.reset();
  if (owner_action) {
    await_engine_race_signal(parent_socket.get());
    watch.emplace(lock_path);
  }
  // Watch producer attempts separately so inotify cannot coalesce them.
  if (!owner_action)
    watch->Await(15000);
  std::stop_source stop;
  auto local = test::launch_async([&] {
    return produce(root.path(), owner_action == "rollback-manifest" ? "old" : "parent",
                   "process-race", stop.get_token());
  });
  const test::ScopedTestCleanup settle([&] {
    stop.request_stop();
    commit.reset();
  });
  watch->Await(15000);
  if (owner_action == "cancel") {
    stop.request_stop();
    MMLTK_EXPECT_FUTURE_FAILURE(REQUIRE_THROWS_AS, local, "cancelled external lock contender", 2s,
                                services::ArtifactPreparationCancelled);
    CHECK(test::read_text_file(old.path) == "damage");
    engine_race_signal(parent_socket.get());
  } else {
    if (owner_action == "exit") {
      REQUIRE(::kill(pid, SIGKILL) == 0);
    } else if (owner_action) {
      engine_race_signal(parent_socket.get());
    } else {
      commit.reset();
    }
    const auto held = test::await_test_future(local, "settled cache winner", 15s);
    if (owner_action) {
      if (owner_action == "rollback-manifest")
        CHECK(held.file.snapshot != old.file.snapshot);
      else
        CHECK(held.file.snapshot == old.file.snapshot);
      CHECK(held.file.sha256 == old.file.sha256);
      REQUIRE(held.companion);
      REQUIRE(old.companion);
      if (owner_action == "rollback-manifest")
        CHECK(held.companion->file.snapshot != old.companion->file.snapshot);
      else
        CHECK(held.companion->file.snapshot == old.companion->file.snapshot);
      CHECK(held.companion->file.sha256 == old.companion->file.sha256);
      CHECK(test::read_text_file(held.path.parent_path() / "integrity") ==
            io::sha256_hex(held.file.sha256) + "/" + io::sha256_hex(held.companion->file.sha256) +
                "\n");
    } else {
      await_engine_race_signal(parent_socket.get());
      engine_race_signal(parent_socket.get());
    }
    check_winner(held);
  }
  const auto status = child.Wait();
  if (owner_action == "exit") {
    REQUIRE(WIFSIGNALED(status));
    CHECK(WTERMSIG(status) == SIGKILL);
  } else {
    REQUIRE(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
  }
  for (const auto& entry : std::filesystem::directory_iterator(directory.parent_path()))
    CHECK(entry.path().filename().string().find(".prepare-") == std::string::npos);
}

TEST_CASE("scratch preparation admits only the matching encoder and provisional catalog facts",
          "[controller][model][encoder_pretraining]") {
  class Assets final : public services::ArtifactWeightOperations {
  public:
    mutable std::size_t detectors = 0, encoders = 0;
    mutable rf::BackboneKind selected{};

    std::optional<services::ArtifactWeightAsset> find(std::string_view) const override {
      ++detectors;
      throw std::runtime_error("detector acquisition is forbidden");
    }

    std::optional<services::ArtifactWeightAsset> find(rf::BackboneKind kind) const override {
      ++encoders;
      selected = kind;
      return services::ArtifactWeightAsset{
        .filename = "model.safetensors",
        .url = "https://fixture.invalid/encoder",
        .digest_kind = services::ArtifactWeightDigest::Sha256,
        .digest = "ca978112ca1bbdcafac231b39a23dc4da786eff8147c4e72b9807785afee48bb",
        .file_bytes = 1,
        .cache_identity = "fixture",
        .encoder = kind};
    }

    void download(std::string_view, const std::filesystem::path& path,
                  const services::ArtifactCancellationToken&,
                  services::ArtifactWeightProgressObserver) const override {
      std::ofstream(path).put('a');
    }
  } assets;

  const test::ScopedTempDir root("scratch-model-selection");
  ArtifactModelRuntime runtime(services::ArtifactStore(root.path(), assets));
  for (const auto& preset : rf::kPresetCatalog) {
    contracts::ModelSelectionKey key{.workflow = contracts::FeatureId::Train,
                                     .source = contracts::ModelSelectionSource::Canonical,
                                     .input = contracts::ModelArtifactInputKind::Weights,
                                     .preset = std::string(preset.preset_name),
                                     .resolution = preset.resolution,
                                     .from_scratch = true};
    const auto admitted = runtime.Acquire(key, {}, 0, {}, [](const auto&) {}).selection;
    CHECK(admitted.task == preset.task);
    REQUIRE(admitted.training_config);
    CHECK(admitted.training_config->num_classes == 0);
    CHECK(admitted.training_config->keypoints_per_class.empty());
    CHECK(admitted.training_capabilities == preset.training_capabilities);
    CHECK(admitted.class_layout.output_count == 0);
    CHECK(admitted.encoder_pretraining ==
          rf::encoder_pretraining_provenance(
              *rf::find_encoder_pretraining_asset(preset.backbone.kind)));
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
  contracts::ModelSelectionKey unknown{.input = contracts::ModelArtifactInputKind::Weights,
                                       .preset = "missing",
                                       .resolution = 64,
                                       .from_scratch = true};
  CHECK_THROWS_WITH(runtime.Acquire(unknown, {}, 0, {}, [](const auto&) {}),
                    "unknown RF-DETR preset");
}

TEST_CASE("fresh scratch materialization keeps encoder and detector identities disjoint",
          "[controller][model][encoder_pretraining]") {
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
  for (const auto workflow : {contracts::FeatureId::Validate, contracts::FeatureId::Predict,
                              contracts::FeatureId::Export}) {
    const auto projection = contracts::model_settings_projection(settings, workflow);
    REQUIRE(projection);
    CHECK_FALSE(projection->key.from_scratch);
  }
  contracts::ModelSelection prepared{.key = key->key, .artifact = "/tmp/base.safetensors"};
  const contracts::ArtifactInspection data{
    .compatible = true, .splits = {split("/tmp/train.bin"), split("/tmp/val.bin")}, .detail = {}};
  const auto request = Materializer::LocalTrain(settings, data, prepared);
  REQUIRE(request);
  CHECK(request->from_scratch);
  CHECK(request->weights_path.empty());
  CHECK(request->encoder_weights_path == prepared.artifact);
  CHECK(request->resume_path.empty());
  for (auto* conflict : {&train.request.weights_path, &train.request.resume_path,
                         &train.request.class_layout_path}) {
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

TEST_CASE("Prepared model facts publish complete admitted custom names and task configuration",
          "[controller][model][boundary]") {
  rf::test_support::with_configuration_envelope([&](const rf::NativeRfDetrConfig& config) {
    contracts::ModelUiState state;
    state.selection.key.source = contracts::ModelSelectionSource::Custom;
    state.selection.key.input = contracts::ModelArtifactInputKind::Weights;
    state.selection.training_config = config;
    state.selection.task = config.task;
    state.selection.training_capabilities =
        rf::model_training_capabilities(config.task, config.dec_layers);
    state.selection.artifact.assign(contracts::kModelArtifactCapacity, 'a');
    state.progress.activity.assign(contracts::kModelDetailCapacity, 'p');
    state.terminal.detail.assign(contracts::kModelDetailCapacity, 'd');
    state.terminal.outcome = contracts::ModelSelectionOutcome::Accepted;
    namespace serial = mmltk::frameworks::serialization;
    std::vector<std::byte> bytes;
    const serial::wire::Limits limits{.max_bytes = contracts::kModelUiStateByteBudget,
                                      .max_items = contracts::kModelUiStateByteBudget};
    REQUIRE(serial::encode(state, bytes, limits));
    REQUIRE(bytes.size() > 65536);
    const auto decoded = serial::decode<contracts::ModelUiState>({.first = bytes}, limits);
    REQUIRE(decoded);
    CHECK(*decoded == state);
    CHECK(decoded->selection.training_config->preset_name == config.preset_name);
  });
}

TEST_CASE("Keypoint task admission uses catalog presence and native supervision capabilities",
          "[controller][model][keypoints]") {
  auto settings = contracts::default_gui_settings_state();
  auto& train = settings.workflows.train;
  train.model_source = contracts::ModelSelectionSource::Custom;
  train.model_input = contracts::ModelArtifactInputKind::Weights;
  train.request.weights_path = "/tmp/pose.pt";
  train.request.train_compiled_path = "/tmp/train.bin";
  train.request.val_compiled_path = "/tmp/val.bin";
  train.request.test_compiled_path.clear();
  auto model = selected_model(settings, contracts::FeatureId::Train);
  model.training_config = rf::native_config_from_preset(
      *rf::find_model_preset_by_weight_filename("rf-detr-keypoint-preview-xlarge.pth"));
  model.task = model.training_config->task;
  contracts::ArtifactInspection inspection{
    .compatible = true, .splits = {split("/tmp/train.bin"), split("/tmp/val.bin")}, .detail = {}};
  CHECK_FALSE(Materializer::LocalTrain(settings, inspection, model));
  for (auto& fact : inspection.splits)
    fact.has_keypoints = true;
  CHECK(Materializer::LocalTrain(settings, inspection, model));
  train.request.training_supervision.assignment = rf::TrainAssignmentKind::MatchFree;
  CHECK_FALSE(Materializer::LocalTrain(settings, inspection, model));
  train.request.training_supervision.assignment = rf::TrainAssignmentKind::Hungarian;
  train.request.training_supervision.denoising.enabled = true;
  CHECK_FALSE(Materializer::LocalTrain(settings, inspection, model));
  train.request.training_supervision.denoising.enabled = false;
  model.task = rf::ModelTask::Detection;
  model.training_config = rf::native_config_from_preset(rf::model_presets().front());
  CHECK(Materializer::LocalTrain(settings, inspection, model));
}

TEST_CASE("export materialization uses one weights identity across all format selections",
          "[controller][systems][compute][export]") {
  auto settings = contracts::default_gui_settings_state();
  auto& state = settings.workflows.export_state;
  CHECK(state.export_onnx);
  CHECK(state.build_tensorrt);
  state.weights_path = "/tmp/source.pt";
  state.model_source = contracts::ModelSelectionSource::Custom;
  state.model_input = contracts::ModelArtifactInputKind::Weights;
  const auto model = export_model_selection(settings, contracts::ModelArtifactInputKind::Weights,
                                            state.weights_path);
  for (const bool onnx : {false, true}) {
    for (const bool engine : {false, true}) {
      state.export_onnx = onnx;
      state.build_tensorrt = engine;
      const auto projection =
          contracts::model_settings_projection(settings, contracts::FeatureId::Export);
      REQUIRE(projection);
      CHECK(projection->key == model.key);
      const auto run = subsystems::system::ComputeIntentMaterializer::Export(settings, model);
      CHECK(run.has_value() == (onnx || engine));
      if (!run)
        continue;
      CHECK(run->onnx.weights_path == "/tmp/source.pt");
      CHECK(run->onnx.onnx_path.empty());
      CHECK(run->export_onnx == onnx);
      CHECK(run->build_tensorrt == engine);
      CHECK(run->output_directory.empty());
    }
  }
}

TEST_CASE("model keys separate workflow artifacts from dataset splits and reject stale settings",
          "[controller][systems][compute][model]") {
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
  settings.workflows.train.request.deployment.emplace();
  const auto train = selected_model(settings, contracts::FeatureId::Train);
  const auto train_request =
      subsystems::system::ComputeIntentMaterializer::LocalTrain(settings, inspection, train);
  REQUIRE(train_request);
  CHECK_FALSE(train_request->deployment);
  CHECK(settings.workflows.train.request.deployment.has_value());
  CHECK(train_request->device_ids == std::vector<int>{3, 1});
  CHECK(train_request->numa_nodes == std::vector<int>{2, -1});
  CHECK(train_request->train_compiled_path == "/tmp/train.bin");
  CHECK(train_request->weights_path == "/tmp/train.pt");
  CHECK(train_request->test_compiled_path.empty());
  CHECK(settings.workflows.train.request.output_dir.empty());
  CHECK(train_request->output_dir == "./output/train");
  auto explicit_test = settings;
  explicit_test.workflows.train.request.test_compiled_path = "/independent/test.bin";
  CHECK_FALSE(
      subsystems::system::ComputeIntentMaterializer::LocalTrain(explicit_test, inspection, train));
  auto with_test = inspection;
  with_test.splits.push_back(split("/independent/test.bin"));
  const auto selected_test =
      subsystems::system::ComputeIntentMaterializer::LocalTrain(explicit_test, with_test, train);
  REQUIRE(selected_test);
  CHECK(selected_test->test_compiled_path == "/independent/test.bin");
  with_test.splits.back().class_names = {{.value = "different"}};
  CHECK_FALSE(
      subsystems::system::ComputeIntentMaterializer::LocalTrain(explicit_test, with_test, train));
  explicit_test.workflows.train.request.test_compiled_path.clear();
  REQUIRE(
      subsystems::system::ComputeIntentMaterializer::LocalTrain(explicit_test, inspection, train));
  auto resume_settings = settings;
  resume_settings.workflows.train.request.resume_path = train.artifact;
  const auto resumed =
      subsystems::system::ComputeIntentMaterializer::LocalTrain(resume_settings, inspection, train);
  REQUIRE(resumed);
  CHECK_FALSE(resumed->deployment);
  CHECK(resumed->weights_path.empty());
  CHECK(resumed->resume_path == train.artifact);
  resume_settings.workflows.train.request.resume_path = "/tmp/other-checkpoint.pt";
  CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::LocalTrain(resume_settings, inspection,
                                                                        train));
  const auto validation = selected_model(settings, contracts::FeatureId::Validate);
  const auto validation_request =
      subsystems::system::ComputeIntentMaterializer::Validation(settings, inspection, validation);
  REQUIRE(validation_request);
  CHECK(validation_request->device_id == 5);
  CHECK(validation_request->compile_cuda_device_id == 5);
  CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::ModelInputFor(
                  settings, contracts::FeatureId::Validate)
                  ->inspection_device);
  CHECK(validation_request->compiled_path == "/tmp/val.bin");
  CHECK(validation_request->weights_path.empty());
  CHECK(validation_request->onnx_path == "/tmp/validate.onnx");
  CHECK(validation_request->eval_order == "onnx");
  CHECK(validation_request->tensorrt_path.empty());
  // CLEANUP-IGNORE: Initial and rebound model selections intentionally materialize against different settings snapshots before different admission assertions.
  const auto predict = selected_model(settings, contracts::FeatureId::Predict);
  const auto predict_request =
      subsystems::system::ComputeIntentMaterializer::Predict(settings, inspection, predict);
  REQUIRE(predict_request);
  CHECK(predict_request->device_id == 7);
  CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::ModelInputFor(
                  settings, contracts::FeatureId::Predict)
                  ->inspection_device);
  const auto export_model = selected_model(settings, contracts::FeatureId::Export);
  const auto export_request =
      subsystems::system::ComputeIntentMaterializer::Export(settings, export_model);
  REQUIRE(export_request);
  CHECK(export_request->onnx.device_id == 9);
  CHECK_FALSE(subsystems::system::ComputeIntentMaterializer::ModelInputFor(
                  settings, contracts::FeatureId::Export)
                  ->inspection_device);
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
  const auto rebound_request =
      subsystems::system::ComputeIntentMaterializer::Predict(stale, inspection, rebound);
  REQUIRE(rebound_request);
  CHECK(rebound_request->class_layout_path == "/tmp/selected.classes.json");
  auto inconsistent = inspection;
  inconsistent.splits[1].class_names[0].value = "different";
  CHECK_FALSE(
      subsystems::system::ComputeIntentMaterializer::LocalTrain(settings, inconsistent, train));
}

TEST_CASE("ModelSystem records the CUDA ordinal used to inspect TensorRT",
          "[controller][systems][model]") {
  class Inspector final : public ModelRuntime {
  public:
    explicit Inspector(std::vector<int>& devices) : devices_(devices) {}

    ModelArtifactAdmission Acquire(
        const contracts::ModelSelectionKey&, const std::filesystem::path& artifact, int device,
        std::stop_token, const std::function<void(const contracts::ModelProgress&)>&) override {
      devices_.push_back(device);
      return {.selection = {.inspection_device = -1, .artifact = artifact.string()}};
    }

  private:
    std::vector<int>& devices_;
  };

  test::ScopedTempDir root{"model-inspection-device"};
  auto draft = contracts::default_gui_settings_state();
  draft.workflows.validate.model_source = contracts::ModelSelectionSource::Custom;
  draft.workflows.validate.model_input = contracts::ModelArtifactInputKind::TensorRt;
  draft.workflows.validate.request.tensorrt_path = "/tmp/model.engine";
  draft.workflows.validate.request.device_id = 3;
  // CLEANUP-IGNORE: Independent wiring and model tests persist distinct settings through the shared store before different system construction.
  const services::SettingsLocation location{(root / "settings.json").string()};
  REQUIRE(services::SettingsStore::save(location.value(), draft, 1U).succeeded());
  SettingsSystem settings;
  REQUIRE(settings.Load(location).applied());
  std::vector<int> devices;
  std::array<std::promise<contracts::ModelUiState>, 2> settled;
  ModelSystem model{settings, [&] { return std::make_unique<Inspector>(devices); },
                    [&](const ModelSystem::event_type& event) {
                      if (const auto* changed = std::get_if<ModelChanged>(&event);
                          changed && !changed->snapshot.active)
                        settled.at(changed->snapshot.generation - 1U).set_value(changed->snapshot);
                    }};
  contracts::ModelSelectionKey key;
  for (const int device : {3, 7}) {
    contracts::SettingsUpdateRequest edit;
    edit.updates.push_back(
        {.path = "workflows.validate.request.device_id",
         .value = mmltk::frameworks::serialization::wire::FlatValue{std::int64_t{device}}});
    static_cast<void>(settings.Update(std::move(edit)));
    static_cast<void>(model.Select({.workflow = contracts::FeatureId::Validate}));
    const auto result =
        test::await_test_promise(settled[device == 3 ? 0U : 1U], "TensorRT inspection selection");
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
  live.request.device_id = 11;
  const auto projection = contracts::model_settings_projection(draft, contracts::FeatureId::Live);
  REQUIRE(projection);
  CHECK(projection->inspection_device == 11);
  const auto acquire_live = [&](const auto& selected) {
    auto result = model.Acquire(selected, live.request.device_id, {}, [](const auto&) {});
    CHECK(result.selection.key == selected.key);
    return result;
  };
  const auto acquired = acquire_live(*projection);
  CHECK(acquired.selection.inspection_device == 11);
  CHECK(acquired.selection.artifact == live.request.tensorrt_path.string());
  CHECK(model.selection().key.workflow == contracts::FeatureId::Validate);
  CHECK(devices == std::vector<int>{3, 7, 11});
  live.model_input = contracts::ModelArtifactInputKind::Weights;
  live.request.weights_path = "/tmp/live.pt";
  const auto weights = contracts::model_settings_projection(draft, contracts::FeatureId::Live);
  REQUIRE(weights);
  REQUIRE_FALSE(weights->inspection_device);
  const auto ordinary = acquire_live(*weights);
  CHECK_FALSE(ordinary.selection.inspection_device);
}

TEST_CASE("TensorRT inspection is refused after only the selected GPU changes",
          "[controller][systems][compute][model]") {
  for (const auto workflow : {contracts::FeatureId::Validate, contracts::FeatureId::Predict}) {
    for (const auto input :
         {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx,
          contracts::ModelArtifactInputKind::TensorRt}) {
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
      const contracts::ArtifactInspection inspection{
        .compatible = true, .splits = {split("/tmp/val.bin")}, .detail = {}};
      const auto admitted = selected_model(settings, workflow);
      const auto materializes = [&](const auto& model) {
        return workflow == contracts::FeatureId::Validate
                   ? bool(subsystems::system::ComputeIntentMaterializer::Validation(
                         settings, inspection, model))
                   : bool(subsystems::system::ComputeIntentMaterializer::Predict(settings, {},
                                                                                 model));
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

TEST_CASE("validation materializes inherited and independent dataset sources",
          "[controller][systems][compute]") {
  auto settings = contracts::default_gui_settings_state();
  settings.workflows.train.compiled_dataset_dir = "/inferred";
  settings.workflows.validate.model_source = contracts::ModelSelectionSource::Custom;
  settings.workflows.validate.request.weights_path = "/selected/model.pt";
  const auto model = selected_model(settings, contracts::FeatureId::Validate);
  const contracts::ArtifactInspection inspected{
    .compatible = true,
    .splits = {split("/inferred/val.bin"), split("/manual.bin"), split("/independent.bin")},
    .detail = {}};
  const auto check_path = [&](const char* expected) {
    const auto request =
        subsystems::system::ComputeIntentMaterializer::Validation(settings, inspected, model);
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
  CHECK_FALSE(
      subsystems::system::ComputeIntentMaterializer::Validation(settings, inspected, model));
}

TEST_CASE("compute inputs retain normalized full-path identity and image independence",
          "[controller][systems][compute]") {
  auto settings = contracts::default_gui_settings_state();
  settings.workflows.validate.model_source = contracts::ModelSelectionSource::Custom;
  settings.workflows.validate.request.weights_path = "/selected/model.pt";
  settings.workflows.validate.request.compiled_path = "/second/./compiled.mmltk";
  settings.workflows.validate.request.onnx_path = "/stale/model.onnx";
  settings.workflows.validate.request.tensorrt_path = "/stale/model.engine";
  settings.workflows.validate.request.save_engine_path = "/stale/generated.engine";
  auto selection = selected_model(settings, contracts::FeatureId::Validate);
  const contracts::ArtifactInspection inspected{
    .compatible = true,
    .splits = {split("/first/compiled.mmltk"), split("/second/compiled.mmltk")},
    .detail = {}};
  const auto validation =
      subsystems::system::ComputeIntentMaterializer::Validation(settings, inspected, selection);
  REQUIRE(validation);
  CHECK(validation->compiled_path == "/second/compiled.mmltk");
  CHECK(validation->eval_order == "weights");
  CHECK(validation->onnx_path.empty());
  CHECK(validation->tensorrt_path.empty());
  CHECK(validation->save_engine_path.empty());
  settings.workflows.validate.request.compiled_path = "/third/compiled.mmltk";
  CHECK_FALSE(
      subsystems::system::ComputeIntentMaterializer::Validation(settings, inspected, selection));
  settings.workflows.predict.model_source = contracts::ModelSelectionSource::Custom;
  settings.workflows.predict.request.weights_path = "/selected/model.pt";
  settings.workflows.predict.source.kind = contracts::SourceKind::SingleImage;
  settings.workflows.predict.source.single_image_path = "/images/frame.png";
  settings.workflows.predict.request.batch_size = 128U;
  settings.workflows.train.request.train_compiled_path.clear();
  selection = selected_model(settings, contracts::FeatureId::Predict);
  const auto image =
      subsystems::system::ComputeIntentMaterializer::Predict(settings, {}, selection);
  REQUIRE(image);
  CHECK(image->source_kind == rf::PredictSourceKind::ImageFiles);
  REQUIRE(image->image_inputs.size() == 1U);
  CHECK(image->image_inputs.front().image_path == "/images/frame.png");
  CHECK(image->image_inputs.front().source_name == "frame.png");
  CHECK(image->image_inputs.front().image_id == 0);
  CHECK(image->output_path == "predictions.json");
  CHECK(image->video_path.empty());
  CHECK(image->compiled_path.empty());
  CHECK(image->batch_size == 1U);
  settings.workflows.predict.source.kind = contracts::SourceKind::VideoFile;
  settings.workflows.predict.source.video_file_path = "/videos/local.mp4";
  const auto video =
      subsystems::system::ComputeIntentMaterializer::Predict(settings, {}, selection);
  REQUIRE(video);
  CHECK(video->source_kind == rf::PredictSourceKind::VideoFile);
  CHECK(video->video_path == "/videos/local.mp4");
  CHECK(video->output_path.empty());
  CHECK(video->image_inputs.empty());
  CHECK(video->compiled_path.empty());
  CHECK(video->batch_size == 1U);
  for (const auto kind : {contracts::SourceKind::ImageFolder, contracts::SourceKind::VideoStream}) {
    settings.workflows.predict.source.kind = kind;
    const auto unsupported =
        subsystems::system::ComputeIntentMaterializer::Predict(settings, inspected, selection);
    REQUIRE_FALSE(unsupported);
    CHECK(unsupported.error().detail == "select a compiled dataset, image, or local video file");
  }
  settings.workflows.predict.source.kind = contracts::SourceKind::CompiledDataset;
  settings.workflows.predict.source.compiled_path.clear();
  CHECK_FALSE(
      subsystems::system::ComputeIntentMaterializer::Predict(settings, inspected, selection));
  settings.workflows.predict.source.compiled_path = "/third/compiled.mmltk";
  CHECK_FALSE(
      subsystems::system::ComputeIntentMaterializer::Predict(settings, inspected, selection));
  settings.workflows.predict.source.compiled_path = "/second/./compiled.mmltk";
  settings.workflows.predict.write_report_json = false;
  const auto compiled =
      subsystems::system::ComputeIntentMaterializer::Predict(settings, inspected, selection);
  REQUIRE(compiled);
  CHECK(compiled->source_kind == rf::PredictSourceKind::CompiledDataset);
  CHECK(compiled->compiled_path == "/second/compiled.mmltk");
  CHECK(compiled->image_inputs.empty());
  CHECK(compiled->video_path.empty());
  CHECK(compiled->output_path.empty());
}

TEST_CASE("model input materialization exhausts the canonical compatibility catalog",
          "[controller][systems][compute][model]") {
  const auto check_case =
      [](const contracts::FeatureId workflow, const contracts::ModelSelectionSource source,
         const contracts::ModelArtifactInputKind selected_input, const bool build_tensorrt) {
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
          case contracts::FeatureId::Train:
            contracts::apply_model_artifacts(settings.workflows.train, artifacts);
            break;
          case contracts::FeatureId::Validate:
            contracts::apply_model_artifacts(settings.workflows.validate, artifacts);
            break;
          case contracts::FeatureId::Live:
            contracts::apply_model_artifacts(settings.workflows.live, artifacts);
            break;
          case contracts::FeatureId::Predict:
            contracts::apply_model_artifacts(settings.workflows.predict, artifacts);
            break;
          case contracts::FeatureId::Export:
            settings.workflows.export_state.build_tensorrt = build_tensorrt;
            contracts::apply_model_artifacts(settings.workflows.export_state, artifacts);
            break;
          case contracts::FeatureId::Annotate:
          case contracts::FeatureId::Explore:
            FAIL("test case requires a ModelSystem workflow");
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
                                          : workflow == contracts::FeatureId::Predict  ? "predict"
                                          : workflow == contracts::FeatureId::Live     ? "live"
                                                                                       : "export";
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
        const auto* compatibility =
            contracts::find_model_selection_compatibility(workflow, selected_input);
        const bool expected = selected_input != contracts::ModelArtifactInputKind::None &&
                              compatibility != nullptr &&
                              contracts::model_selection_source_allowed(*compatibility, source);
        CAPTURE(workflow, source, selected_input, build_tensorrt);
        const auto result =
            subsystems::system::ComputeIntentMaterializer::ModelInputFor(settings, workflow);
        CHECK(result.has_value() == expected);
        CHECK(projection->compatible == expected);
        if (!result)
          return;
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
          CHECK(result->artifact.empty());
        } else {
          switch (selected_input) {
            case contracts::ModelArtifactInputKind::Weights:
              CHECK(result->artifact == artifacts.weights_path);
              break;
            case contracts::ModelArtifactInputKind::Onnx:
              CHECK(result->artifact == artifacts.onnx_path);
              break;
            case contracts::ModelArtifactInputKind::TensorRt:
              CHECK(result->artifact == artifacts.tensorrt_path);
              break;
            case contracts::ModelArtifactInputKind::None:
              FAIL("materialized model input cannot be None");
          }
        }
      };
  for (const auto workflow : {contracts::FeatureId::Train, contracts::FeatureId::Validate,
                              contracts::FeatureId::Predict, contracts::FeatureId::Live}) {
    for (const auto source :
         {contracts::ModelSelectionSource::Canonical, contracts::ModelSelectionSource::Custom}) {
      for (const auto input :
           {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx,
            contracts::ModelArtifactInputKind::TensorRt, contracts::ModelArtifactInputKind::None}) {
        check_case(workflow, source, input, false);
      }
    }
  }
  for (const bool build_tensorrt : {false, true}) {
    for (const auto source :
         {contracts::ModelSelectionSource::Canonical, contracts::ModelSelectionSource::Custom}) {
      for (const auto input :
           {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx,
            contracts::ModelArtifactInputKind::TensorRt, contracts::ModelArtifactInputKind::None}) {
        check_case(contracts::FeatureId::Export, source, input, build_tensorrt);
      }
    }
  }
  auto unsupported = contracts::default_gui_settings_state();
  for (const auto workflow : {contracts::FeatureId::Annotate, contracts::FeatureId::Explore}) {
    const auto rejected =
        subsystems::system::ComputeIntentMaterializer::ModelInputFor(unsupported, workflow);
    REQUIRE_FALSE(rejected);
    CHECK(rejected.error().detail == "workflow does not support model selection");
  }
  const auto malformed = subsystems::system::ComputeIntentMaterializer::ModelInputFor(
      unsupported, static_cast<contracts::FeatureId>(std::numeric_limits<std::uint8_t>::max()));
  REQUIRE_FALSE(malformed);
  CHECK(malformed.error().detail == "model selection is incomplete");
}

TEST_CASE(
    "model selection shutdown cancels and joins one active acquisition without publishing a "
    "selection",
    "[controller][systems][model]") {
  const test::ScopedTempDir root("ordinary-model");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  std::ofstream(root / "weights.pt").put('\0');
  auto gate = std::make_shared<test::StopGate>();
  std::promise<contracts::ModelUiState> terminal;
  std::atomic_size_t terminals = 0U;
  std::atomic_size_t progress = 0U;
  std::atomic_bool malformed_progress = false;
  ModelSystem model{settings, [gate] { return std::make_unique<BlockingModelRuntime>(gate); },
                    [&](ModelSystem::event_type event) {
                      if (std::holds_alternative<ModelProgressChanged>(event)) {
                        const auto& value = std::get<ModelProgressChanged>(event);
                        if (value.progress.stage != contracts::ModelProgressStage::Verifying)
                          malformed_progress = true;
                        ++progress;
                      } else {
                        ++terminals;
                        terminal.set_value(std::get<ModelChanged>(std::move(event)).snapshot);
                      }
                    }};
  CHECK_THROWS_AS(model.Select({.workflow = contracts::FeatureId::Explore}),
                  contracts::InvalidIntentError);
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

TEST_CASE("artifact model inspection observes cancellation before each opaque input loader",
          "[controller][systems][model]") {
  namespace contracts = mmltk::controller::contracts;
  const test::ScopedTempDir root("model-inspection-stop");
  const auto artifact = root / "selected.model";
  {
    std::ofstream output(artifact);
    output << "loader must not consume these bytes";
  }
  for (const auto input :
       {contracts::ModelArtifactInputKind::Weights, contracts::ModelArtifactInputKind::Onnx,
        contracts::ModelArtifactInputKind::TensorRt}) {
    contracts::ModelSelectionKey key{.workflow = contracts::FeatureId::Predict,
                                     .source = contracts::ModelSelectionSource::Custom,
                                     .input = input,
                                     .preset = "nano",
                                     .resolution = 64};
    REQUIRE(key.valid());
    mmltk::controller::ArtifactModelRuntime runtime;
    std::stop_source source;
    bool verified = false;
    const auto verifying = [&](const auto& progress) {
      CHECK(progress.stage == contracts::ModelProgressStage::Verifying);
      verified = true;
      source.request_stop();
    };
    CHECK_THROWS_WITH(runtime.Acquire(key, artifact, 0, source.get_token(), verifying),
                      "model selection cancelled");
    CHECK(verified);
  }
}
}  // namespace
}  // namespace mmltk::controller
