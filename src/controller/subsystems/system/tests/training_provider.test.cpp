#include "test_support/async/async_test_utils.hpp"
#include "test_support/console_output.h"
#include "application_data_test_support.h"
#include "test_support/filesystem_test_utils.hpp"
#include "controller/subsystems/train/training_system.h"
#include "controller/services/settings/settings_system.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "frameworks/serialization/reflected_json.h"
#include "common/system/tests/numa_topology_test_support.h"
#include "common/system/tests/denied_syscall.h"
#include "frameworks/reflection/record_projection.h"
#include "frameworks/reflection/field_policy.h"
#include "pch_linux.h"
#include "pch_std.h"
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
using namespace mmltk::controller::test_support;

namespace mmltk::controller {
namespace {
namespace test = mmltk::testsupport;
namespace rf = mmltk::backend::models::rfdetr;
using std::chrono_literals::operator""s;

[[nodiscard]] mmltk::common::system::ExecutionPolicyRequest inspection_policy() {
  using namespace mmltk::common::system;
  const auto selected =
      mmltk::common::system::test_support::first_permitted_cpu(NumaTopology::Capture());
  return {{selected.cpu}, "train-inspect", 0, selected.node, -10, true};
}

[[nodiscard]] contracts::ProviderOffer provider_offer() {
  return {.offer_id = 17,
          .gpu_name = "A100",
          .gpu_count = 4,
          .gpu_ram_gib = 80.0,
          .hourly_price = 1.0,
          .reliability = 0.99,
          .location = "US",
          .family = contracts::ProviderGpuFamily::A100};
}

class FakeTrainingRuntime final : public TrainingRuntime {
public:
  using Inspection =
      std::function<rf::TrainingCheckpointAdmission(const std::filesystem::path&, std::stop_token)>;

  FakeTrainingRuntime(std::shared_ptr<test::StopGate> gate, const bool fail,
                      const bool inconclusive = false, Inspection inspection = {})
      : gate_(std::move(gate)),
        fail_(fail),
        inconclusive_(inconclusive),
        inspection_(std::move(inspection)) {}

  rf::TrainingCheckpointAdmission InspectCheckpoint(const std::filesystem::path& path,
                                                    std::stop_token stop) override {
    return inspection_ ? inspection_(path, stop) : TrainingRuntime::InspectCheckpoint(path, stop);
  }

  contracts::ComputeTerminal Train(
      rf::TrainRequest request, const std::stop_token stop,
      const std::function<void(const services::TrainProcessProgress&)>& progress,
      std::uint64_t) override {
    if (publish)
      publish(request, progress);
    else
      progress(
          {.progress =
               fail_ ? contracts::ComputeProgress{.sequence = 0U,
                                                  .status = std::string(
                                                      contracts::kComputeStatusCapacity + 1U, 'x')}
                     : contracts::ComputeProgress{
                         .sequence = 1U, .completed = 1U, .total = 1U, .status = "trained"}});
    if (!gate_->Wait(stop))
      return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
    if (fail_)
      return {.outcome = static_cast<contracts::ComputeOperationOutcome>(255U),
              .output = std::string(contracts::kComputePathCapacity + 1U, 'x'),
              .detail = {}};
    return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Succeeded);
  }

  std::function<void(const rf::TrainRequest&,
                     const std::function<void(const services::TrainProcessProgress&)>&)>
      publish;

  contracts::ProviderQueryResult Query(const contracts::ProviderPreferences&,
                                       const std::stop_token stop) override {
    if (!gate_->Wait(stop))
      return {.outcome = contracts::ProviderQueryOutcome::Cancelled};
    if (fail_)
      return {
        .outcome = static_cast<contracts::ProviderQueryOutcome>(255U),
        .offers = std::vector<contracts::ProviderOffer>(contracts::kProviderOfferCapacity + 1U),
        .detail = std::string(contracts::kProviderDetailCapacity + 1U, 'x')};
    return {.outcome = contracts::ProviderQueryOutcome::Succeeded, .offers = {provider_offer()}};
  }

  std::function<void(std::string_view)> on_mutate;
  std::function<void(const services::VastReconciliationRequest&)> on_reconcile;

  contracts::ProviderEffectResult Mutate(contracts::ProviderMutation,
                                         const contracts::ProviderPreferences&,
                                         contracts::ProviderOfferIdentity, int,
                                         std::string_view token, std::stop_token) override {
    if (on_mutate)
      on_mutate(token);
    if (inconclusive_)
      return contracts::provider_effect_inconclusive("provider result is unknown");
    return {.disposition = contracts::ProviderReconciliationDisposition::Applied,
            .instance_id = 41};
  }

  contracts::ProviderEffectResult Reconcile(const services::VastReconciliationRequest& request,
                                            std::stop_token) override {
    if (on_reconcile)
      on_reconcile(request);
    return {.disposition = contracts::ProviderReconciliationDisposition::Applied,
            .instance_id = 41};
  }

private:
  std::shared_ptr<test::StopGate> gate_;
  bool fail_ = false;
  bool inconclusive_ = false;
  Inspection inspection_;
};

auto prepare_local_training(ApplicationDataFixture& fixture, bool released = false) {
  auto systems = fixture.PrepareModel();
  return std::tuple_cat(systems, std::tuple{std::make_shared<test::StopGate>(released)});
}

[[nodiscard]] TrainingSystem::RuntimeFactory reconstructing_training_runtime(
    std::shared_ptr<test::StopGate>& gate, std::atomic_size_t& constructions) {
  return [&gate, &constructions] {
    const bool fail = constructions++ == 0U;
    return std::make_unique<FakeTrainingRuntime>(gate, fail);
  };
}

struct QueryCancellationProbe final {
  std::promise<std::stop_token> started;
  std::promise<void> cancellation_observed;
  std::promise<void> release;
  std::shared_future<void> released = release.get_future().share();
};

class BlockingCancellationTrainingRuntime final : public TrainingRuntime {
public:
  explicit BlockingCancellationTrainingRuntime(std::shared_ptr<QueryCancellationProbe> probe)
      : probe_(std::move(probe)) {}

  contracts::ComputeTerminal Train(
      rf::TrainRequest, std::stop_token,
      const std::function<void(const services::TrainProcessProgress&)>&, std::uint64_t) override {
    return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Succeeded);
  }

  contracts::ProviderQueryResult Query(const contracts::ProviderPreferences&,
                                       const std::stop_token stop) override {
    probe_->started.set_value(stop);
    std::mutex mutex;
    std::condition_variable_any condition;
    std::unique_lock lock(mutex);
    static_cast<void>(condition.wait(lock, stop, [] { return false; }));
    probe_->cancellation_observed.set_value();
    probe_->released.wait();
    return {.outcome = contracts::ProviderQueryOutcome::Cancelled};
  }

  contracts::ProviderEffectResult Mutate(contracts::ProviderMutation,
                                         const contracts::ProviderPreferences&,
                                         contracts::ProviderOfferIdentity, int, std::string_view,
                                         std::stop_token) override {
    return contracts::provider_effect_not_applied("unused");
  }

  contracts::ProviderEffectResult Reconcile(const services::VastReconciliationRequest&,
                                            std::stop_token) override {
    return contracts::provider_effect_not_applied("unused");
  }

private:
  std::shared_ptr<QueryCancellationProbe> probe_;
};  // CLEANUP-IGNORE: Diagnostic compiler and blocking training runtime are separate typed dependency fakes.

class BlockingRemoteRuntime final : public TrainingRuntime {
public:
  explicit BlockingRemoteRuntime(std::shared_ptr<test::StopGate> remote_gate)
      : remote_gate_(std::move(remote_gate)) {}

  contracts::ComputeTerminal Train(
      rf::TrainRequest, std::stop_token,
      const std::function<void(const services::TrainProcessProgress&)>&, std::uint64_t) override {
    return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Succeeded);
  }

  contracts::ProviderQueryResult Query(const contracts::ProviderPreferences&,
                                       std::stop_token) override {
    return {.outcome = contracts::ProviderQueryOutcome::Succeeded, .offers = {provider_offer()}};
  }

  contracts::ProviderEffectResult Mutate(contracts::ProviderMutation,
                                         const contracts::ProviderPreferences&,
                                         contracts::ProviderOfferIdentity, int, std::string_view,
                                         const std::stop_token stop) override {
    const bool released = remote_gate_->Wait(stop);
    if (!released || stop.stop_requested())
      return contracts::provider_effect_not_applied("remote effect cancelled", true);
    return {.disposition = contracts::ProviderReconciliationDisposition::Applied,
            .instance_id = 41};
  }

  contracts::ProviderEffectResult Reconcile(const services::VastReconciliationRequest&,
                                            std::stop_token) override {
    return {.disposition = contracts::ProviderReconciliationDisposition::Applied,
            .instance_id = 41};
  }

private:
  std::shared_ptr<test::StopGate> remote_gate_;
};

TEST_CASE("checkpoint inspection replaces bounded worker work and guards cached file identity",
          "[controller][systems][training]") {
  test::ScopedTempDir root{"training-inspection"};
  // CLEANUP-IGNORE: Application fixture construction and systems access already have one owner; each scenario configures distinct downstream behavior.
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model] = fixture.systems();
  const auto blocked = root / "blocked.pt";
  const auto ready = settings.snapshot().settings_state.workflows.train.request.weights_path;
  std::ofstream(blocked) << "fixture";
  std::ofstream(ready) << "fixture";
  std::promise<void> entered, cancelled;
  std::promise<rf::TrainingCheckpointInspection> completed, failed;
  const auto ingress = std::this_thread::get_id();
  const auto policy = inspection_policy();
  std::atomic_bool worker_owned = false;
  std::atomic_bool placement_verified = false;
  // CLEANUP-IGNORE: The settings snapshot and selected output are explicit inputs to separate checkpoint inspection and exact-resume tests.
  auto configuration = settings.snapshot().settings_state.workflows.train.request;
  configuration.output_dir = root / "saved-training-run";
  configuration.epochs = 7;
  const auto selected_output = settings.snapshot().settings_state.workflows.train.output.directory;
  auto inspect = [&](const std::filesystem::path& path, std::stop_token stop) {
    worker_owned = std::this_thread::get_id() != ingress;
    const auto placement = mmltk::common::system::capture_execution_policy_snapshot();
    placement_verified =
        placement.affinity == policy.cpu_affinity && placement.numa_node == policy.numa_node &&
        placement.nice_value <= policy.target_nice && placement.scheduler_policy == SCHED_OTHER &&
        placement.io_class == IOPRIO_CLASS_BE && placement.io_priority_data == 0 &&
        placement.thread_name == policy.thread_name;
    if (path == blocked) {
      entered.set_value();
      test::StopGate gate;
      (void)gate.Wait(stop);
      cancelled.set_value();
    }
    rf::TrainingCheckpoint checkpoint;
    checkpoint.path = path;
    checkpoint.resumable = true;
    checkpoint.transferable = true;
    checkpoint.session_id = "saved";
    checkpoint.configuration = configuration;
    return rf::TrainingCheckpointAdmission(std::move(checkpoint),
                                           mmltk::common::io::FileSnapshot::Read(path));
  };
  TrainingSystem training{
    settings,
    dataset,
    model,
    policy,
    [&] {
      return std::make_unique<FakeTrainingRuntime>(std::make_shared<test::StopGate>(), false, false,
                                                   inspect);
    },
    [&](TrainingSystem::event_type event) {
      if (const auto* changed = std::get_if<TrainingInspectionChanged>(&event)) {
        if (changed->inspection.status == rf::TrainingInspectionStatus::Ready)
          completed.set_value(changed->inspection);
        if (changed->inspection.status == rf::TrainingInspectionStatus::Failed)
          failed.set_value(changed->inspection);
      }
    }};
  const auto first = training.InspectCheckpoint({blocked});
  CHECK(first.status == rf::TrainingInspectionStatus::Running);
  test::await_test_promise(entered, "inspection started");
  const auto edit_timing = GENERATE(0, 1, 2);
  const auto extend = [&] {
    contracts::SettingsUpdateRequest edit;
    edit.updates.push_back({"workflows.train.request.epochs",
                            frameworks::serialization::wire::FlatValue{std::int64_t{11}}});
    (void)settings.Update(std::move(edit));
  };
  if (edit_timing == 1)
    extend();
  const auto second = training.InspectCheckpoint({ready});
  CHECK(second.generation > first.generation);
  test::await_test_promise(cancelled, "replaced inspection cancelled");
  const auto terminal = test::await_test_promise(completed, "replacement inspection");
  CHECK(worker_owned.load());
  CHECK(placement_verified.load());
  CHECK(terminal.generation == second.generation);
  REQUIRE(terminal.checkpoint);
  CHECK(terminal.path == ready);
  CHECK(terminal.checkpoint->resumable);
  CHECK(terminal.checkpoint->transferable);
  CHECK(terminal.checkpoint->session_id == "saved");
  if (edit_timing == 2)
    extend();
  const auto restored = training.PrepareResume({ready});
  CHECK(restored.path == terminal.checkpoint->path);
  CHECK(restored.session_id == terminal.checkpoint->session_id);
  CHECK(restored.resumable);
  CHECK_FALSE(restored.transferable);
  CHECK(training.snapshot().inspection == terminal);
  const auto restored_settings = settings.snapshot();
  CHECK(restored_settings.settings_state.workflows.train.request.epochs ==
        (edit_timing == 0 ? 7 : 11));
  CHECK(restored_settings.settings_state.workflows.train.output.directory == selected_output);
  std::ofstream(ready, std::ios::app) << "replacement";
  CHECK_THROWS(training.PrepareResume({ready}));
  const auto missing = root / "missing.pt";
  const auto unavailable = training.InspectCheckpoint({missing});
  const auto failure = test::await_test_promise(failed, "missing checkpoint inspection");
  CHECK(failure.generation == unavailable.generation);
  CHECK_FALSE(failure.checkpoint);
  CHECK_FALSE(failure.error.empty());
  CHECK_THROWS(training.PrepareResume({missing}));
  CHECK(training.CancelCheckpointInspection().status == rf::TrainingInspectionStatus::Cancelled);
  entered = std::promise<void>{};
  cancelled = std::promise<void>{};
  (void)training.InspectCheckpoint({blocked});
  test::await_test_promise(entered, "shutdown inspection started");
  training.Shutdown();
  test::await_test_promise(cancelled, "shutdown joined inspection");
}

TEST_CASE("checkpoint capability projects native path resumability and initialization lineage",
          "[controller][systems][training][reflection]") {
  namespace reflection = mmltk::frameworks::reflection;
  rf::TrainingCheckpoint checkpoint;
  checkpoint.path = "/saved/checkpoint.pt";
  checkpoint.resumable = true;
  checkpoint.transferable = true;
  checkpoint.session_id = "saved";
  checkpoint.resume_error = "inspection detail";
  checkpoint.configuration.emplace();
  checkpoint.attempt_id = "native-only-attempt";
  checkpoint.encoder_pretraining = rf::EncoderPretrainingProvenance{
    "capability.fixture", std::string(40, 'a'), std::string(64, 'b'), 2};
  checkpoint.class_layout = rf::unresolved_class_layout(2);
  const auto capability = reflection::project_record<rf::TrainingCheckpointCapability>(checkpoint);
  CHECK(capability.path == checkpoint.path);
  CHECK(capability.resumable);
  CHECK(capability.transferable);
  CHECK(capability.encoder_pretraining == checkpoint.encoder_pretraining);
  CHECK(capability.resume_error == checkpoint.resume_error);
  CHECK(capability.session_id == checkpoint.session_id);
  std::size_t fields = 0;
  reflection::visit_record_fields<rf::TrainingCheckpointCapability>([&]<class Field>(const auto&) {
    constexpr auto name = reflection::materialized_member_name<Field::pointer>();
    STATIC_REQUIRE((name == "path" || name == "resumable" || name == "transferable" ||
                    name == "encoder_pretraining" || name == "resume_error" ||
                    name == "session_id"));
    ++fields;
  });
  CHECK(fields == 6);
}

TEST_CASE("Resume reuses exact admitted checkpoint evidence across preparation and launch",
          "[controller][systems][training][local]") {
  namespace io = mmltk::common::io;
  const auto mutation = GENERATE(0, 1, 2, 3, 4, 5, 6);
  const bool before_start = GENERATE(false, true);
  test::ScopedTempDir root{"training-resume-admission"};
  ApplicationDataFixture fixture{root.path()};
  auto [settings, unused_dataset, model] = fixture.systems();
  REQUIRE_FALSE(model.selection().valid());
  contracts::SettingsUpdateRequest manual;
  manual.updates = {
    {.path = "workflows.train.output.automatic",
     .value = mmltk::frameworks::serialization::wire::FlatValue{false}},
    {.path = "workflows.train.output.directory",
     .value = mmltk::frameworks::serialization::wire::FlatValue::text(
                  (root / "output").string(), mmltk::frameworks::reflection::kMaximumPathBytes)
                  .value()},
  };
  (void)settings.Update(std::move(manual));
  // CLEANUP-IGNORE: The settings snapshot and selected output are explicit inputs to separate checkpoint inspection and exact-resume tests.
  auto configuration = settings.snapshot().settings_state.workflows.train.request;
  configuration.output_dir = root / "saved-training-run";
  const auto selected_output = settings.snapshot().settings_state.workflows.train.output.directory;
  const auto path = root / "session.json";
  std::ofstream(path) << "checkpoint inspection fixture";
  const auto companion = std::filesystem::path(path.string() + ".classes.json");
  const auto layout = rf::unresolved_class_layout(2);
  std::ofstream(companion) << rf::encode_class_descriptor(
      {1, io::sha256_hex(io::sha256_file(path)), layout});
  auto [observation, dataset] = BlockingDatasetFixture{settings};
  auto train_gate = std::make_shared<test::StopGate>(true);
  std::atomic_int inspections = 0;
  std::atomic_bool launched = false;
  std::promise<rf::TrainingCheckpointInspection> inspected, refreshed;
  std::promise<TrainingSnapshot> settled;
  TrainingSystem training{
    settings,
    dataset,
    model,
    std::nullopt,
    [&] {
      return std::make_unique<FakeTrainingRuntime>(
          train_gate, false, false, [&](const auto& selected, std::stop_token stop) {
            ++inspections;
            rf::TrainingCheckpoint checkpoint;
            checkpoint.path = selected;
            checkpoint.resumable = true;
            checkpoint.configuration = configuration;
            checkpoint.class_layout = layout;
            return rf::TrainingCheckpointAdmission(
                std::move(checkpoint), std::make_shared<const rf::ClassArtifactAdmission>(
                                           selected, std::filesystem::path{}, nullptr, stop));
          });
    },
    [&](TrainingSystem::event_type event) {
      if (const auto* ready = std::get_if<TrainingInspectionChanged>(&event)) {
        if (ready->inspection.generation == 1)
          inspected.set_value(ready->inspection);
        else
          refreshed.set_value(ready->inspection);
      }
      if (std::holds_alternative<TrainingProgress>(event))
        launched = true;
      if (const auto* changed = std::get_if<TrainingChanged>(&event);
          changed && !changed->snapshot.local.active)
        settled.set_value(changed->snapshot);
    }};
  (void)training.InspectCheckpoint({path});
  REQUIRE(test::await_test_promise(inspected, "checkpoint admitted").status ==
          rf::TrainingInspectionStatus::Ready);
  const auto capability = training.PrepareResume({path});
  CHECK(capability.path == path);
  CHECK(capability.resumable);
  CHECK_FALSE(capability.encoder_pretraining);
  CHECK(inspections == 1);
  const auto change = [&] {
    switch (mutation) {
      case 1:
        std::ofstream(path, std::ios::app) << "replacement";
        break;
      case 2:
        std::filesystem::remove(path);
        break;
      case 3:
        std::ofstream(companion, std::ios::app) << " ";
        break;
      case 4:
        std::filesystem::remove(companion);
        break;
      case 5:
        (void)training.CancelCheckpointInspection();
        break;
      case 6:
        (void)training.InspectCheckpoint({path});
        REQUIRE(test::await_test_promise(refreshed, "checkpoint refreshed").status ==
                rf::TrainingInspectionStatus::Ready);
        break;
      default:
        break;
    }
  };
  if (before_start) {
    change();
    if (mutation != 0) {
      CHECK_THROWS(training.Resume({path}));
      CHECK_FALSE(launched);
      CHECK_FALSE(std::filesystem::exists(selected_output));
      return;
    }
  }
  (void)training.Resume({path});
  test::await_test_promise(observation->inspect_started, "resume input inspection");
  if (!before_start)
    change();
  observation->inspect_gate->Release();
  const auto result = test::await_test_promise(settled, "resume settlement");
  const bool valid = mutation == 0 || mutation == 5 || mutation == 6;
  CHECK(result.local.terminal.outcome == (valid ? contracts::ComputeOperationOutcome::Succeeded
                                                : contracts::ComputeOperationOutcome::Failed));
  if (mutation == 0)
    CHECK_THROWS_AS(training.Resume({path}), contracts::InvalidIntentError);
  CHECK(launched.load() == valid);
  CHECK(inspections == (mutation == 6 ? 2 : 1));
  if (!valid)
    CHECK_FALSE(std::filesystem::exists(selected_output));
}

TEST_CASE("checkpoint inspection policy denial fails construction before runtime admission",
          "[controller][systems][training]") {
  CHECK(mmltk::common::system::test_support::with_denied_syscall(SYS_ioprio_set, [] {
          test::ScopedTempDir root{"training-inspection-policy-denied"};
          ApplicationDataFixture fixture{root.path()};
          auto [settings, dataset, model] = fixture.systems();
          std::atomic_bool constructed = false;
          try {
            TrainingSystem training{settings, dataset, model, inspection_policy(), [&] {
                                      constructed = true;
                                      return std::make_unique<FakeTrainingRuntime>(
                                          std::make_shared<test::StopGate>(), false);
                                    }};
          } catch (const std::system_error& error) {
            return error.code().value() == EPERM && !constructed.load();
          }
          return false;
        }) == 0);
}

TEST_CASE(
    "Local settlement remembers only this attempt's published session across Stop and completion",
    "[controller][systems][training][local]") {
  const auto stop = GENERATE(false, true);
  enum class Publication {
    None,
    Current,
    Previous,
    BeforeNextProgress
  };
  const auto publication = GENERATE(Publication::None, Publication::Current, Publication::Previous,
                                    Publication::BeforeNextProgress);
  const bool published =
      publication == Publication::Current || publication == Publication::BeforeNextProgress;
  const test::ScopedTempDir root("training-published-session");
  const test::ScopedWorkingDirectory working(root.path());
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model] = fixture.PrepareModel();
  contracts::SettingsUpdateRequest automatic;
  automatic.updates.push_back(
      {"workflows.train.output.automatic", frameworks::serialization::wire::FlatValue{true}});
  const auto prior = settings.Update(std::move(automatic));
  auto gate = std::make_shared<test::StopGate>();
  std::promise<void> reported;
  std::promise<TrainingSnapshot> settled;
  TrainingSystem training{
    settings,
    dataset,
    model,
    std::nullopt,
    [&] {
      auto runtime = std::make_unique<FakeTrainingRuntime>(gate, false);
      runtime->publish = [&](const rf::TrainRequest& request, const auto& progress) {
        const auto path = request.output_dir / "session.json";
        rf::TrainingRecord metrics{
          .run_id = "run", .attempt_id = "current", .attempt_configuration = std::nullopt};
        metrics.progress.checkpoint_path = request.output_dir / "best.pt";
        if (publication != Publication::None) {
          rf::TrainingSessionManifest manifest;
          manifest.session_id = metrics.run_id;
          manifest.attempt_id = published ? metrics.attempt_id : "older";
          manifest.generation = "latest";
          manifest.initialization = manifest.configuration = manifest.validation =
              manifest.plan_sha256 = std::string(64, '1');
          manifest.request = rf::reusable_train_request(request);
          manifest.models.push_back(
              {1, "generations/latest/model-1.pt", manifest.initialization, 0, {}});
          std::vector<std::byte> scratch(rf::kTrainingManifestBytes);
          std::ofstream(path) << frameworks::serialization::reflected_json(
                                     manifest, scratch,
                                     {.max_bytes = scratch.size(),
                                      .max_items = 65536,
                                      .max_depth = 32})
                                     .dump();
          if (publication != Publication::BeforeNextProgress)
            metrics.progress.full_checkpoint_path = path;
        }
        for (std::uint64_t sequence = 1; sequence <= 2; ++sequence)
          progress({.progress = {.sequence = sequence, .status = "training"},
                    .checkpoint_path = metrics.progress.checkpoint_path,
                    .metrics = metrics});
        reported.set_value();
      };
      return runtime;
    },
    [&](TrainingSystem::event_type event) {
      if (const auto* changed = std::get_if<TrainingChanged>(&event);
          changed && !changed->snapshot.local.active)
        settled.set_value(changed->snapshot);
    }};
  (void)training.Start({});
  test::await_test_promise(reported, "training session reported");
  CHECK(settings.snapshot().revision == prior.revision);
  if (stop)
    (void)training.Stop({});
  else
    gate->Release();
  const auto result = test::await_test_promise(settled, "training session settled");
  CHECK(result.local.terminal.outcome == (stop ? contracts::ComputeOperationOutcome::Cancelled
                                               : contracts::ComputeOperationOutcome::Succeeded));
  const auto& previous = prior.settings_state.workflows.train;
  const auto expected = published
                            ? std::filesystem::path(result.local.output.directory) / "session.json"
                            : previous.request.weights_path;
  CHECK(settings.snapshot().revision == prior.revision + (published ? 1U : 0U));
  LoadedSettingsFixture restored{services::SettingsLocation{(root / "settings.json").string()}};
  const auto train = restored.settings.snapshot().settings_state.workflows.train;
  CHECK(train.output == previous.output);
  CHECK(train.request.weights_path == expected);
}

TEST_CASE("provider result materialization enforces reflected bounds and identity",
          "[controller][systems][provider-materialization]") {
  services::VastOfferSummary offer;
  offer.offer_id = 7;
  offer.gpu_name = "H100";
  offer.num_gpus = 4;
  offer.gpu_ram = 80.0;
  offer.dph = 1.0;
  offer.reliability = 0.99;
  offer.geolocation = "US";
  std::vector offers{offer};
  const auto valid = services::materialize_provider_query_result(offers);
  REQUIRE(valid.outcome == contracts::ProviderQueryOutcome::Succeeded);
  REQUIRE(valid.offers.size() == 1U);
  CHECK(valid.offers.front().offer_id == 7);
  offers.front().gpu_name.assign(129U, 'x');
  CHECK(services::materialize_provider_query_result(offers).outcome ==
        contracts::ProviderQueryOutcome::Failed);
  offers.front() = offer;
  offers.front().dph = std::numeric_limits<double>::quiet_NaN();
  CHECK(services::materialize_provider_query_result(offers).outcome ==
        contracts::ProviderQueryOutcome::Failed);
  offers = {offer, offer};
  CHECK(services::materialize_provider_query_result(offers).outcome ==
        contracts::ProviderQueryOutcome::Failed);
  offers.assign(contracts::kProviderOfferCapacity + 1U, offer);
  CHECK(services::materialize_provider_query_result(offers).outcome ==
        contracts::ProviderQueryOutcome::Failed);
  CHECK(contracts::normalize_provider_query_result(
            {.outcome = static_cast<contracts::ProviderQueryOutcome>(255U)})
            .outcome == contracts::ProviderQueryOutcome::Failed);
  CHECK(contracts::normalize_provider_query_result(
            {.outcome = contracts::ProviderQueryOutcome::Succeeded,
             .offers = {valid.offers.front(), valid.offers.front()}})
            .outcome == contracts::ProviderQueryOutcome::Failed);
}

TEST_CASE("training owns provider offers and remote control with Busy and lazy failure isolation",
          "[controller][systems][training]") {
  const test::ScopedTempDir root("ordinary-training");
  // CLEANUP-IGNORE: ApplicationDataFixture already owns the shared systems; the independent provider scenarios require separate query gates and completion lifetimes.
  ApplicationDataFixture fixture{root.path()};
  // CLEANUP-IGNORE: Provider training intentionally starts without the accepted local-model prerequisite used by
  // local training.
  auto [settings, dataset, model] = fixture.systems();
  using Family = contracts::ProviderGpuFamily;
  CHECK(settings.provider_preferences().families == std::vector<Family>{Family::A100, Family::B200,
                                                                        Family::H100, Family::H200,
                                                                        Family::LSeries});
  auto gate = std::make_shared<test::StopGate>();
  std::atomic_size_t constructions = 0U;
  TerminalSequence<TrainingSystem::event_type> terminals;
  TrainingSystem training{settings,
                          dataset,
                          model,
                          std::nullopt,
                          reconstructing_training_runtime(gate, constructions),
                          [&](TrainingSystem::event_type event) {
                            if (std::holds_alternative<TrainingProgress>(event))
                              return;
                            terminals.Publish(std::move(event));
                          }};
  const auto admitted_query = training.Query({});
  CHECK_THROWS_AS(training.Query({}), contracts::BusyError);
  CHECK_THROWS_AS(training.Select({.offer_id = 17}), contracts::BusyError);
  // CLEANUP-IGNORE: Provider failure and local-process failure independently require their own terminal event alternative before distinct outcome assertions.
  gate->Release();
  const auto provider_failure = terminals.First().get();
  REQUIRE(std::holds_alternative<TrainingChanged>(provider_failure));
  CHECK(std::get<TrainingChanged>(provider_failure).snapshot.offers.revision >
        admitted_query.offers.revision);
  CHECK(std::get<TrainingChanged>(provider_failure).snapshot.offers.outcome ==
        contracts::ProviderQueryOutcome::Failed);
  CHECK_FALSE(std::get<TrainingChanged>(provider_failure).snapshot.offers.detail.empty());
  const auto admitted_successful_query = training.Query({});
  CHECK(admitted_successful_query.offers.outcome == contracts::ProviderQueryOutcome::Idle);
  CHECK(admitted_successful_query.offers.detail.empty());
  CHECK_FALSE(admitted_successful_query.offers.cancellation_requested);
  CHECK(std::holds_alternative<TrainingChanged>(terminals.Second().get()));
  REQUIRE(training.snapshot().offers.offers.size() == 1U);
  CHECK(training.snapshot().offers.revision >= admitted_successful_query.offers.revision);
  const auto before_selection_revision = training.snapshot().offers.revision;
  const auto selected = training.Select({.offer_id = 17});
  CHECK(selected.offers.selected->offer_id == 17);
  CHECK(selected.offers.revision > before_selection_revision);
  static_cast<void>(training.StartRemote({}));
  CHECK(std::holds_alternative<TrainingChanged>(terminals.Third().get()));
  CHECK(training.snapshot().remote.phase == contracts::RemoteSessionPhase::Running);
  CHECK(constructions == 2U);
}

TEST_CASE("local training resets progress and supports failure Stop and reconstruction",
          "[controller][systems][training][local]") {
  const test::ScopedTempDir root("ordinary-local-training");
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model, gate] = prepare_local_training(fixture);
  // CLEANUP-IGNORE: Local progress accounting and provider offer sequencing use different event invariants.
  std::atomic_size_t constructions = 0U;
  std::atomic_size_t sequence_one_progress = 0U;
  std::promise<void> first_successful_progress;
  auto first_successful_progress_observed = first_successful_progress.get_future();
  TerminalSequence<TrainingSystem::event_type> terminals;
  TrainingSystem training{
    settings,
    dataset,
    model,
    std::nullopt,
    reconstructing_training_runtime(gate, constructions),
    [&](TrainingSystem::event_type event) {
      if (const auto* progress = std::get_if<TrainingProgress>(&event)) {
        if (progress->local.progress.sequence == 1U) {
          CHECK(progress->local.generation_frontier != 0U);
          if (sequence_one_progress.fetch_add(1U) == 0U)
            first_successful_progress.set_value();
        }
        return;
      }
      if (const auto* changed = std::get_if<TrainingChanged>(&event);
          changed && changed->snapshot.local.active)
        return;
      terminals.Publish(std::move(event));
    }};  // CLEANUP-IGNORE: Local training and validation start evidence targets independently typed terminal state.
  test::console_output::ScopedStderrCapture capture;
  static_cast<void>(training.Start({}));
  CHECK_THROWS_AS(training.Start({}), contracts::BusyError);
  // CLEANUP-IGNORE: Provider failure and local-process failure independently require their own terminal event alternative before distinct outcome assertions.
  gate->Release();
  const auto local_failure = terminals.First().get();
  REQUIRE(std::holds_alternative<TrainingChanged>(local_failure));
  CHECK(std::get<TrainingChanged>(local_failure).snapshot.local.terminal.outcome ==
        contracts::ComputeOperationOutcome::Failed);
  CHECK(std::get<TrainingChanged>(local_failure).snapshot.local.generation_frontier == 1U);
  gate = std::make_shared<test::StopGate>();
  static_cast<void>(training.Start({}));
  first_successful_progress_observed.get();
  const auto before_rejected_clear = training.snapshot();
  CHECK_THROWS_AS(training.Clear({}), contracts::BusyError);
  CHECK(training.snapshot() == before_rejected_clear);
  // CLEANUP-IGNORE: Training cancellation and restart assert its local terminal, independently of validation metrics.
  static_cast<void>(training.Stop({}));
  CHECK(std::holds_alternative<TrainingChanged>(terminals.Second().get()));
  CHECK(training.snapshot().local.terminal.outcome ==
        contracts::ComputeOperationOutcome::Cancelled);
  gate->Release();
  static_cast<void>(training.Start({}));
  CHECK(std::holds_alternative<TrainingChanged>(terminals.Third().get()));
  CHECK(training.snapshot().local.terminal.outcome ==
        contracts::ComputeOperationOutcome::Succeeded);
  CHECK(sequence_one_progress == 2U);
  CHECK(constructions == 2U);
  const auto stderr_text = capture.finish();
  CHECK(std::ranges::count(stderr_text, '\n') == 1);
  CHECK(stderr_text.find("local training runtime returned an invalid result") != std::string::npos);
}

TEST_CASE("remote training rejects duplicate starts and reconciles an inconclusive create",
          "[controller][systems][training][provider]") {
  const test::ScopedTempDir root("ordinary-training-reconcile");
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model] = fixture.systems();
  auto gate = std::make_shared<test::StopGate>(true);
  std::promise<void> query_done;
  std::promise<void> mutation_done;
  std::promise<void> reconciliation_done;
  std::atomic_size_t changed = 0U;
  std::vector<std::string> tokens;
  services::VastReconciliationRequest retry;
  TrainingSystem training{settings,
                          dataset,
                          model,
                          std::nullopt,
                          [&] {
                            auto runtime = std::make_unique<FakeTrainingRuntime>(gate, false, true);
                            runtime->on_mutate = [&](std::string_view token) {
                              tokens.emplace_back(token);
                            };
                            runtime->on_reconcile = [&](const auto& request) {
                              retry = request;
                            };
                            return runtime;
                          },
                          [&](TrainingSystem::event_type event) {
                            if (!std::holds_alternative<TrainingChanged>(event))
                              return;
                            switch (changed++) {
                              case 0U:
                                query_done.set_value();
                                break;
                              case 1U:
                                mutation_done.set_value();
                                break;
                              default:
                                reconciliation_done.set_value();
                                break;
                            }
                          }};
  // CLEANUP-IGNORE: Independent remote-state tests await their own provider query before selecting the offered identity and applying different mutations.
  static_cast<void>(training.Query({}));
  query_done.get_future().wait();
  const auto offer = training.Select({.offer_id = 17});
  static_cast<void>(training.StartRemote({}));
  mutation_done.get_future().wait();
  CHECK(training.snapshot().remote.reconciliation_pending);
  static_cast<void>(training.RetryReconciliation());
  reconciliation_done.get_future().wait();
  REQUIRE(tokens.size() == 1U);
  CHECK(tokens.front() == "mmltk-vast-" + std::to_string(offer.offers.revision) + "-17");
  CHECK(retry.mutation == contracts::ProviderMutation::Create);
  CHECK(retry.instance_id == 0);
  CHECK(retry.launch_token == tokens.front());
  CHECK_FALSE(training.snapshot().remote.reconciliation_pending);
  CHECK(training.snapshot().remote.phase == contracts::RemoteSessionPhase::Running);
  CHECK_THROWS_AS(training.StartRemote({}), contracts::InvalidIntentError);
}

TEST_CASE("provider Clear cancels the active query and clears selection state",
          "[controller][systems][training][provider]") {
  const test::ScopedTempDir root("ordinary-training-clear");
  // CLEANUP-IGNORE: ApplicationDataFixture already owns the shared systems; the independent provider scenarios require separate query gates and completion lifetimes.
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model] = fixture.systems();
  auto query_gate = std::make_shared<test::StopGate>();
  std::promise<void> query_done;
  TrainingSystem training{
    settings,
    dataset,
    model,
    std::nullopt,
    [query_gate] { return std::make_unique<FakeTrainingRuntime>(query_gate, false); },
    [&](TrainingSystem::event_type event) {
      if (std::holds_alternative<TrainingChanged>(event))
        query_done.set_value();
    }};
  static_cast<void>(training.Query({}));
  const auto stopping = training.Clear({});
  CHECK(stopping.activity == TrainingActivity::ProviderQuery);
  CHECK(stopping.offers.cancellation_requested);
  query_done.get_future().wait();
  CHECK(training.snapshot().offers.outcome == contracts::ProviderQueryOutcome::Cancelled);
  CHECK_FALSE(training.snapshot().offers.cancellation_requested);
  CHECK(training.snapshot().offers.offers.empty());
  CHECK_FALSE(training.snapshot().offers.selected);
}

TEST_CASE("provider Clear is admitted once until the query worker settles",
          "[controller][systems][training][provider]") {
  const test::ScopedTempDir root("ordinary-training-clear-once");
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model] = fixture.systems();
  auto probe = std::make_shared<QueryCancellationProbe>();
  auto started = probe->started.get_future();
  auto cancellation = probe->cancellation_observed.get_future();
  std::promise<void> settled;
  TrainingSystem training{
    settings,
    dataset,
    model,
    std::nullopt,
    [probe] { return std::make_unique<BlockingCancellationTrainingRuntime>(probe); },
    [&settled](TrainingSystem::event_type event) {
      if (std::holds_alternative<TrainingChanged>(event))
        settled.set_value();
    }};
  static_cast<void>(training.Query({}));
  test::ScopedTestCleanup release{[&] { test::release_test_promise(probe->release); }};
  TrainingSnapshot observed;
  std::stop_callback callback(started.get(), [&] { observed = training.snapshot(); });
  const auto stopping = training.Clear({});
  CHECK(observed == stopping);
  CHECK(training.Stop({}) == stopping);
  REQUIRE(cancellation.wait_for(2s) == std::future_status::ready);
  CHECK(stopping.offers.cancellation_requested);
  CHECK_THROWS_AS(training.Clear({}), contracts::BusyError);
  CHECK(training.snapshot() == stopping);
  probe->release.set_value();
  settled.get_future().wait();
  CHECK_FALSE(training.snapshot().offers.cancellation_requested);
  CHECK(training.snapshot().offers.outcome == contracts::ProviderQueryOutcome::Cancelled);
}

TEST_CASE("local Stop does not cancel provider query or remote effect",
          "[controller][systems][training][provider]") {
  // CLEANUP-IGNORE: Stop-isolation and Clear-cancellation are distinct provider ownership scenarios.
  const test::ScopedTempDir root("ordinary-training-stop-ownership");
  // CLEANUP-IGNORE: ApplicationDataFixture already owns the shared systems; the independent provider scenarios require separate query gates and completion lifetimes.
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model] = fixture.systems();
  auto query_gate = std::make_shared<test::StopGate>();
  std::promise<void> query_done;
  TrainingSystem query_training{
    settings,
    dataset,
    model,
    std::nullopt,
    [query_gate] { return std::make_unique<FakeTrainingRuntime>(query_gate, false); },
    [&](TrainingSystem::event_type event) {
      if (std::holds_alternative<TrainingChanged>(event))
        query_done.set_value();
    }};
  static_cast<void>(query_training.Query({}));
  // CLEANUP-IGNORE: Provider query and remote mutation separately prove that local Stop preserves their own in-flight operation.
  static_cast<void>(query_training.Stop({}));
  query_gate->Release();
  query_done.get_future().wait();
  CHECK(query_training.snapshot().offers.outcome == contracts::ProviderQueryOutcome::Succeeded);
  auto remote_gate = std::make_shared<test::StopGate>();
  std::promise<void> offers_ready;
  std::promise<void> remote_done;
  std::atomic_size_t changes = 0U;
  TrainingSystem remote_training{
    settings,
    dataset,
    model,
    std::nullopt,
    [remote_gate] { return std::make_unique<BlockingRemoteRuntime>(remote_gate); },
    [&](TrainingSystem::event_type event) {
      if (!std::holds_alternative<TrainingChanged>(event))
        return;
      if (changes++ == 0U)
        offers_ready.set_value();
      else
        remote_done.set_value();
    }};
  // CLEANUP-IGNORE: Independent remote-state tests await their own provider query before selecting the offered identity and applying different mutations.
  static_cast<void>(remote_training.Query({}));
  offers_ready.get_future().wait();
  static_cast<void>(remote_training.Select({.offer_id = 17}));
  const auto remote_admitted = remote_training.StartRemote({});
  CHECK(remote_admitted.remote.outcome == contracts::RemoteOperationOutcome::Idle);
  CHECK(remote_admitted.remote.detail.empty());
  // CLEANUP-IGNORE: Provider query and remote mutation separately prove that local Stop preserves their own in-flight operation.
  static_cast<void>(remote_training.Stop({}));
  remote_gate->Release();
  remote_done.get_future().wait();
  CHECK(remote_training.snapshot().remote.phase == contracts::RemoteSessionPhase::Running);
  CHECK(remote_training.snapshot().remote.revision > remote_admitted.remote.revision);
}

[[nodiscard]] auto release_training_publication_on_exit(TrainingSystem& system,
                                                        test::StopGate& runtime,
                                                        std::promise<void>& publication) {
  return test::ScopedTestCleanup{[&system, &runtime, &publication] {
    test::release_test_promise(publication);
    runtime.Release();
    static_cast<void>(system.Stop({}));
  }};
}

TEST_CASE("training completion releases admission before observer publication returns",
          "[controller][systems][training][settlement]") {
  const test::ScopedTempDir root("ordinary-training-settlement");
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model, local_gate] = prepare_local_training(fixture, true);
  std::promise<void> local_publishing;
  std::promise<void> release_local_publication;
  const auto release_local = release_local_publication.get_future().share();
  TrainingSystem local{
    settings,
    dataset,
    model,
    std::nullopt,
    [local_gate] { return std::make_unique<FakeTrainingRuntime>(local_gate, false); },
    [&](TrainingSystem::event_type event) {
      const auto* changed = std::get_if<TrainingChanged>(&event);
      if (!changed || changed->snapshot.local.active)
        return;
      local_publishing.set_value();
      release_local.wait();
    }};
  auto release_local_on_exit =
      release_training_publication_on_exit(local, *local_gate, release_local_publication);
  static_cast<void>(local.Start({}));
  auto publishing = local_publishing.get_future();
  test::await_test_future(publishing, "publishing", 2s);
  CHECK(local.Stop({}).local.terminal.outcome == contracts::ComputeOperationOutcome::Succeeded);
  CHECK(local.snapshot().local.terminal.outcome == contracts::ComputeOperationOutcome::Succeeded);
  release_local_publication.set_value();
  auto query_gate = std::make_shared<test::StopGate>(true);
  std::promise<TrainingSnapshot> query_publishing;
  std::promise<void> release_query_publication;
  const auto release_query = release_query_publication.get_future().share();
  TrainingSystem query{
    settings,
    dataset,
    model,
    std::nullopt,
    [query_gate] { return std::make_unique<FakeTrainingRuntime>(query_gate, false); },
    [&](TrainingSystem::event_type event) {
      const auto* changed = std::get_if<TrainingChanged>(&event);
      if (changed == nullptr)
        return;
      query_publishing.set_value(changed->snapshot);
      release_query.wait();
    }};
  auto release_query_on_exit =
      release_training_publication_on_exit(query, *query_gate, release_query_publication);
  static_cast<void>(query.Query({}));
  auto query_publication = query_publishing.get_future();
  const auto published = test::await_test_future(query_publication, "query publication", 2s);
  static_cast<void>(query.Stop({}));
  const auto cleared = query.Clear({});
  release_query_publication.set_value();
  CHECK(published.offers.outcome == contracts::ProviderQueryOutcome::Succeeded);
  REQUIRE(published.offers.offers.size() == 1U);
  CHECK(cleared.offers.outcome == contracts::ProviderQueryOutcome::Idle);
  CHECK(cleared.offers.offers.empty());
}

TEST_CASE("training admission and matching cancellation do not invert system and worker locks",
          "[controller][systems][training][admission]") {
  const bool provider_query = GENERATE(false, true);
  CAPTURE(provider_query);
  const test::ScopedTempDir root("ordinary-training-admission");
  ApplicationDataFixture fixture{root.path()};
  auto [settings, dataset, model, runtime_gate] = prepare_local_training(fixture);
  std::promise<TrainingSnapshot> done;
  TrainingSystem system{
    settings,
    dataset,
    model,
    std::nullopt,
    [runtime_gate] { return std::make_unique<FakeTrainingRuntime>(runtime_gate, false); },
    [&](TrainingSystem::event_type event) {
      if (auto* changed = std::get_if<TrainingChanged>(&event);
          changed && changed->snapshot.activity == TrainingActivity::Idle)
        done.set_value(std::move(changed->snapshot));
    }};
  test::TestGate admission{provider_query ? "concurrent provider Query and Clear admission"
                                          : "concurrent training Start and Stop admission"};
  std::future<TrainingSnapshot> starting;
  std::future<std::optional<TrainingSnapshot>> cancelling;
  test::ScopedTestCleanup release_runtime{[&] {
    admission.Release();
    runtime_gate->Release();
  }};
  starting = test::launch_async([&] {
    admission.ArriveAndWait();
    return provider_query ? system.Query({}) : system.Start({});
  });
  cancelling = test::launch_async([&]() -> std::optional<TrainingSnapshot> {
    admission.ArriveAndWait();
    if (!provider_query)
      return system.Stop({});
    try {
      return system.Clear({});
    } catch (const contracts::BusyError&) {
      return std::nullopt;
    }
  });
  REQUIRE(admission.WaitEntered(2s, 2U));
  admission.Release();
  const auto start_status = starting.wait_for(2s);
  const auto cancel_status = cancelling.wait_for(2s);
  if (start_status != std::future_status::ready || cancel_status != std::future_status::ready)
    runtime_gate->Release();
  REQUIRE(start_status == std::future_status::ready);
  REQUIRE(cancel_status == std::future_status::ready);
  REQUIRE_NOTHROW(static_cast<void>(starting.get()));
  std::optional<TrainingSnapshot> reply;
  REQUIRE_NOTHROW(reply = cancelling.get());
  if (provider_query) {
    // A busy Clear or a successful idle clear did not signal the new query.
    // An accepted cancellation owns its reply even if the worker already settled.
    if (!reply || reply->activity == TrainingActivity::Idle)
      reply = system.Clear({});
    CHECK(reply->activity == TrainingActivity::ProviderQuery);
    CHECK(reply->offers.cancellation_requested);
  } else {
    REQUIRE(reply);
    if (reply->activity == TrainingActivity::Idle)
      REQUIRE_NOTHROW(reply = system.Stop({}));
    CHECK(reply->activity == TrainingActivity::Local);
    CHECK(reply->local.terminal.outcome ==
          contracts::ComputeOperationOutcome::CancellationRequested);
  }
  const auto settled = test::await_test_promise(done, "cancelled training operation");
  if (provider_query) {
    CHECK(settled.offers.revision > reply->offers.revision);
    CHECK(settled.offers.outcome == contracts::ProviderQueryOutcome::Cancelled);
  } else {
    CHECK(settled.local.generation_frontier == reply->local.generation_frontier);
    CHECK(settled.local.terminal.outcome == contracts::ComputeOperationOutcome::Cancelled);
  }
}
}  // namespace
}  // namespace mmltk::controller
