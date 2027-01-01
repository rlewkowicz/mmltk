#include "backend/ml/torch/tests/catch_support.h"
#include "test_support/async/async_test_assertions.hpp"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
#include "backend/models/rfdetr/training/tests/model_state_fixture.h"
#include "backend/models/rfdetr/training/checkpoint.h"
#include "controller/subsystems/system/compute_intent_materializer.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include "backend/models/rfdetr/core/artifacts/detail/class_artifact_files.h"
#include "backend/models/rfdetr/core/tests/class_artifact_fixture.h"
#include "controller/subsystems/train/training_system.h"
#include "application_data_test_support.h"
#include "prediction/prediction_test_support.h"
#include "test_support/async/async_test_utils.hpp"
#include "test_support/console_output.h"
#include "test_support/filesystem_test_utils.hpp"
#include "controller/browser/application_materializer.h"
#include "controller/browser/application_event_publisher.h"
#include "controller/application_systems.h"
#include "frameworks/serialization/cbor_wire.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/services/file_dialog/file_dialog_catalog.h"
#include "controller/services/file_dialog/file_dialog_system.h"
#include "controller/services/settings/settings_system.h"
#include "controller/services/tests/support/settings_test_fixture.h"
#include "controller/services/artifact_store.h"
#include "controller/subsystems/validate/validation_system.h"
#include "controller/subsystems/validate/validation_runtime.h"
#include "controller/subsystems/export/export_run.h"
#include "controller/subsystems/export/export_system.h"
#include "controller/subsystems/system/prediction/predict_system.h"
#include "controller/subsystems/system/compute_runtime.h"
#include "controller/subsystems/system/dataset_system.h"
#include "controller/subsystems/system/model_system.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/tests/vulkan_workspace_fixture.h"
#include "frameworks/gpu/tests/device_execution_fixture.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "controller/presentation/presentation_system.h"
#include "common/system/numa_topology.h"
#include "backend/data/catalog/class_catalog.h"
#include "pch_std.h"
#include "pch_json.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers.hpp>
#include <cuda.h>
#include <cuda_runtime_api.h>
using namespace mmltk::controller::test_support;

namespace mmltk::controller {
namespace {
namespace test = mmltk::testsupport;
namespace rf = mmltk::backend::models::rfdetr;
namespace io = mmltk::common::io;
using std::chrono_literals::operator""s;

std::ifstream finish_training_diagnostics(services::DiagnosticsClient& diagnostics,
                                          const std::filesystem::path& path, bool enabled) {
  diagnostics.close();
  diagnostics.wait_closed();
  if (!enabled) {
    CHECK_FALSE(std::filesystem::exists(path));
    return {};
  }
  return std::ifstream{path};
}

TEST_CASE("production direct adapters reject unavailable physical dependencies",
          "[controller][systems][production-adapters]") {
  const test::ScopedTempDir root("ordinary-production-adapters");
  auto [location, settings] = LoadedSettingsFixture(install_settings(root.path()));
  std::promise<FileDialogSystem::event_type> dialog_terminal;
  FileDialogSystem dialog{
    settings, root / "missing-launch-directory",
    [&](FileDialogSystem::event_type event) { dialog_terminal.set_value(std::move(event)); }};
  static_cast<void>(dialog.Open(
      services::FileDialogOpen{.target = services::FileDialogTarget{services::SettingsFieldTarget{
                                 services::file_dialog_catalog().entries().front().stable_id}}}));
  CHECK(std::holds_alternative<FileDialogFailed>(dialog_terminal.get_future().get()));
  ArtifactDatasetRuntime artifacts;
  const auto rejected = artifacts.Compile({}, {}, {});
  CHECK_FALSE(rejected.inspection.available());
  CHECK_THROWS_AS(CudaValidationRuntime(DirectComputeConfiguration{}), contracts::UnavailableError);
  CHECK_THROWS_AS(CudaExportRuntime(DirectComputeConfiguration{}), contracts::UnavailableError);
  CHECK_THROWS_AS(CudaPredictRuntime(DirectComputeConfiguration{}), contracts::UnavailableError);
  NativeTrainingRuntime training({.provider = {}, .training_executable = root / "missing-trainer"});
  CHECK_THROWS_AS(training.Query(settings.provider_preferences(), {}), contracts::UnavailableError);
  CHECK_THROWS(training.Train({}, {}, {}));
}

TEST_CASE("Model preparation rejects a session manifest before any weights import",
          "[controller][systems][training]") {
  const test::ScopedTempDir root("training-model-input");
  auto settings = contracts::default_gui_settings_state();
  auto& train = settings.workflows.train;
  train.model_source = contracts::ModelSelectionSource::Custom;
  train.request.weights_path = root / "session.json";
  std::ofstream(train.request.weights_path) << R"({"generation":"one"})";
  const auto input = subsystems::system::ComputeIntentMaterializer::ModelInputFor(
      settings, contracts::FeatureId::Train);
  REQUIRE(input);
  ArtifactModelRuntime model;
  CHECK_THROWS_AS(model.Acquire(input->key, input->artifact, 0, {}, [](const auto&) {}),
                  std::invalid_argument);
}

TEST_CASE("native training projects a child OOM into the GUI terminal and shared diagnostics",
          "[controller][systems][production-adapters]") {
  const bool enabled = GENERATE(false, true);
  const bool multiple = GENERATE(false, true);
  const test::ScopedTempDir root("native-training-oom");
  const auto executable = root / "trainer.sh";
  {
    std::ofstream script{executable};
    script << "#!/bin/sh\nMMLTK_TRAIN_FIXTURE_FAILURE="
           << (multiple ? "oom-multiple" : "oom-single")
           << " exec \"" MMLTK_TRAIN_REQUEST_FIXTURE "\" \"$@\"\n";
  }
  std::filesystem::permissions(executable, std::filesystem::perms::owner_all);
  // CLEANUP-IGNORE: Diagnostic client and runtime lifetimes are explicit inputs to distinct child-OOM and preparation-failure reporting scenarios.
  const auto diagnostic_path = root / "training.jsonl";
  services::DiagnosticsClient diagnostics =
      enabled ? services::DiagnosticsClient{diagnostic_path} : services::DiagnosticsClient{};
  services::RuntimeDiagnostics runtime_diagnostics{
    diagnostics.producer(), false,
    enabled ? services::RuntimeDiagnosticDelivery::Complete
            : services::RuntimeDiagnosticDelivery::BestEffort};
  NativeTrainingRuntime training(
      {.training_executable = executable, .diagnostics = runtime_diagnostics.target()});
  rf::TrainRequest request;
  request.output_dir = root / "output";
  request.train_compiled_path = root / "train.bin";
  request.val_compiled_path = root / "val.bin";
  request.weights_path = root / "weights.pt";
  request.resolution = 384;
  request.batch_size = 16;
  request.lanes = 3;
  request.device_id = 7;
  if (multiple)
    request.device_ids = {3, 1};
  test::console_output::ScopedStderrCapture capture;
  const auto terminal = training.Train(request, {}, {}, 42U);
  const auto stderr_text = capture.finish();
  CHECK(std::ranges::count(stderr_text, '\n') == 1);
  CHECK(stderr_text.find("fatal: local training:") == 0);
  CHECK(stderr_text.contains("CUDA out of memory"));
  CHECK(stderr_text.contains("status=1"));
  CHECK(terminal.outcome == contracts::ComputeOperationOutcome::Failed);
  CHECK(terminal.detail.contains("CUDA out of memory"));
  CHECK(terminal.detail.contains("24.00 MiB"));
  CHECK(terminal.detail.contains("42.00 MiB"));
  CHECK(terminal.detail.contains("Reduce batch size or training lanes"));
  CHECK(terminal.output.empty());
  if (!enabled)
    CHECK(diagnostics.counters().accepted == 0U);
  auto input = finish_training_diagnostics(diagnostics, diagnostic_path, enabled);
  if (!enabled)
    return;
  std::string line;
  std::vector<nlohmann::json> events;
  std::size_t progress_reads = 0;
  bool reading_progress = false;
  while (std::getline(input, line)) {
    auto record = nlohmann::json::parse(line);
    const auto event = record.at("event").get<std::string>();
    if (event == "training.progress.read.begin") {
      CHECK_FALSE(reading_progress);
      reading_progress = true;
    } else if (event == "training.progress.read.end") {
      CHECK(reading_progress);
      reading_progress = false;
      ++progress_reads;
    } else {
      events.push_back(std::move(record));
    }
  }
  CHECK_FALSE(reading_progress);
  CHECK(progress_reads > 0U);
  CHECK(diagnostics.counters().accepted == events.size() + 2U * progress_reads);
  const auto devices = multiple ? std::vector<int>{3, 1} : std::vector<int>{7};
  REQUIRE(events.size() == devices.size() + 2U);
  for (std::size_t rank = 0U; rank < devices.size(); ++rank) {
    const auto& record = events[rank];
    CHECK(record["event"] == "workflow.gpu_execution");
    CHECK(record["participant"] == "train");
    CHECK(record["sequence"] == 42U);
    CHECK(record["value"] == rank);
    CHECK(record["detail"] == devices.size());
    CHECK(record["device"] == devices[rank]);
  }
  line = events[devices.size()].dump();
  CHECK(events[devices.size()].at("event") == "training.worker_failed");
  CHECK(line.contains("CUDA out of memory"));
  line = events.back().dump();
  CHECK(line.contains("training"));
  CHECK(events.back().at("event") == "child.exited");
  CHECK(line.contains("CUDA out of memory"));
  CHECK(line.contains("batch_size=16 lanes=3"));
}

TEST_CASE("training operation reports preparation and native failures exactly once",
          "[controller][systems][training]") {
  const int failure_stage = GENERATE(0, 1, 2, 3, 4);
  const bool tracing = GENERATE(false, true);
  const test::ScopedTempDir root("training-failure-reporting");
  ApplicationDataFixture fixture{root.path()};
  if (failure_stage != 0)
    fixture.PrepareModel();
  auto [settings, dataset, model] = fixture.systems();
  DatasetSystem physical_dataset{settings,
                                 [] { return std::make_unique<ArtifactDatasetRuntime>(); }};
  // CLEANUP-IGNORE: Diagnostic client and runtime lifetimes are explicit inputs to distinct child-OOM and preparation-failure reporting scenarios.
  const auto diagnostic_path = root / "training.jsonl";
  services::DiagnosticsClient diagnostics =
      tracing ? services::DiagnosticsClient{diagnostic_path} : services::DiagnosticsClient{};
  services::RuntimeDiagnostics runtime_diagnostics{
    diagnostics.producer(), false,
    tracing ? services::RuntimeDiagnosticDelivery::Complete
            : services::RuntimeDiagnosticDelivery::BestEffort};
  const auto executable = root / "failed-trainer.sh";
  if (failure_stage == 3) {
    std::ofstream script{executable};
    script << "#!/bin/sh\nprintf 'fatal: mmltk rfdetr error: invalid checkpoint\\n'\nexit 7\n";
    script.close();
    std::filesystem::permissions(executable, std::filesystem::perms::owner_all);
  }
  std::atomic_size_t constructions = 0;
  std::promise<TrainingSnapshot> settled;
  test::console_output::ScopedStderrCapture capture;
  TrainingSystem training{
    settings,
    failure_stage == 4 ? physical_dataset : dataset,
    model,
    std::nullopt,
    [&]() -> std::unique_ptr<TrainingRuntime> {
      ++constructions;
      if (failure_stage == 1)
        throw std::runtime_error("training fixture construction failed");
      return std::make_unique<NativeTrainingRuntime>(NativeTrainingConfiguration{
        .training_executable = failure_stage == 3 ? executable : std::filesystem::path{}});
    },
    [&](TrainingSystem::event_type event) {
      if (auto* changed = std::get_if<TrainingChanged>(&event);
          changed && !changed->snapshot.local.active)
        settled.set_value(std::move(changed->snapshot));
    },
    runtime_diagnostics.target()};
  static_cast<void>(training.Start({}));
  const auto snapshot = settled.get_future().get();
  CHECK(settings.snapshot().settings_state.workflows.train.request.weights_path ==
        root / "weights.pt");
  const auto& terminal = snapshot.local.terminal;
  training.Shutdown();
  const auto stderr_text = capture.finish();
  CHECK(terminal.outcome == contracts::ComputeOperationOutcome::Failed);
  CHECK(constructions == (failure_stage == 0 || failure_stage == 4 ? 0U : 1U));
  CHECK(std::ranges::count(stderr_text, '\n') == 1);
  CHECK(stderr_text.find("fatal: local training:") == 0);
  CHECK(stderr_text.contains(terminal.detail));
  if (failure_stage == 3)
    CHECK(terminal.detail.contains("status 7"));
  const auto event =
      browser::encode_system_event<&ApplicationSystems::training>(TrainingChanged{snapshot});
  CHECK(event.delivery == contracts::reflection::EventDelivery::Critical);
  browser::wire::ByteBuffer encoded;
  const browser::wire::Limits limits{browser::kMaxOutputValueBytes, browser::kMaxOutputValueItems,
                                     browser::kMaxIntentValueDepth};
  REQUIRE(browser::wire::encode(event.value, encoded, limits));
  const auto decoded = browser::wire::decode({.first = encoded}, limits);
  REQUIRE(decoded);
  CHECK(*decoded == event.value);
  CHECK(diagnostics.counters().accepted == (tracing ? 2U : 0U));
  auto input = finish_training_diagnostics(diagnostics, diagnostic_path, tracing);
  if (!tracing)
    return;
  std::string line;
  const auto inspected = test::read_json_line(input);
  CHECK(inspected["event"] == "training.inputs");
  CHECK(inspected["sequence"] == terminal.generation);
  CHECK(inspected["message"].get<std::string>().contains("requested_resolution="));
  CHECK(inspected["message"].get<std::string>().contains("prepared_resolution="));
  const auto failure = test::read_json_line(input);
  CHECK(failure["event"] == "training.operation.failed");
  CHECK(failure["sequence"] == terminal.generation);
  CHECK(failure["value"] == snapshot.revision);
  CHECK(failure["message"] == terminal.detail);
  CHECK_FALSE(static_cast<bool>(std::getline(input, line)));
}

TEST_CASE(
    "model and compute systems use direct facts, progress, Busy, Stop, and lazy runtime "
    "reconstruction",
    "[controller][systems][compute]") {
  PreparedModelFixture fixture{"ordinary-compute", contracts::FeatureId::Validate};
  auto [settings, dataset, model] = fixture.systems;
  auto gate = std::make_shared<test::StopGate>();
  std::atomic_size_t constructions = 0U;
  TerminalSequence<ValidationSystem::event_type> terminals;
  std::atomic_size_t progress = 0U;
  ValidationSystem validation{
    settings,
    dataset,
    model,
    [&](DirectComputeConfiguration) {
      const bool fail = constructions++ == 0U;
      return std::make_unique<FakeNonvisualComputeRuntime>(
          ComputeScenario{.gate = gate, .fail = fail});
    },
    [&](ValidationSystem::event_type event) {
      if (std::holds_alternative<ValidationProgress>(event))
        ++progress;
      else if (!std::get<ValidationChanged>(event).snapshot.operation.active)
        terminals.Publish(std::move(event));
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  // CLEANUP-IGNORE: These are different systems and failure lifetimes; each must independently demonstrate rejection of concurrent Start.
  static_cast<void>(validation.Start({}));
  // CLEANUP-IGNORE: Validation Busy evidence is independent from file-dialog and dataset admission evidence.
  CHECK_THROWS_AS(validation.Start({}), contracts::BusyError);
  gate->Release();
  const auto failed_compute = terminals.First().get();
  REQUIRE(std::holds_alternative<ValidationChanged>(failed_compute));
  CHECK(std::get<ValidationChanged>(failed_compute).snapshot.operation.generation_frontier == 1U);
  CHECK(std::get<ValidationChanged>(failed_compute).snapshot.operation.terminal.outcome ==
        contracts::ComputeOperationOutcome::Failed);
  CHECK(progress == 0U);
  CHECK_FALSE(validation.snapshot().operation.active);
  gate = std::make_shared<test::StopGate>();
  const auto admitted = validation.Start({});
  const auto stopping = validation.Stop();
  CHECK(stopping.operation.generation_frontier == admitted.operation.generation_frontier);
  CHECK(stopping.execution.operation_generation == admitted.operation.generation_frontier);
  CHECK(stopping.operation.terminal.outcome ==
        (stopping.operation.active ? contracts::ComputeOperationOutcome::CancellationRequested
                                   : contracts::ComputeOperationOutcome::Cancelled));
  CHECK(std::holds_alternative<ValidationChanged>(terminals.Second().get()));
  CHECK(validation.snapshot().operation.terminal.outcome ==
        contracts::ComputeOperationOutcome::Cancelled);
  gate->Release();
  static_cast<void>(validation.Start({}));
  CHECK(std::holds_alternative<ValidationChanged>(terminals.Third().get()));
  CHECK(validation.snapshot().operation.terminal.outcome ==
        contracts::ComputeOperationOutcome::Succeeded);
  CHECK(constructions == 2U);
  const auto measured = validation.snapshot();
  REQUIRE(measured.metrics);
  CHECK(measured.metrics->bbox.ap == 0.75);
  CHECK(measured.detail_rows == 5U);
  CHECK_FALSE(measured.metrics->mask);
  CHECK(validation.Details({measured.operation.generation_frontier, 0U, 4U}).rows.size() == 4U);
  const auto last = validation.Details({measured.operation.generation_frontier, 4U, 4U});
  REQUIRE(last.rows.size() == 1U);
  CHECK(last.rows.front().category == 4U);
  CHECK(validation.Details({measured.operation.generation_frontier, 5U, 1U}).rows.empty());
  CHECK_THROWS_AS(validation.Details({measured.operation.generation_frontier, 6U, 1U}),
                  contracts::InvalidIntentError);
  CHECK_THROWS_AS(validation.Details({measured.operation.generation_frontier, 0U, 5U}),
                  contracts::InvalidIntentError);
  CHECK_THROWS_AS(validation.Details({measured.operation.generation_frontier - 1U, 0U, 1U}),
                  contracts::InvalidIntentError);
  REQUIRE(last.rows.front().category_name);
  CHECK(last.rows.front().category_name->value ==
        std::string(mmltk::backend::data::catalog::kClassNameCapacity, 'z'));
  CHECK_THROWS_AS(validation.Details({measured.operation.generation_frontier, 0U, 0U}),
                  contracts::InvalidIntentError);
  contracts::SettingsUpdateRequest edit;
  edit.updates = {{.path = "workflows.validate.request.compiled_path",
                   .value = mmltk::frameworks::serialization::wire::FlatValue::text(
                                (fixture.root / "later.bin").string(),
                                mmltk::frameworks::reflection::kMaximumPathBytes)
                                .value()},
                  {.path = "workflows.validate.request.weights_path",
                   .value = mmltk::frameworks::serialization::wire::FlatValue::text(
                                (fixture.root / "later.pt").string(),
                                mmltk::frameworks::reflection::kMaximumPathBytes)
                                .value()}};
  static_cast<void>(settings.Update(std::move(edit)));
  const auto retained = validation.Details({measured.operation.generation_frontier, 0U, 4U});
  REQUIRE(retained.rows.front().category_name);
  CHECK(retained.rows.front().category_name->value == "last in model");
  CHECK(retained.rows.back().category_name->value == "first in model");
  CHECK_FALSE(retained.rows[1].available);  // No-GT category still has its evaluated name.
}

struct PredictReaderComposition final {
  SettingsSystem* settings;
  PredictSystem* predict;
};

// Exercises real source observation/borrowing/paired metadata and Presentation
// routing; this writer supplies publication receipts, not Firefox GPU acceptance.
class PredictReaderWriter final : public PresentationNativeWriter {
public:
  explicit PredictReaderWriter(std::function<void()> pumped = {}) : pumped_(std::move(pumped)) {}

  void WithdrawDisplay(PresentationSourceIdentity, std::uint64_t, bool retire_arenas) override {
    if (retire_arenas)
      pending_.reset();
  }

  void Submit(PresentationSubmittedSource submitted, const VisualSourceReader& reader) override {
    auto pixels = reader.borrow();
    std::vector<std::byte> bytes;
    if (!visual_product_matches_frame(submitted.observation.frame, pixels) ||
        !reader.image_metadata(submitted.observation, bytes))
      throw std::runtime_error("Predict materialized reader lost its exact image");
    pending_ = submitted;
  }

  PresentationNativeOutcome Pump(std::uint64_t generation) override {
    const test::ScopedTestCleanup notify{[&] {
      if (pumped_)
        pumped_();
    }};
    if (!pending_)
      return {};
    const auto submitted = *std::exchange(pending_, std::nullopt);
    if (submitted.selection_generation != generation)
      return {.progress = PresentationNativeProgress::Superseded, .submitted = submitted};
    ++sequence_;
    return {.progress = PresentationNativeProgress::Published,
            .submitted = submitted,
            .publication = {.capability = {.surface_high = 1U,
                                           .surface_low = 1U,
                                           .extent = submitted.observation.frame.extent,
                                           .generation = 1U,
                                           .condition = PresentationCapabilityCondition::Ready},
                            .timeline_ready = sequence_,
                            .presentation_revision = sequence_,
                            .transfer_sequence = sequence_}};
  }

  int poll_fd() const noexcept override { return -1; }

  PresentationGraphicsIdentity graphics() const noexcept override { return {1U, 1U, 1U}; }

  int completion_fd() const noexcept override { return -1; }

  bool wants_write() const noexcept override { return false; }

  void SetExpectedBrowserProcessGroup(pid_t) override {}

  Retirement BrowserPeerLost() noexcept override { return Retirement::Released; }

private:
  std::function<void()> pumped_;
  std::optional<PresentationSubmittedSource> pending_;
  std::uint64_t sequence_ = 0U;
};

TEST_CASE(
    "Predict materialized routing keeps one producer across input changes and ordinary restart",
    "[controller][systems][predict][presentation]") {
  const bool invalid_first = GENERATE(false, true);
  const auto kind = GENERATE(contracts::SourceKind::CompiledDataset,
                             contracts::SourceKind::SingleImage, contracts::SourceKind::VideoFile);
  CAPTURE(invalid_first, kind);
  PreparedModelFixture fixture{"predict-materialized-routing", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  const auto field =
      kind == contracts::SourceKind::CompiledDataset ? "workflows.predict.source.compiled_path"
      : kind == contracts::SourceKind::SingleImage   ? "workflows.predict.source.single_image_path"
                                                     : "workflows.predict.source.video_file_path";
  const auto select = [&](std::string path) {
    // The fake runtime owns decoding, while Predict admits ordinary input files.
    std::ofstream(path).put('x');
    contracts::SettingsUpdateRequest update;
    update.updates = {
      {.path = "workflows.predict.source.kind", .value = static_cast<std::int64_t>(kind)},
      {.path = field,
       .value = mmltk::frameworks::serialization::wire::FlatValue::text(
                    path, mmltk::frameworks::reflection::kMaximumPathBytes)
                    .value()}};
    static_cast<void>(settings.Update(std::move(update)));
  };
  select((fixture.root / "first.input").string());
  auto gate = std::make_shared<test::StopGate>(true);
  auto index = std::make_shared<std::atomic_int64_t>(0);
  std::atomic_size_t constructions = 0U;
  std::atomic<PresentationSystem*> route = nullptr;
  std::mutex mutex;
  std::condition_variable changed;
  std::uint64_t terminal_generation = 0U;
  PresentationSnapshot displayed;
  std::string routing_failure;
  PredictSystem prediction{
    settings,
    dataset,
    model,
    {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
    [&](DirectComputeConfiguration) {
      return std::make_unique<FakePredictRuntime>(PredictionScenario{
        .compute = {.gate = gate, .fail = invalid_first && constructions++ == 0U},
        .source_index = index});
    },
    [&](PredictSystem::event_type event) {
      if (auto* presentation = route.load())
        presentation->SourceChanged({PresentationSourceKind::Predict, 1U});
      std::visit(
          [&](const auto& value) {
            if constexpr (requires { value.snapshot.operation; })
              if (!value.snapshot.operation.active) {
                std::scoped_lock lock(mutex);
                terminal_generation =
                    std::max(terminal_generation, value.snapshot.operation.generation_frontier);
                changed.notify_all();
              }
          },
          event);
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  const auto readers =
      browser::materialize_visual_source_readers(PredictReaderComposition{&settings, &prediction});
  REQUIRE(readers.size() == 1U);
  CHECK((readers[0].source == PresentationSourceIdentity{PresentationSourceKind::Predict, 1U}));
  CHECK_FALSE(prediction.ObserveSource().valid());
  CHECK(prediction.ObserveSource() == readers[0].observe());
  PresentationSystem presentation{
    {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
    [] { return std::make_unique<PredictReaderWriter>(); },
    readers,
    [&](PresentationSystem::event_type event) {
      std::scoped_lock lock(mutex);
      if (const auto* completed = std::get_if<PresentationCompleted>(&event))
        displayed = completed->snapshot;
      if (const auto* failure = std::get_if<PresentationFailed>(&event))
        routing_failure = failure->detail;
      changed.notify_all();
    }};
  route = &presentation;
  const test::ScopedTestCleanup stop{[&] {
    prediction.Shutdown();
    route = nullptr;
    presentation.BrowserPeerLost();
    static_cast<void>(presentation.Shutdown());
  }};
  static_cast<void>(presentation.Select(readers[0].source));
  const auto run = [&](bool expect_image) {
    const auto previous = prediction.ObserveSource().frame.revision;
    const auto admitted = prediction.Start({});
    REQUIRE(admitted.operation.active);
    std::unique_lock lock(mutex);
    const auto settled = changed.wait_for(lock, 2s, [&] {
      return !routing_failure.empty() ||
             (terminal_generation >= admitted.operation.generation_frontier &&
              (!expect_image || displayed.completed.revision > previous));
    });
    CAPTURE(previous, terminal_generation, admitted.operation.generation_frontier,
            displayed.completed.revision, prediction.snapshot().operation.terminal.detail);
    REQUIRE(settled);
    REQUIRE(routing_failure.empty());
    lock.unlock();
    return prediction.snapshot();
  };
  if (invalid_first) {
    CHECK(run(false).operation.terminal.outcome == contracts::ComputeOperationOutcome::Failed);
    select((fixture.root / "valid-after-error.input").string());
  }
  const auto first = run(true);
  CHECK(first.frame.source == readers[0].source);
  REQUIRE(first.content_identity != 0U);
  CHECK(readers[0].observe().frame == first.frame);
  REQUIRE(prediction.ImageSnapshot(first.frame));
  CHECK(prediction.ImageSnapshot(first.frame)->content_identity == first.content_identity);
  select((fixture.root / "second.input").string());
  const auto second = run(true);
  CHECK(second.frame.source == first.frame.source);
  CHECK(second.content_identity != first.content_identity);
  const auto same = run(true);
  CHECK(same.content_identity == second.content_identity);
  CHECK(same.frame.revision > second.frame.revision);
  if (kind != contracts::SourceKind::SingleImage) {
    ++*index;
    const auto next = run(true);
    CHECK(next.image_id == same.image_id);
    CHECK((next.content_identity == same.content_identity) ==
          (kind == contracts::SourceKind::VideoFile));
  }
  const auto retained = prediction.snapshot();
  for (const auto unsupported :
       {contracts::SourceKind::ImageFolder, contracts::SourceKind::VideoStream}) {
    contracts::SettingsUpdateRequest update;
    update.updates = {
      {.path = "workflows.predict.source.kind", .value = static_cast<std::int64_t>(unsupported)}};
    static_cast<void>(settings.Update(std::move(update)));
    const auto failed = run(false);
    CHECK(failed.operation.terminal.outcome == contracts::ComputeOperationOutcome::Failed);
    CHECK(failed.operation.terminal.detail ==
          "select a compiled dataset, image, or local video file");
    CHECK(failed.frame == retained.frame);
    CHECK(failed.content_identity == retained.content_identity);
    CHECK(failed.document == retained.document);
    CHECK(prediction.ImageSnapshot(retained.frame).has_value());
  }
}

TEST_CASE("Predict compact publication and source observation do not reread retained labels",
          "[controller][systems][predict][presentation]") {
  PreparedModelFixture fixture{"predict-compact-progress", contracts::FeatureId::Predict};
  auto [settings, dataset, model] = fixture.systems;
  auto begin = std::make_shared<test::StopGate>(true);
  auto after_image = std::make_shared<test::StopGate>();
  std::atomic<PresentationSystem*> route = nullptr;
  std::atomic_bool scalar_sent = false;
  std::atomic_bool scalar_observed = false;
  std::atomic_size_t metadata_reads = 0U;
  std::promise<void> shown;
  std::promise<void> scalar_pumped;
  using Publisher = browser::ApplicationEventPublisher<&PredictReaderComposition::predict,
                                                       PredictReaderComposition>;
  Publisher::Sink sink = [](browser::SystemEvent) {
  };
  Publisher publisher{sink, [] {},
                      [&](auto source) {
                        if (auto* selected = route.load())
                          selected->SourceChanged(source);
                      }};
  PredictSystem prediction{settings,
                           dataset,
                           model,
                           {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
                           [&](DirectComputeConfiguration) {
                             return std::make_unique<FakePredictRuntime>(
                                 PredictionScenario{.compute = {.gate = begin},
                                                    .labels = contracts::kAnnotationObjectCapacity,
                                                    .after_product = after_image});
                           },
                           [&](PredictSystem::event_type event) {
                             if (const auto* progress = std::get_if<PredictProgress>(&event);
                                 progress && progress->snapshot.operation.progress.sequence == 2U)
                               scalar_sent = true;
                             publisher(event);
                           },
                           [](int, int) { return DirectComputeConfiguration{}; }};
  auto readers =
      browser::materialize_visual_source_readers(PredictReaderComposition{&settings, &prediction});
  auto observe = std::move(readers[0].observe);
  readers[0].observe = [&, observe = std::move(observe)] {
    auto result = observe();
    if (scalar_sent)
      scalar_observed = true;
    return result;
  };
  auto metadata = std::move(readers[0].image_metadata);
  readers[0].image_metadata = [&, metadata = std::move(metadata)](
                                  const VisualSourceObservation& observation,
                                  std::vector<std::byte>& bytes) {
    ++metadata_reads;
    return metadata(observation, bytes);
  };
  PresentationSystem presentation{{.device = 0, .maximum_width = 64U, .maximum_height = 64U},
                                  [&] {
                                    return std::make_unique<PredictReaderWriter>([&] {
                                      if (scalar_observed)
                                        test::release_test_promise(scalar_pumped);
                                    });
                                  },
                                  readers,
                                  [&](PresentationSystem::event_type event) {
                                    if (std::holds_alternative<PresentationCompleted>(event))
                                      test::release_test_promise(shown);
                                  }};
  route = &presentation;
  const test::ScopedTestCleanup stop{[&] {
    after_image->Release();
    prediction.Shutdown();
    route = nullptr;
    presentation.BrowserPeerLost();
    static_cast<void>(presentation.Shutdown());
  }};
  static_cast<void>(presentation.Select(readers[0].source));
  static_cast<void>(prediction.Start({}));
  test::await_test_promise(shown, "full Predict label image");
  REQUIRE(prediction.snapshot().labels.size() == contracts::kAnnotationObjectCapacity);
  const auto before = prediction.ObserveSource();
  const auto reads = metadata_reads.load();
  REQUIRE(reads == 1U);
  after_image->Release();
  test::await_test_promise(scalar_pumped, "Predict progress presentation cycle");
  CHECK(prediction.ObserveSource() == before);
  CHECK(metadata_reads == reads);
  CHECK(prediction.snapshot().revision > before.snapshot_revision);
}

TEST_CASE("export and predict wrappers share Busy Stop and failure isolation",
          "[controller][systems][compute]") {
  PreparedModelFixture fixture{"ordinary-export-predict", contracts::FeatureId::Export};
  auto [settings, dataset, model] = fixture.systems;
  auto export_gate = std::make_shared<test::StopGate>();
  std::promise<ComputeSystemEvent> export_terminal;
  ExportSystem export_system{
    settings, model,
    [export_gate](DirectComputeConfiguration) {
      return std::make_unique<FakeNonvisualComputeRuntime>(ComputeScenario{.gate = export_gate});
    },
    [&](ComputeSystemEvent event) {
      if (const auto* changed = std::get_if<ComputeChanged>(&event);
          changed && !changed->snapshot.active)
        export_terminal.set_value(std::move(event));
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  // CLEANUP-IGNORE: These are different systems and failure lifetimes; each must independently demonstrate rejection of concurrent Start.
  const auto export_admitted = export_system.Start({});
  CHECK_THROWS_AS(export_system.Start({}), contracts::BusyError);
  const auto export_stopping = export_system.Stop();
  CHECK(export_stopping.generation_frontier == export_admitted.generation_frontier);
  CHECK(export_stopping.terminal.generation == export_admitted.generation_frontier);
  CHECK(std::holds_alternative<ComputeChanged>(export_terminal.get_future().get()));
  CHECK(export_system.snapshot().terminal.outcome == contracts::ComputeOperationOutcome::Cancelled);
  fixture.data.PrepareModel(contracts::FeatureId::Predict);
  auto predict_gate = std::make_shared<test::StopGate>();
  auto predictions = std::make_shared<std::atomic_size_t>(0U);
  std::atomic_size_t constructions = 0U;
  std::promise<PredictSystem::event_type> predict_failed;
  std::promise<PredictSystem::event_type> predict_succeeded;
  std::promise<PredictSystem::event_type> predict_cancelled;
  std::promise<void> prediction_frame;
  std::atomic_bool frame_seen = false;
  std::atomic_size_t predict_terminals = 0U;
  PredictSystem predict{
    settings,
    dataset,
    model,
    {.device = 0, .maximum_width = 64U, .maximum_height = 64U},
    [&](DirectComputeConfiguration) {
      const bool fail = constructions++ == 0U;
      return std::make_unique<FakePredictRuntime>(PredictionScenario{
        .compute = {.gate = predict_gate, .fail = fail}, .predictions = predictions});
    },
    [&](PredictSystem::event_type event) {
      if (std::holds_alternative<VisualSourceChanged>(event) && predict.ObserveSource().valid() &&
          !frame_seen.exchange(true))
        prediction_frame.set_value();
      const auto terminal = std::visit(
          [](const auto& value) {
            if constexpr (requires { value.snapshot.operation; })
              return value.snapshot.operation.terminal.outcome;
            else
              return contracts::ComputeOperationOutcome{};
          },
          event);
      if (std::holds_alternative<PredictFailed>(event))
        predict_failed.set_value(std::move(event));
      else if (terminal == contracts::ComputeOperationOutcome::Succeeded &&
               predict_terminals.fetch_add(1U) == 0U)
        predict_succeeded.set_value(std::move(event));
      else if (terminal == contracts::ComputeOperationOutcome::Cancelled)
        predict_cancelled.set_value(std::move(event));
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  CHECK_FALSE(predict.BorrowFrame().valid());
  const auto first_admitted = predict.Start({});
  CHECK(first_admitted.revision > 0U);
  CHECK_FALSE(predict.BorrowFrame().valid());
  CHECK_THROWS_AS(predict.Start({}), contracts::BusyError);
  predict_gate->Release();
  CHECK(std::holds_alternative<PredictFailed>(predict_failed.get_future().get()));
  const auto failed_observation = predict.snapshot().revision;
  CHECK(failed_observation > first_admitted.revision);
  CHECK_FALSE(predict.BorrowFrame().valid());
  static_cast<void>(predict.Start({}));
  CHECK(std::holds_alternative<PredictChanged>(predict_succeeded.get_future().get()));
  test::await_test_promise(prediction_frame, "Predict completed frame publication");
  const auto completed_observation = predict.snapshot().revision;
  CHECK(completed_observation > failed_observation);
  CHECK(predict.snapshot().frame.valid());
  REQUIRE(predict.BorrowFrame().valid());
  {
    namespace gpu = mmltk::frameworks::gpu;
    gpu::test_support::VulkanWorkspaceFixture allocation(0, 4U, 4U);
    gpu::DeviceContext display(0, gpu::cuda_image_copy_backend());
    auto workspace = gpu::ImageWorkspace::Create(display, allocation.layout());
    REQUIRE(workspace->QueueAllocation(allocation.Export()));
    workspace->Admit(workspace->identity(), allocation.layout().device_incarnation);
    const auto observed = predict.ObserveWorkspace();
    const gpu::ImageWorkspaceContent expected{observed.product_owner, observed.product_revision};
    REQUIRE(expected.valid());
    auto raw = predict.BorrowFrame();
    REQUIRE(raw.valid());
    CHECK(raw.plane(0U).plane().allocation.owner == expected.owner);
    CHECK(raw.plane(0U).revision() == expected.revision);
    const auto source_calls = predictions->load();
    const auto request = [&] {
      auto ready = std::make_shared<std::promise<void>>();
      auto result = ready->get_future();
      predict.RequestWorkspace({.product_owner = expected.owner,
                                .product_revision = expected.revision,
                                .destination = workspace,
                                .ready = [ready] { ready->set_value(); }});
      return result;
    };
    auto ready = request();
    // The explicit raw receiver prevents preparation from taking exclusive
    // allocation access. No settling API is called to force readiness.
    CHECK_FALSE(workspace->Contains(expected));
    CHECK_FALSE(predict.BorrowWorkspace().valid());
    MMLTK_EXPECT_PENDING(CHECK, ready);
    raw = {};
    test::await_test_future(ready, "Predict native workspace completion");
    REQUIRE(workspace->Contains(expected));
    {
      auto completed = predict.BorrowWorkspace();
      REQUIRE(completed.valid());
      CHECK(completed.identity() == workspace->identity());
      CHECK(completed.revision() == expected.revision);
      display.Bind();
      std::array<std::uint8_t, 4U * 4U * 4U> pixels{};
      const auto plane = completed.plane();
      mmltk::frameworks::gpu::test_support::read_plane(plane,
                                                       std::as_writable_bytes(std::span(pixels)));
      CHECK(std::ranges::all_of(pixels, [](auto value) { return value == 255U; }));
    }
    ready = request();
    test::await_test_future(ready, "Predict retained workspace completion");
    CHECK(predict.BorrowWorkspace().revision() == expected.revision);
    CHECK(predict.ObserveWorkspace().product_owner == expected.owner);
    CHECK(predict.snapshot().revision == completed_observation);
    CHECK(predictions->load() == source_calls);
    CHECK(constructions == 2U);
    auto detached = std::make_shared<std::promise<void>>();
    auto released = detached->get_future();
    predict.RequestWorkspace({.detach_only = true, .destination = workspace, .ready = [detached] {
                                detached->set_value();
                              }});
    test::await_test_future(released, "Predict workspace detach");
    workspace.reset();
  }
  predict_gate->Reset();
  const auto admitted = predict.Start({});
  CHECK(admitted.revision > completed_observation);
  CHECK(admitted.frame.valid());
  CHECK(predict.BorrowFrame().valid());
  const auto cancelled_request = predict.Stop({});
  CHECK(cancelled_request.revision > admitted.revision);
  CHECK(cancelled_request.operation.generation_frontier == admitted.operation.generation_frontier);
  CHECK(cancelled_request.operation.terminal.generation == admitted.operation.generation_frontier);
  CHECK(std::holds_alternative<PredictChanged>(predict_cancelled.get_future().get()));
  CHECK(predict.snapshot().operation.terminal.outcome ==
        contracts::ComputeOperationOutcome::Cancelled);
  CHECK(predict.snapshot().revision >= cancelled_request.revision);
  const auto repeated = predict.Stop({});
  CHECK(repeated.operation == predict.snapshot().operation);
  CHECK_FALSE(repeated.operation.active);
  CHECK(predict.snapshot().frame.valid());
  CHECK(predict.BorrowFrame().valid());
  CHECK(constructions == 2U);
}

TEST_CASE(
    "Live and interactive Export share admitted weights, ONNX and TensorRT across independent "
    "output locations",
    "[controller][compute][gpu][model]") {
  using Materializer = subsystems::system::ComputeIntentMaterializer;
  using Kind = rf::InferenceArtifactKind;
  const test::ScopedTempDir root("live-export-model");
  const test::ScopedEnvironmentVariable repository("MMLTK_REPO_ROOT", root.path().string());
  const auto weights = root / "detector.pt";
  const auto companion = rf::class_companion_path(weights);
  const auto layout =
      rf::native_training_class_layout(backend::data::catalog::ClassCatalog({"object"}));
  auto config = rf::native_config_from_preset(rf::model_presets().front());
  config.resolution = 64;
  config.num_classes = 2;
  config.num_queries = config.num_select = 3;
  {
    rf::NativeRfDetrModel model(config, layout);
    rf::DecodedNativeModelState checkpoint;
    checkpoint.metadata =
        rf::testsupport::model_checkpoint_metadata(model, "native-training-test", weights.string());
    checkpoint.replace_entries(rf::testsupport::clone_normalized_model_state(model));
    rf::save_native_checkpoint(weights, checkpoint);
  }
  rf::test_support::write_class_descriptor_fixture(
      companion, {1, io::sha256_hex(io::sha256_file(weights)), layout});
  auto settings = contracts::default_gui_settings_state();
  auto& live = settings.workflows.live;
  auto& export_state = settings.workflows.export_state;
  live.model_source = export_state.model_source = contracts::ModelSelectionSource::Custom;
  live.request.weights_path = weights;
  live.request.class_layout_path = companion;
  export_state.class_layout_path = companion.string();
  export_state.weights_path = weights.string();
  live.request.preset_name = export_state.preset_name = config.preset_name;
  live.request.resolution = export_state.model_resolution = config.resolution;
  const auto original_settings = settings;
  ArtifactModelRuntime model;
  const auto acquire = [&](contracts::FeatureId workflow) {
    const auto input = Materializer::ModelInputFor(settings, workflow);
    REQUIRE(input);
    auto admission = model.Acquire(input->key, input->artifact, 0, {}, [](const auto&) {});
    REQUIRE(admission.evidence.proof);
    REQUIRE(admission.evidence.proof->Matches(weights, companion));
    admission.Accept(input->key, input->inspection_device);
    return std::pair{std::move(admission.selection), std::move(admission.evidence.proof)};
  };
  auto [live_selection, live_proof] = acquire(contracts::FeatureId::Live);
  auto [export_selection, export_proof] = acquire(contracts::FeatureId::Export);
  AdmittedModelArtifact source{
    Materializer::ModelArtifact(live_selection.key, live_selection.artifact), {live_proof}};
  const test::ScopedTestStream stream(0);
  const backend::ml::runtime::BorrowedCommandStream command{
    reinterpret_cast<std::uintptr_t>(stream.get()), true};
  std::vector<std::string> stages;
  auto stale = source;
  stale.installed.verify_sources = [](std::stop_token) {
    throw std::runtime_error("acquired external tensor changed");
  };
  CHECK_THROWS_WITH(ExportSystem::Prepare(stale, Kind::Weights, 0, command, {}),
                    "acquired external tensor changed");
  CHECK_THROWS_WITH(ExportSystem::Prepare(stale, Kind::Onnx, 0, command, {}),
                    "acquired external tensor changed");
  const auto bad_profile =
      rf::DeploymentBuild{.precision = rf::DeploymentPrecision::Float32, .maximum_batch_size = 3};
  CHECK_THROWS(ExportSystem::Prepare(source, Kind::Onnx, 0, command, {}, {}, bad_profile));
  const auto bad_calibration = rf::DeploymentBuild{.precision = rf::DeploymentPrecision::Float32,
                                                   .calibration = rf::DeploymentCalibration{}};
  CHECK_THROWS(ExportSystem::Prepare(source, Kind::Onnx, 0, command, {}, {}, bad_calibration));
  const auto floating = ExportSystem::Prepare(source, Kind::Onnx, 0, command, {});
  auto before_engine = floating;
  ++before_engine.request.resolution;
  CHECK_THROWS(ExportSystem::Prepare(before_engine, Kind::TensorRt, 0, command, {}));
  const auto engine =
      ExportSystem::Prepare(source, Kind::TensorRt, 0, command, {},
                            [&](const auto& progress) { stages.push_back(progress.status); });
  REQUIRE(stages == std::vector<std::string>{"Preparing ONNX", "Preparing TensorRT"});
  REQUIRE(engine.installed.proof->Matches(engine.request.tensorrt_path));
  CHECK(engine.original == live_proof);
  const auto onnx = ExportSystem::Prepare(source, Kind::Onnx, 0, command, {});
  REQUIRE(onnx.installed.proof->Matches(onnx.request.onnx_path));
  {
    // Require a fresh weights trace, then stop after the staged digest reaches the cache commit lock.
    const rf::DeploymentBuild float32{.precision = rf::DeploymentPrecision::Float32};
    const auto traced = ExportSystem::Prepare(source, Kind::Onnx, 0, command, {}, {}, float32);
    const auto directory = traced.request.onnx_path.parent_path();
    const auto integrity = directory / "integrity";
    const auto saved = root / "saved-trace-integrity";
    std::filesystem::rename(integrity, saved);
    const test::ScopedTestCleanup restore([&] { std::filesystem::rename(saved, integrity); });
    const auto lock_path = directory.string() + ".lock";
    const auto prepare = [&](std::stop_token stop) {
      (void)ExportSystem::Prepare(source, Kind::Onnx, 0, command, stop, {}, float32);
    };
    CHECK_THROWS_AS(
        test::cancel_at_file_lock(lock_path, prepare, test::LockRelease::AfterSettlement,
                                  "retire cancelled weights trace", 15s),
        services::ArtifactPreparationCancelled);
    traced.installed.proof->RequireUnchanged();
  }
  auto wrong_resolution = onnx;
  ++wrong_resolution.request.resolution;
  CHECK_THROWS(ExportSystem::Prepare(wrong_resolution, Kind::TensorRt, 0, command, {}));
  const DirectComputeConfiguration configuration{
    .execution = frameworks::gpu::test_support::selected_test_device(
        0, common::system::NumaTopology::Capture())};
  CudaExportRuntime exporter(configuration);
  auto run = Materializer::Export(settings, export_selection);
  REQUIRE(run);
  run->evidence.proof = export_proof;
  const auto native = ExportSystem::Prepare(source, Kind::Weights, 0, command, {});
  CHECK(native.installed.proof == source.installed.proof);
  CHECK(native.request.weights_path == weights);

  struct Formats {
    const char* directory;
    bool onnx, engine;
  };

  for (const auto& [directory, want_onnx, want_engine] :
       {Formats{"both", true, true}, Formats{"second", true, true},
        Formats{"onnx-only", true, false}, Formats{"engine-only", false, true}}) {
    auto operation = *run;
    operation.export_onnx = want_onnx;
    operation.build_tensorrt = want_engine;
    operation.output_directory = root / directory;
    std::vector<std::filesystem::path> published;
    REQUIRE(exporter.Run(operation, {}, {}, [&](const auto& path) { published.push_back(path); })
                .outcome == contracts::ComputeOperationOutcome::Succeeded);
    std::vector<std::filesystem::path> expected;
    for (const auto& [selected, proof] : {std::pair{want_onnx, onnx.installed.proof},
                                          std::pair{want_engine, engine.installed.proof}}) {
      const auto path = operation.output_directory / proof->artifact_path().filename();
      CHECK(std::filesystem::exists(path) == selected);
      CHECK(std::filesystem::exists(rf::class_companion_path(path)) ==
            (selected && proof->companion_digest().has_value()));
      if (!selected)
        continue;
      expected.push_back(path);
      CHECK_FALSE(std::filesystem::equivalent(path, proof->artifact_path()));
      CHECK(io::sha256_file(path) == proof->file()->sha256);
      CHECK(rf::ClassArtifactAdmission(path).output_contract() == proof->output_contract());
      proof->RequireUnchanged();
    }
    REQUIRE(published == expected);
  }
  // Hold RF-DETR admission after the cache winner is verified and settled.
  // The attempted bundle read triggers the concurrent change or stop.
  const auto during_cache_hit = [](const auto& path, auto&& start, auto&& change) {
    const auto selected_lock = rf::detail::class_artifact_lock(path);
    auto lock = rf::detail::lock_class_artifact(selected_lock, true, {}, true);
    const test::FileOpenWatch opened(selected_lock.path());
    auto worker = test::launch_async(start);
    const test::ScopedTestCleanup release([&] { lock.reset(); });
    opened.Await();
    change(worker);
    lock.reset();
    return worker.get();
  };
  // Acquire the user's exported ONNX and serialized engine through the Model owner.
  for (const auto& [input_kind, engine_kind] :
       {std::pair{contracts::ModelArtifactInputKind::Onnx, Kind::Onnx},
        std::pair{contracts::ModelArtifactInputKind::TensorRt, Kind::TensorRt}}) {
    auto key = live_selection.key;
    key.input = input_kind;
    key.class_layout_path.clear();
    const auto path = root / "both" / (engine_kind == Kind::Onnx ? "model.onnx" : "model.engine");
    auto acquired = model.Acquire(key, path, 0, {}, [](const auto&) {});
    const AdmittedModelArtifact custom{
      .request = Materializer::ModelArtifact(key, acquired.selection.artifact),
      .installed = acquired.evidence};
    const auto direct = ExportSystem::Prepare(custom, engine_kind, 0, command, {});
    CHECK(direct.installed.proof == custom.installed.proof);
    CHECK(direct.deployment == acquired.selection.deployment);
    if (engine_kind == Kind::Onnx) {
      REQUIRE(acquired.evidence.InspectedOnnxDeployment());
      CHECK(acquired.evidence.onnx_file_count() == 1);
      const auto converted = ExportSystem::Prepare(custom, Kind::TensorRt, 0, command, {});
      CHECK(converted.installed.proof->file()->snapshot ==
            engine.installed.proof->file()->snapshot);
      CHECK(converted.original == custom.installed.proof);
      const auto sidecar = root / "acquired-logits.bin";
      auto external = rf::test_support::prediction_image_fixture(root.path(), 1, sidecar);
      auto draft = settings;
      auto& export_draft = draft.workflows.export_state;
      export_draft.model_input = contracts::ModelArtifactInputKind::Onnx;
      export_draft.onnx_path = external.onnx_path.string();
      export_draft.class_layout_path.clear();
      export_draft.model_resolution = external.resolution;
      export_draft.deployment.precision = rf::DeploymentPrecision::Float32;
      export_draft.build_tensorrt = false;
      export_draft.simplify = false;
      const services::SettingsLocation location{(root / "external-settings.json").string()};
      // CLEANUP-IGNORE: Persisted-settings admission precedes different independent system constructions and observations.
      REQUIRE(services::SettingsStore::save(location.value(), draft, 1U).succeeded());
      SettingsSystem retained_settings;
      REQUIRE(retained_settings.Load(location).applied());
      std::array<std::promise<contracts::ModelUiState>, 2> settled;
      ModelSystem retained{
        retained_settings, [] { return std::make_unique<ArtifactModelRuntime>(); },
        [&](const ModelSystem::event_type& event) {
          if (const auto* changed = std::get_if<ModelChanged>(&event);
              changed && !changed->snapshot.active)
            settled.at(changed->snapshot.generation - 1U).set_value(changed->snapshot);
        }};
      const auto select = [&](std::size_t generation) {
        static_cast<void>(retained.Select({.workflow = contracts::FeatureId::Export}));
        const auto result =
            test::await_test_promise(settled.at(generation), "retained external ONNX selection");
        REQUIRE(result.terminal.outcome == contracts::ModelSelectionOutcome::Accepted);
        auto admission = retained.admission();
        REQUIRE(admission.selection == result.selection);
        REQUIRE(admission.evidence.InspectedOnnxDeployment());
        REQUIRE(admission.evidence.onnx_file_count() == 2);
        auto operation = Materializer::Export(draft, admission.selection);
        REQUIRE(operation);
        operation->evidence = std::move(admission.evidence);
        operation->output_directory = root / "external-export";
        return std::move(*operation);
      };
      const auto replace_tensor = [&] {
        const auto stage = root / "changed-logits.bin";
        std::filesystem::copy_file(sidecar, stage);
        std::filesystem::rename(stage, sidecar);
      };
      auto operation = select(0);
      unsigned acquisition_checks = 0, independent_checks = 0;
      operation.evidence.verify_sources = [&](std::stop_token) {
        ++acquisition_checks;
      };
      operation.evidence.RetainSource({{}, [&](std::stop_token) { ++independent_checks; }});
      const AdmittedModelArtifact acquired_external{.request = operation.onnx,
                                                    .installed = operation.evidence};
      auto same = ExportSystem::Prepare(acquired_external, Kind::Onnx, 0, command, {});
      same = ExportSystem::Prepare(same, Kind::Onnx, 0, command, {});
      REQUIRE(same.installed.proof == operation.evidence.proof);
      CHECK(same.installed.onnx_file_count() == 2);
      const auto prepared =
          ExportSystem::Prepare(same, Kind::Onnx, 0, command, {}, {}, operation.onnx.deployment);
      REQUIRE(prepared.installed.InspectedOnnxDeployment());
      CHECK(prepared.installed.onnx_file_count() == 3);
      acquisition_checks = independent_checks = 0;
      prepared.installed.RequireNamedSourcesUnchanged({});
      CHECK(acquisition_checks == 1);
      CHECK(independent_checks == 1);
      replace_tensor();
      CHECK_THROWS(ExportSystem::Prepare(same, Kind::Onnx, 0, command, {}));
      CHECK_THROWS(exporter.Run(operation, {}, {}));
      operation = select(1);
      CHECK_THROWS(same.installed.RetainSource(operation.evidence));
      const AdmittedModelArtifact fresh{.request = operation.onnx, .installed = operation.evidence};
      const auto cached =
          ExportSystem::Prepare(fresh, Kind::Onnx, 0, command, {}, {}, operation.onnx.deployment);
      CHECK_THROWS(during_cache_hit(
          cached.request.onnx_path, [&] { return exporter.Run(operation, {}, {}); },
          [&](auto&) { replace_tensor(); }));
      CHECK_THROWS(ExportSystem::Prepare(cached, Kind::Onnx, 0, command, {}));
      CHECK_FALSE(std::filesystem::exists(operation.output_directory / "model.onnx"));
    }
  }
  CHECK(settings == original_settings);
  run->output_directory = root / "second-format-failure";
  std::filesystem::create_directory(run->output_directory);
  const auto old_engine = run->output_directory / "model.engine";
  const auto old_companion = rf::class_companion_path(old_engine);
  test::write_text_file(old_engine, "previous engine");
  test::write_text_file(old_companion, "corrupt previous companion");
  const auto check_onnx_survivor = [&](const std::vector<std::filesystem::path>& published) {
    REQUIRE(published == std::vector<std::filesystem::path>{run->output_directory / "model.onnx"});
    CHECK(io::sha256_file(published.front()) == onnx.installed.proof->file()->sha256);
  };
  std::vector<std::filesystem::path> survivors;
  CHECK_THROWS(exporter.Run(*run, {}, {}, [&](const auto& path) { survivors.push_back(path); }));
  check_onnx_survivor(survivors);
  CHECK(test::read_text_file(old_engine) == "previous engine");
  CHECK(test::read_text_file(old_companion) == "corrupt previous companion");
  std::filesystem::remove(old_companion);
  std::filesystem::create_symlink(companion, old_companion);
  survivors.clear();
  const auto earlier_onnx = rf::ClassArtifactSnapshot::Read(run->output_directory / "model.onnx");
  CHECK_THROWS(exporter.Run(*run, {}, {}, [&](const auto& path) { survivors.push_back(path); }));
  REQUIRE(survivors.empty());
  CHECK(rf::ClassArtifactSnapshot::Read(run->output_directory / "model.onnx") == earlier_onnx);
  CHECK(test::read_text_file(old_engine) == "previous engine");
  CHECK(std::filesystem::is_symlink(old_companion));
  export_proof->RequireUnchanged();
  engine.installed.proof->RequireUnchanged();
  // Stop each production format while its verified cache hit awaits commit
  // settlement. Prior destinations and already delivered notifications survive.
  for (const auto& cached : {onnx, engine}) {
    std::stop_source cancel;
    const bool second = cached.installed.proof == engine.installed.proof;
    run->output_directory = root / (second ? "cancel-engine" : "cancel-onnx");
    const auto destination =
        run->output_directory / cached.installed.proof->artifact_path().filename();
    test::write_text_file(destination, "previous destination");
    std::vector<std::filesystem::path> delivered;
    const auto lock_path = cached.installed.proof->artifact_path().parent_path().string() + ".lock";
    auto owner = test::probe_file_lock(lock_path);
    REQUIRE(owner.available);
    const test::FileOpenWatch opened(lock_path);
    auto worker = test::launch_async([&] {
      return exporter.Run(*run, cancel.get_token(), {},
                          [&](const auto& path) { delivered.push_back(path); });
    });
    const test::ScopedTestCleanup settle([&] {
      cancel.request_stop();
      owner.descriptor = {};
    });
    opened.Await();
    cancel.request_stop();
    REQUIRE(test::await_test_future(worker, "cancelled Export cache wait", 15s).outcome ==
            contracts::ComputeOperationOutcome::Cancelled);
    CHECK(test::read_text_file(destination) == "previous destination");
    if (second) {
      check_onnx_survivor(delivered);
    } else
      CHECK(delivered.empty());
  }
  run->output_directory = root / "conflict";
  const auto conflict = run->output_directory / "model.onnx";
  CHECK_THROWS(during_cache_hit(
      onnx.request.onnx_path, [&] { return exporter.Run(*run, {}, {}); },
      [&](auto&) { test::write_text_file(conflict, "concurrent export"); }));
  std::string survivor;
  std::ifstream competing_output(conflict);
  REQUIRE(std::getline(competing_output, survivor));
  CHECK(survivor == "concurrent export");
  run->output_directory = root / "cancel-admission";
  std::stop_source cancelled_admission;
  std::vector<std::filesystem::path> delivered;
  const auto cancelled = during_cache_hit(
      onnx.request.onnx_path,
      [&] {
        return exporter.Run(*run, cancelled_admission.get_token(), {},
                            [&](const auto& path) { delivered.push_back(path); });
      },
      [&](auto& worker) {
        cancelled_admission.request_stop();
        REQUIRE(worker.wait_for(15s) == std::future_status::ready);
      });
  CHECK(cancelled.outcome == contracts::ComputeOperationOutcome::Cancelled);
  CHECK(delivered.empty());
  CHECK_FALSE(std::filesystem::exists(run->output_directory / "model.onnx"));
  run->output_directory = root / "failed-notification";
  std::stop_source coinciding_stop;
  CHECK_THROWS_WITH(exporter.Run(*run, coinciding_stop.get_token(), {},
                                 [&](const auto&) {
                                   coinciding_stop.request_stop();
                                   throw std::runtime_error("notification failed after commit");
                                 }),
                    "notification failed after commit");
  CHECK(io::sha256_file(run->output_directory / "model.onnx") ==
        onnx.installed.proof->file()->sha256);
  for (const auto& changed : {companion, weights}) {
    source.installed.proof = acquire(contracts::FeatureId::Live).second;
    CHECK_THROWS(during_cache_hit(
        onnx.request.onnx_path,
        [&] { return ExportSystem::Prepare(source, Kind::Onnx, 0, command, {}); },
        [&](auto&) {
          std::filesystem::last_write_time(changed, std::filesystem::last_write_time(changed) - 1s);
        }));
    CHECK_THROWS(ExportSystem::Prepare(source, Kind::Weights, 0, command, {}));
    CHECK_THROWS(ExportSystem::Prepare(engine, Kind::TensorRt, 0, command, {}));
  }
  exporter.Close();
}

TEST_CASE(
    "ArtifactStore verifies legacy directories and preparation invalidates the permission "
    "namespace for each descriptor position",
    "[controller][model][artifacts]") {
  enum class Descriptors {
    None,
    Automatic,
    Explicit,
    Both,
    Coincident
  };
  const auto descriptors =
      GENERATE(Descriptors::None, Descriptors::Automatic, Descriptors::Explicit, Descriptors::Both,
               Descriptors::Coincident);
  CAPTURE(descriptors);
  const test::ScopedTempDir root("engine-v1-reuse");
  const test::ScopedEnvironmentVariable repository("MMLTK_REPO_ROOT", root.path().string());
  const auto weights = root / "weights.pt";
  const auto companion = rf::class_companion_path(weights);
  test::write_text_file(weights, "old source bytes");
  const auto weights_sha = io::sha256_hex(io::sha256_file(weights));
  const auto layout =
      rf::native_training_class_layout(backend::data::catalog::ClassCatalog({"object"}));
  const auto encoded = rf::encode_class_descriptor({1, weights_sha, layout});
  rf::ModelArtifactRequest request{
    .weights_path = weights, .preset_name = "legacy", .resolution = 64};
  if (descriptors == Descriptors::Automatic || descriptors == Descriptors::Both ||
      descriptors == Descriptors::Coincident)
    test::write_text_file(companion, encoded);
  if (descriptors == Descriptors::Explicit || descriptors == Descriptors::Both) {
    request.class_layout_path = root / "selected.json";
    // Semantically equal descriptors have distinct raw-byte identities.
    test::write_text_file(request.class_layout_path, encoded + "\n");
  } else if (descriptors == Descriptors::Coincident)
    request.class_layout_path = companion;
  const std::string automatic_sha =
      std::filesystem::exists(companion) ? io::sha256_hex(io::sha256_file(companion)) : "";
  const std::string explicit_sha = request.class_layout_path.empty()
                                       ? ""
                                       : io::sha256_hex(io::sha256_file(request.class_layout_path));
  const auto key = "rfdetr-export-v1/" + weights_sha + "/legacy/64/" + automatic_sha + "/" +
                   explicit_sha + "/onnx/19/original";
  const auto directory = root / ".cache/mmltk/engines/onnx" /
                         io::sha256_hex(io::sha256_bytes(
                             {reinterpret_cast<const std::uint8_t*>(key.data()), key.size()}));
  std::filesystem::create_directories(directory);
  const auto legacy = directory / "model.onnx";
  const auto legacy_companion = rf::class_companion_path(legacy);
  test::write_text_file(legacy, "cached model");
  const auto sha = io::sha256_hex(io::sha256_file(legacy));
  const bool with_companion = descriptors != Descriptors::None;
  if (with_companion)
    rf::test_support::write_class_descriptor_fixture(legacy_companion, {1, sha, layout});
  const auto record =
      sha + "/" + (with_companion ? io::sha256_hex(io::sha256_file(legacy_companion)) : "-") + "\n";
  const auto manifest = directory / "integrity";
  test::write_text_file(manifest, record);
  const auto manifest_snapshot = io::FileSnapshot::Read(manifest);
  const auto bundle_snapshot = rf::ClassArtifactSnapshot::Read(legacy);
  const auto input =
      std::make_shared<const rf::ClassArtifactAdmission>(weights, request.class_layout_path);
  // A v1 hit in a read-only cache has no coordination inode to open or create.
  const auto parent = directory.parent_path();
  const auto permissions = std::filesystem::status(parent).permissions();
  std::filesystem::permissions(
      parent, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
  const test::ScopedTestCleanup restore([&] {
    std::error_code error;
    std::filesystem::permissions(parent, permissions, error);
  });
  // A real precision request must miss this old key, even when its cached bytes authenticate.
  CHECK_THROWS(ExportSystem::Prepare({request, input}, rf::InferenceArtifactKind::Onnx, 0, {}, {}));
  CHECK(rf::ClassArtifactSnapshot::Read(legacy) == bundle_snapshot);
  CHECK(io::FileSnapshot::Read(manifest) == manifest_snapshot);
  CHECK(test::read_text_file(manifest) == record);
  const auto cached = services::ArtifactStore{}.prepared_engine(
      key, rf::InferenceArtifactKind::Onnx, {},
      [](const auto&) { throw std::runtime_error("a valid v1 cache must be reused"); });
  auto selected = std::make_shared<const rf::ClassArtifactAdmission>(
      cached.file, cached.path, cached.companion, std::stop_token{});
  CHECK((selected->companion_descriptor() != nullptr) == with_companion);
  CHECK_FALSE(std::filesystem::exists(directory.string() + ".lock"));
  const auto replacement = root / "replacement.json";
  rf::test_support::write_class_descriptor_fixture(replacement, {1, sha, layout});
  std::filesystem::rename(replacement, legacy_companion);
  // Even an identical replacement, or the appearance of a formerly absent file, invalidates the proof.
  CHECK_THROWS(rf::ClassArtifactAdmission(cached.file, cached.path, cached.companion, {}));
  CHECK_THROWS(selected->RequireUnchanged());
  if (with_companion) {
    std::filesystem::remove(legacy_companion);
    CHECK_THROWS(rf::ClassArtifactAdmission(cached.file, cached.path, cached.companion, {}));
  }
  if (!request.class_layout_path.empty()) {
    test::write_text_file(request.class_layout_path, "invalid selected descriptor");
    CHECK_THROWS(rf::ClassArtifactAdmission(weights, request.class_layout_path));
    CHECK_THROWS(input->RequireUnchanged());
  }
}

TEST_CASE("CUDA export and validation preserve cancelled outcomes and prior artifacts",
          "[controller][compute][gpu]") {
  namespace controller = mmltk::controller;
  const test::ScopedTempDir root("compute-stopped-artifact");
  const auto output = root / "model.output";
  const auto layout =
      rf::native_training_class_layout(mmltk::backend::data::catalog::ClassCatalog({"cat"}));
  const rf::test_support::ClassArtifactFixture bundle(output, "completed artifact", layout);
  const controller::DirectComputeConfiguration configuration{
    .execution = mmltk::frameworks::gpu::test_support::selected_test_device(
        0, mmltk::common::system::NumaTopology::Capture())};
  controller::CudaExportRuntime exporter(configuration);
  controller::CudaValidationRuntime validator(configuration);
  std::stop_source stop;
  stop.request_stop();
  controller::ExportRunRequest onnx{
    .output_directory = root.path(), .export_onnx = true, .build_tensorrt = false};
  onnx.onnx.weights_path = root / "not-opened.pt";
  std::size_t publications = 0U;
  const ComputeArtifactSink published = [&](const std::filesystem::path&) {
    ++publications;
  };
  CHECK(exporter.Run(onnx, stop.get_token(), {}, published).outcome ==
        controller::contracts::ComputeOperationOutcome::Cancelled);
  auto engine = onnx;
  engine.export_onnx = false;
  engine.build_tensorrt = true;
  CHECK(exporter.Run(engine, stop.get_token(), {}, published).outcome ==
        controller::contracts::ComputeOperationOutcome::Cancelled);
  rf::ValidateRequest validation;
  validation.onnx_path = root / "not-opened.onnx";
  validation.save_engine_path = output;
  validation.compiled_path = root / "not-opened.bin";
  validation.eval_order = "tensorrt";
  CHECK(validator.Run(validation, stop.get_token(), {}, {}).terminal.outcome ==
        controller::contracts::ComputeOperationOutcome::Cancelled);
  CHECK(publications == 0U);
  bundle.CheckPreserved();
}
}  // namespace
}  // namespace mmltk::controller

namespace mmltk::controller {
namespace {
class CapturedOutputValidation final : public ValidationRuntime {
public:
  CapturedOutputValidation(std::promise<std::filesystem::path>& admitted,
                           std::shared_ptr<test::StopGate> gate)
      : admitted_(admitted), gate_(std::move(gate)) {}

  ValidationRuntimeResult Run(rf::ValidateRequest request, std::stop_token stop,
                              const ComputeProgressSink&, const rf::ValidationDelivery&,
                              std::uint64_t) override {
    admitted_.set_value(request.report_json_path);
    static_cast<void>(gate_->Wait(stop));
    return {.terminal =
                contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled)};
  }

private:
  std::promise<std::filesystem::path>& admitted_;
  std::shared_ptr<test::StopGate> gate_;
};

TEST_CASE(
    "validation reserves after admission and retains the captured directory through settings edits "
    "and cancellation",
    "[controller][systems][output]") {
  PreparedModelFixture fixture{"validation-output-capture", contracts::FeatureId::Validate};
  auto [settings, dataset, model] = fixture.systems;
  const auto initial = settings.snapshot().settings_state.workflows.validate.output.directory;
  CHECK_FALSE(std::filesystem::exists(initial));
  std::promise<std::filesystem::path> admitted;
  std::promise<void> settled;
  auto gate = std::make_shared<test::StopGate>();
  ValidationSystem validation{settings,
                              dataset,
                              model,
                              [&](DirectComputeConfiguration) {
                                return std::make_unique<CapturedOutputValidation>(admitted, gate);
                              },
                              [&](ValidationSystem::event_type event) {
                                if (const auto* changed = std::get_if<ValidationChanged>(&event);
                                    changed && !changed->snapshot.operation.active)
                                  test::release_test_promise(settled);
                              },
                              [](int, int) { return DirectComputeConfiguration{}; }};
  // CLEANUP-IGNORE: The match only spans an operation start and future binding from unrelated validation and export workflows.
  static_cast<void>(validation.Start({}));
  auto future = admitted.get_future();
  const auto report = test::await_test_future(future, "admitted validation output");
  CHECK(report.parent_path() == std::filesystem::absolute(initial));
  CHECK(validation.snapshot().operation.output.directory == report.parent_path().string());
  const auto later = (fixture.root / "later").string();
  contracts::SettingsUpdateRequest edit;
  edit.updates.push_back({.path = "workflows.validate.output.directory",
                          .value = mmltk::frameworks::serialization::wire::FlatValue::text(
                                       later, mmltk::frameworks::reflection::kMaximumPathBytes)
                                       .value()});
  static_cast<void>(settings.Update(std::move(edit)));
  static_cast<void>(validation.Stop());
  test::await_test_promise(settled, "validation cancellation");
  CHECK_FALSE(std::filesystem::exists(later));
  CHECK(validation.snapshot().operation.output.directory == report.parent_path().string());
  CHECK(validation.snapshot().operation.terminal.output.empty());
  CHECK(validation.snapshot().operation.terminal.valid_worker_terminal());
  CHECK(settings.snapshot().settings_state.workflows.validate.output.directory == later);
}
}  // namespace
}  // namespace mmltk::controller

namespace mmltk::controller {
namespace {
class PublishedThenFailedExport final : public ExportRuntime {
public:
  contracts::ComputeTerminal Run(ExportRunRequest request, std::stop_token,
                                 const ComputeProgressSink&, const ComputeArtifactSink& published,
                                 std::uint64_t) override {
    const auto path = request.output_directory / "model.onnx";
    std::ofstream(path) << "completed fixture artifact";
    published(path);
    return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Failed, 0U, 0U, {},
                                            "failure after publication");
  }
};

TEST_CASE("export keeps committed artifacts visible when later settlement fails",
          "[controller][systems][output]") {
  PreparedModelFixture fixture{"export-published-output", contracts::FeatureId::Export};
  auto [settings, dataset, model] = fixture.systems;
  std::promise<contracts::ComputeUiState> settled;
  ExportSystem exporter{
    settings, model,
    [](DirectComputeConfiguration) { return std::make_unique<PublishedThenFailedExport>(); },
    [&](ComputeSystemEvent event) {
      if (const auto* changed = std::get_if<ComputeChanged>(&event);
          changed && !changed->snapshot.active)
        settled.set_value(changed->snapshot);
    },
    [](int, int) { return DirectComputeConfiguration{}; }};
  // CLEANUP-IGNORE: The match only spans an operation start and future binding from unrelated validation and export workflows.
  static_cast<void>(exporter.Start({}));
  auto future = settled.get_future();
  const auto result = test::await_test_future(future, "export output settlement");
  CHECK(result.terminal.outcome == contracts::ComputeOperationOutcome::Failed);
  CHECK(result.terminal.valid_worker_terminal());
  CHECK(result.terminal.output.empty());
  REQUIRE(result.output.artifacts.size() == 1U);
  CHECK(result.output.artifacts.front() ==
        std::filesystem::path(result.output.directory) / "model.onnx");
  CHECK(std::filesystem::is_regular_file(result.output.artifacts.front()));
  CHECK(settings.snapshot().settings_state.workflows.export_state.output.directory ==
        (fixture.root / "export").string());
}
}  // namespace
}  // namespace mmltk::controller

namespace mmltk::controller {
namespace {
class CancelBeforePublicationExport final : public ExportRuntime {
public:
  explicit CancelBeforePublicationExport(std::promise<void>& started) : started_(started) {}

  contracts::ComputeTerminal Run(ExportRunRequest, std::stop_token stop, const ComputeProgressSink&,
                                 const ComputeArtifactSink&, std::uint64_t) override {
    started_.set_value();
    test::StopGate gate;
    static_cast<void>(gate.Wait(stop));
    return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
  }

private:
  std::promise<void>& started_;
};

TEST_CASE("export stopped during native work does not advertise an uncommitted artifact",
          "[controller][systems][output]") {
  PreparedModelFixture fixture{"export-unpublished-output", contracts::FeatureId::Export};
  auto [settings, dataset, model] = fixture.systems;
  std::promise<void> started;
  std::promise<contracts::ComputeUiState> settled;
  ExportSystem exporter{settings, model,
                        [&](DirectComputeConfiguration) {
                          return std::make_unique<CancelBeforePublicationExport>(started);
                        },
                        [&](ComputeSystemEvent event) {
                          if (const auto* changed = std::get_if<ComputeChanged>(&event);
                              changed && !changed->snapshot.active)
                            settled.set_value(changed->snapshot);
                        },
                        [](int, int) { return DirectComputeConfiguration{}; }};
  static_cast<void>(exporter.Start({}));
  test::await_test_promise(started, "export native work started");
  static_cast<void>(exporter.Stop());
  auto future = settled.get_future();
  const auto result = test::await_test_future(future, "cancelled export");
  CHECK(result.terminal.outcome == contracts::ComputeOperationOutcome::Cancelled);
  CHECK(result.terminal.valid_worker_terminal());
  CHECK(result.output.artifacts.empty());
  CHECK_FALSE(
      std::filesystem::exists(std::filesystem::path(result.output.directory) / "model.onnx"));
}
}  // namespace
}  // namespace mmltk::controller

namespace mmltk::controller {
namespace {
TEST_CASE("export dependency chain publishes selected formats and settles temporary companions",
          "[controller][systems][export]") {
  enum class Interruption {
    None,
    BeforeOnnx,
    DuringOnnx,
    BetweenStages,
    DuringEngine,
    FailedOnnx,
    FailedOnnxAfterPublish,
    FailedEngine,
    FailedEngineAfterPublish
  };
  for (const bool save_onnx : {false, true}) {
    for (const bool save_engine : {false, true}) {
      for (const auto interruption :
           {Interruption::None, Interruption::BeforeOnnx, Interruption::DuringOnnx,
            Interruption::BetweenStages, Interruption::DuringEngine, Interruption::FailedOnnx,
            Interruption::FailedOnnxAfterPublish, Interruption::FailedEngine,
            Interruption::FailedEngineAfterPublish}) {
        CAPTURE(save_onnx, save_engine, interruption);
        test::ScopedTempDir root{"export-chain"};
        ExportRunRequest request{
          .output_directory = root.path(), .export_onnx = save_onnx, .build_tensorrt = save_engine};
        request.onnx.deployment.precision = rf::DeploymentPrecision::Float32;
        request.onnx.weights_path = root / "source.pt";
        request.onnx.class_layout_path = root / "source.classes.json";
        request.onnx.opset_version = 19;
        request.onnx.simplify = true;
        std::stop_source stop;
        unsigned onnx_calls = 0U, engine_calls = 0U;
        std::filesystem::path intermediate;
        std::vector<std::filesystem::path> published;
        std::vector<contracts::ComputeProgress> stages;
        const auto export_onnx = [&](const auto& onnx, const ComputeArtifactSink& committed) {
          ++onnx_calls;
          CHECK(onnx.weights_path == request.onnx.weights_path);
          CHECK(onnx.class_layout_path == request.onnx.class_layout_path);
          CHECK(onnx.opset_version == 19);
          CHECK(onnx.simplify);
          intermediate = onnx.output_path;
          if (interruption == Interruption::DuringOnnx) {
            stop.request_stop();
            return;
          }
          if (interruption == Interruption::FailedOnnx)
            throw std::runtime_error("ONNX fixture failure");
          std::ofstream(onnx.output_path) << "ONNX";
          std::ofstream(onnx.output_path.string() + ".classes.json") << "class facts";
          committed(onnx.output_path);
          if (interruption == Interruption::FailedOnnxAfterPublish)
            throw std::runtime_error("ONNX close failure");
          if (interruption == Interruption::BetweenStages)
            stop.request_stop();
        };
        const auto build = [&](const auto& engine, const ComputeArtifactSink& committed) {
          ++engine_calls;
          CHECK(engine.onnx_path == intermediate);
          CHECK(engine.weights_path.empty());
          CHECK(engine.class_layout_path.empty());
          CHECK(engine.as_supplied);
          CHECK_FALSE(engine.deployment.calibration);
          CHECK(engine.deployment.batch_size == request.onnx.deployment.batch_size);
          CHECK(engine.deployment.maximum_batch_size == request.onnx.deployment.maximum_batch_size);
          CHECK(std::filesystem::exists(engine.onnx_path));
          CHECK(std::filesystem::exists(engine.onnx_path.string() + ".classes.json"));
          if (interruption == Interruption::DuringEngine) {
            stop.request_stop();
            return;
          }
          if (interruption == Interruption::FailedEngine)
            throw std::runtime_error("engine fixture failure");
          std::ofstream(engine.output_path) << "engine";
          committed(engine.output_path);
          if (interruption == Interruption::FailedEngineAfterPublish)
            throw std::runtime_error("engine close failure");
        };
        const auto progress = [&](const contracts::ComputeProgress& value) {
          CHECK(value.valid());
          CHECK((stages.empty() || value.sequence > stages.back().sequence));
          stages.push_back(value);
          if (interruption == Interruption::BeforeOnnx)
            stop.request_stop();
        };
        const auto run = [&] {
          return execute_export_run(
              request, stop.get_token(), progress,
              [&](const auto& path) { published.push_back(path); }, export_onnx, build);
        };
        const bool invalid = !save_onnx && !save_engine;
        const bool failing =
            interruption == Interruption::FailedOnnx ||
            interruption == Interruption::FailedOnnxAfterPublish ||
            (save_engine && (interruption == Interruption::FailedEngine ||
                             interruption == Interruption::FailedEngineAfterPublish));
        if (invalid || failing) {
          CHECK_THROWS(run());
        } else {
          const auto result = run();
          CHECK(result.valid_worker_terminal());
          const bool cancelled = interruption == Interruption::BeforeOnnx ||
                                 interruption == Interruption::DuringOnnx ||
                                 interruption == Interruption::BetweenStages ||
                                 (save_engine && interruption == Interruption::DuringEngine);
          CHECK(result.outcome == (cancelled ? contracts::ComputeOperationOutcome::Cancelled
                                             : contracts::ComputeOperationOutcome::Succeeded));
        }
        CHECK(onnx_calls == (invalid || interruption == Interruption::BeforeOnnx ? 0U : 1U));
        const bool reached_engine = !invalid && save_engine &&
                                    interruption != Interruption::BeforeOnnx &&
                                    interruption != Interruption::DuringOnnx &&
                                    interruption != Interruption::BetweenStages &&
                                    interruption != Interruption::FailedOnnx &&
                                    interruption != Interruption::FailedOnnxAfterPublish;
        CHECK(engine_calls == (reached_engine ? 1U : 0U));
        if (!save_onnx && !intermediate.empty())
          CHECK_FALSE(std::filesystem::exists(intermediate.parent_path()));
        for (const auto& path : published) {
          CHECK(path.parent_path() == root.path());
          CHECK(std::filesystem::is_regular_file(path));
        }
        const bool onnx_completed = !invalid && interruption != Interruption::BeforeOnnx &&
                                    interruption != Interruption::DuringOnnx &&
                                    interruption != Interruption::FailedOnnx;
        const bool engine_completed = reached_engine &&
                                      interruption != Interruption::DuringEngine &&
                                      interruption != Interruption::FailedEngine;
        CHECK(published.size() == static_cast<std::size_t>(save_onnx && onnx_completed) +
                                      static_cast<std::size_t>(engine_completed));
      }
    }
  }
}

TEST_CASE("export rejects empty format selection before native preparation or output reservation",
          "[controller][systems][export]") {
  test::ScopedTempDir root{"export-empty-formats"};
  // CLEANUP-IGNORE: Application fixture construction and systems access already have one owner; each scenario configures distinct downstream behavior.
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model] = fixture.systems();
  const auto generation = model.snapshot().generation;
  const std::array changes{
    contracts::SettingsValueUpdate{
      .path = "workflows.export_state.export_onnx",
      .value = mmltk::frameworks::serialization::wire::FlatValue{false}},
    contracts::SettingsValueUpdate{
      .path = "workflows.export_state.build_tensorrt",
      .value = mmltk::frameworks::serialization::wire::FlatValue{false}},
  };
  contracts::SettingsUpdateRequest update;
  for (const auto& change : changes)
    update.updates.push_back(change);
  static_cast<void>(settings.Update(std::move(update)));
  CHECK_THROWS_AS(model.Select({.workflow = contracts::FeatureId::Export}),
                  contracts::InvalidIntentError);
  unsigned runtime_creations = 0U;
  ExportSystem exporter{settings,
                        model,
                        [&](DirectComputeConfiguration) -> std::unique_ptr<ExportRuntime> {
                          ++runtime_creations;
                          return {};
                        },
                        {},
                        [](int, int) { return DirectComputeConfiguration{}; }};
  CHECK_THROWS_AS(exporter.Start({}), contracts::InvalidIntentError);
  CHECK(runtime_creations == 0U);
  CHECK(exporter.snapshot().generation_frontier == 0U);
  CHECK(model.snapshot().generation == generation);
  CHECK_FALSE(std::filesystem::exists(root / "export"));
}
}  // namespace
}  // namespace mmltk::controller
