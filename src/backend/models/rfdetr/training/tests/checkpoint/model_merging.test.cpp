#include "backend/ml/torch/tests/catch_support.h"
#include "checkpoint/detail/training_artifact.h"
#include "checkpoint/detail/training_document.h"
#include "checkpoint/detail/model_merging.h"
#include "backend/models/rfdetr/core/layers/detail/synchronized_batch_norm.h"
#include "checkpoint/detail/training_session_checkpoint.h"
#include "checkpoint/detail/checkpoint_private.h"
#include "optimization/native_optimizer_private.h"
#include "optimization/training_ops_private.h"
#include "checkpoint.h"
#include "backend/models/rfdetr/core/tests/checkpoint_fixture_support/checkpoint_fixture_support.h"
#include "common/io/file_digest.h"
#include "frameworks/serialization/reflected_json.h"
#include "test_support/filesystem_test_utils.hpp"
#include "training_continuation_fixture.h"
#include "pch_std.h"

namespace {
namespace test = mmltk::testsupport;
namespace fs = std::filesystem;
constexpr char kMergeTags[] = "[model][rfdetr][training][merge]";
constexpr char kCheckpointTags[] = "[model][rfdetr][training][checkpoint]";
namespace r = mmltk::backend::models::rfdetr;
namespace io = mmltk::common::io;

r::EvalSummary evaluation(double metric, bool masks = false) {
  r::EvalSummary value;
  value.bbox.ap = metric;
  value.bbox.available = true;
  if (masks) {
    value.mask.emplace();
    value.mask->ap = metric;
    value.mask->available = true;
  }
  return value;
}

r::TrainingSelectionCandidate ingredient(
    const fs::path& directory, std::uint64_t id, double value, double metric, bool masks = false,
    std::optional<r::EncoderPretrainingProvenance> lineage = {}) {
  r::DecodedNativeModelState state;
  state.metadata = r::testsupport::synthetic_training_metadata();
  state.metadata.encoder_pretraining = std::move(lineage);
  state.replace_entries(
      {{"value", torch::tensor({value})}, {"counter", torch::tensor({3}, torch::kInt64)}});
  r::TrainingSelectionCandidate candidate;
  auto& artifact = candidate.artifact;
  artifact.path = directory / (std::to_string(id) + ".pt");
  r::save_native_checkpoint(artifact.path, state);
  artifact.model_id = id;
  artifact.session_id = "session";
  artifact.initialization = std::string(64, '1');
  artifact.configuration = std::string(64, '3');
  artifact.validation = std::string(64, '2');
  artifact.sha256 = io::sha256_hex(io::sha256_file(artifact.path));
  artifact.content = r::native_state_fingerprint(state.entries());
  artifact.selection_metric = metric;
  artifact.evaluation = evaluation(metric, masks);
  return candidate;
}

struct SessionFixture final {
  explicit SessionFixture(const fs::path& path) : checkpoint(path) {
    request.train_compiled_path = "train.bin";
    request.val_compiled_path = "val.bin";
    request.weights_path = "seed.pt";
    request.output_dir = path;
    request.epochs = 3;
    request.lanes = 3;
    request.recipe.warmup_epochs = 0;
    request.lane_configuration.mode = r::TrainLaneMode::Independent;
    r::resize_training_models(request.lane_configuration, 3, request.recipe, 42);
    request.lane_configuration.models[1].recipe.optimizer = r::TrainOptimizerKind::Muon;
    request.lane_configuration.models[2].recipe.optimizer = r::TrainOptimizerKind::SGD;
    manifest.session_id = "session";
    manifest.attempt_id = "attempt";
    manifest.initialization = std::string(64, '1');
    manifest.configuration = std::string(64, '2');
    manifest.validation = std::string(64, '3');
    manifest.epoch = 1;
    manifest.request = request;
    plan.plan_hash = 1;
    for (const auto& model : request.lane_configuration.models) {
      manifest.models.push_back({model.model_id, {}, {}, 0, {}});
      plan.shards.push_back(
          {model.model_id, model.seed, {static_cast<std::uint32_t>(model.model_id - 1)}, {1}, {}});
    }
  }

  auto candidate(const fs::path& path) const {
    auto artifact = ingredient(path, 1, 3, .5).artifact;
    artifact.configuration = manifest.configuration;
    artifact.validation = manifest.validation;
    return artifact;
  }

  void publish(std::function_ref<void(r::TrainingPublicationStep)> observe =
                   [](r::TrainingPublicationStep) {}) {
    checkpoint.publish(
        manifest, plan,
        [&](const fs::path& destination, std::size_t index) {
          torch::OrderedDict<std::string, torch::Tensor> parameters;
          parameters.insert("value", torch::ones({2}, torch::TensorOptions().requires_grad(true)));
          auto configuration = request;
          configuration.recipe = request.lane_configuration.models[index].recipe;
          auto optimizer = r::build_optimizer(parameters, configuration).optimizer;
          parameters["value"].mutable_grad() = torch::ones_like(parameters["value"]);
          optimizer.step();
          optimizer.zero_grad(true);
          auto values = r::testsupport::continuation_values(
              configuration, {.epoch = 0, .training_attempt_id = manifest.attempt_id});
          values.data.model_id = manifest.models[index].model_id;
          values.grad_scaler_scale = r::GradScaler::kInitialScale;
          optimizer.set_lrs(values.schedule.absolute_lrs, 1);
          optimizer.set_momentum(values.schedule.held_momentum);
          if (corrupt_model == index)
            ++values.data.model_id;
          torch::serialize::OutputArchive output;
          r::detail::write_native_checkpoint_metadata(
              output, r::testsupport::synthetic_training_metadata());
          r::detail::write_training_continuation(output, configuration, values);
          mmltk::backend::ml::cuda::TensorReadbackBuffers readback;
          readback.Begin();
          const std::vector<r::NormalizedModelStateEntry> state{{"value", parameters["value"]}};
          r::detail::reserve_state_archive(state, readback, 0);
          optimizer.reserve_checkpoint(readback, 1);
          r::detail::write_state_archive(output, "state", state,
                                         r::detail::StateInventory::Complete, readback, 0);
          torch::serialize::OutputArchive saved_optimizer;
          optimizer.save(saved_optimizer, readback, 1);
          output.write("optimizer", saved_optimizer);
          r::detail::publish_native_checkpoint_archive(output, readback, destination);
        },
        admissions, observe);
  }

  std::vector<std::shared_ptr<const r::TrainingArtifactAdmission>> admissions;
  std::optional<std::size_t> corrupt_model;
  r::TrainRequest request;
  r::TrainingSessionManifest manifest;
  r::TrainingPlanState plan;
  r::TrainingSessionCheckpoint checkpoint;
};
}  // namespace

TEST_CASE("native averaging installs every receiver and admits complete values before mutation",
          kMergeTags) {
  std::vector<r::NormalizedModelStateEntry> a{{"p", torch::tensor({1.F, 3.F})},
                                              {"counter", torch::tensor(7, torch::kInt64)}};
  std::vector<r::NormalizedModelStateEntry> b{{"p", torch::tensor({5.F, 7.F})},
                                              {"counter", torch::tensor(7, torch::kInt64)}};
  std::vector<r::NormalizedModelStateEntry> zero{{"p", torch::zeros({2})},
                                                 {"counter", torch::tensor(7, torch::kInt64)}};
  const std::array inputs{&a, &b, &zero};
  r::NativeModelAverage average;
  average.prepare(inputs, std::array{1., 3., 0.});
  average.install(inputs);
  CHECK(torch::equal(a[0].tensor, torch::tensor({4.F, 6.F})));
  CHECK(torch::equal(zero[0].tensor, a[0].tensor));
  auto pointer = average.values()[0].tensor.data_ptr();
  average.prepare(inputs, std::array{1., 1., 0.});
  CHECK(pointer == average.values()[0].tensor.data_ptr());
  auto invalid = b;
  invalid.back().name = "another_count";
  const std::array receivers{&a, &invalid};
  a[0].tensor.fill_(17);
  REQUIRE_THROWS(average.install(receivers));
  CHECK(a[0].tensor.eq(17).all().item<bool>());
  average.install(inputs);
  b[1].tensor.fill_(8);
  REQUIRE_THROWS(average.prepare(inputs, std::array{1., 1., 0.}));
  CHECK(torch::equal(a[0].tensor, torch::tensor({4.F, 6.F})));
  b[1].tensor.fill_(7);
  b[0].tensor.fill_(std::numeric_limits<float>::quiet_NaN());
  REQUIRE_THROWS(average.prepare(inputs, std::array{1., 0., 0.}));
  REQUIRE_THROWS(average.prepare(inputs, std::array{0., 0., 0.}));
}

TEST_CASE("merge clocks preserve nonzero resumed rounds and retire zero and partial intervals",
          kMergeTags) {
  r::TrainLaneConfiguration config;
  config.mode = r::TrainLaneMode::PeriodicAveraging;
  config.merge_cadence = r::TrainMergeCadence::Rounds;
  config.merge_rounds = 3;
  r::TrainingMergeSchedule schedule(config, {8, 4, 2});
  CHECK_FALSE(schedule.finish_round(false));
  CHECK(schedule.finish_round(true));
  schedule.retire_interval();
  CHECK(schedule.state().round == 9);
  CHECK(schedule.state().merge == 5);
  CHECK_FALSE(schedule.pending());
  CHECK_FALSE(schedule.finish_round(true));
  schedule.retire_interval();
  CHECK(schedule.state().merge == 6);
  schedule.retire_interval();
  CHECK(schedule.state().merge == 6);
  config.merge_rounds = 1;
  r::TrainingMergeSchedule each(config);
  CHECK(each.finish_round(true));
  each.retire_interval();
  CHECK(each.finish_round(true));
  config.merge_cadence = r::TrainMergeCadence::Epoch;
  r::TrainingMergeSchedule epoch(config);
  CHECK_FALSE(epoch.finish_round(true));
  CHECK(epoch.pending());
  epoch.retire_interval();
  CHECK(epoch.state().merge == 1);
}

TEST_CASE("Native averaging isolates owned running fields and validates every ingredient",
          "[rfdetr][training][merge][dma_bn]") {
  r::detail::SynchronizedBatchNorm layer(1);
  std::array layers{r::detail::BatchNormLayer{"stage.bn", layer.get()}};
  const auto make_state = [](float value, std::int64_t age) {
    return std::vector<r::NormalizedModelStateEntry>{
      {"stage.bn.running_mean", torch::tensor({-value})},
      {"stage.bn.running_var", torch::tensor({value})},
      {"stage.bn.num_batches_tracked", torch::tensor(age, torch::kInt64)},
      {"stage.bn.extra.running_mean", torch::tensor({value})},
      {"stage.bn.extra.num_batches_tracked", torch::tensor(4, torch::kInt64)}};
  };
  auto a = make_state(2.F, 3);
  auto b = make_state(6.F, 7);
  const std::array inputs{&a, &b};
  r::NativeModelAverage average;
  const auto prepare = [&] {
    average.prepare(inputs, std::array{1., 1.}, layers);
  };
  prepare();
  const auto& values = average.values();
  REQUIRE(values.size() == 5);
  CHECK(values[0].tensor.item<float>() == -2.F);
  CHECK(values[1].tensor.item<float>() == 2.F);
  CHECK(values[2].tensor.item<std::int64_t>() == 3);
  CHECK(values[3].tensor.item<float>() == 4.F);
  for (const auto i : {1, 2, 4}) {
    b[i].tensor.fill_(i == 4 ? 5 : -1);
    CHECK_THROWS(prepare());
    b = make_state(6.F, 7);
  }
}

TEST_CASE("Selection recalibrates unequal running ages before validating the immutable trial",
          "[rfdetr][training][merge][dma_bn]") {
  test::ScopedTempDir temp("selection-banks");
  std::array candidates{ingredient(temp.path(), 4, 1, .8), ingredient(temp.path(), 9, 5, .7)};
  r::detail::SynchronizedBatchNorm layer(1);
  std::array layers{r::detail::BatchNormLayer{"branch", layer.get()}};
  for (auto& candidate : candidates) {
    auto& artifact = candidate.artifact;
    r::DecodedNativeModelState state;
    state.metadata = r::testsupport::synthetic_training_metadata();
    state.replace_entries(
        {{"value", torch::tensor({static_cast<float>(artifact.model_id)})},
         {"branch.running_var", torch::tensor({static_cast<float>(artifact.model_id)})},
         {"branch.num_batches_tracked",
          torch::tensor(static_cast<int64_t>(artifact.model_id), torch::kInt64)}});
    r::save_native_checkpoint(artifact.path, state);
    artifact.sha256 = io::sha256_hex(io::sha256_file(artifact.path));
    artifact.content = r::native_state_fingerprint(state.entries());
  }
  bool fail = true;
  const r::SelectionNormalization policy{layers,
                                         [&](std::vector<r::NormalizedModelStateEntry>& values) {
                                           if (fail)
                                             throw std::runtime_error("failed recalibration");
                                           for (auto& entry : values) {
                                             if (entry.name == "branch.running_var")
                                               entry.tensor.fill_(21.);
                                             if (entry.name == "branch.num_batches_tracked")
                                               entry.tensor.fill_(1);
                                           }
                                         }};
  const auto select = [&] {
    return r::select_training_artifact(
        candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection, temp.path(),
        [](const auto& path) {
          const auto state = r::decode_native_model_state(path);
          for (const auto& entry : state.entries()) {
            if (entry.name == "branch.running_var")
              CHECK(entry.tensor.template item<float>() == 21.F);
            if (entry.name == "branch.num_batches_tracked")
              CHECK(entry.tensor.template item<int64_t>() == 1);
          }
          return evaluation(.75);
        },
        policy);
  };
  REQUIRE_THROWS(select());
  REQUIRE_FALSE(fs::exists(temp / "selected.json"));
  for (const auto& candidate : candidates)
    CHECK(io::sha256_hex(io::sha256_file(candidate.artifact.path)) == candidate.artifact.sha256);
  fail = false;
  const auto result = select();
  REQUIRE(result.artifact.weights == r::EvaluatedWeights::Soup);
  REQUIRE(r::read_training_selection(temp / "selected.json") == result);
}

TEST_CASE("final selection keeps explicit and uniform outcomes even when validation worsens",
          kMergeTags) {
  test::ScopedTempDir temp("native-selection");
  std::array candidates{ingredient(temp.path(), 4, 1, .8), ingredient(temp.path(), 9, 5, .7)};
  candidates[0].coefficient = 0;
  candidates[1].coefficient = 2;
  const auto evaluate = [](const fs::path& path) {
    const auto state = r::decode_native_model_state(path);
    CHECK(state.entries().front().tensor.item<double>() > 0);
    return evaluation(.1);
  };
  const auto explicit_result = r::select_training_artifact(
      candidates, r::TrainFinalPolicy::Explicit, r::ModelTask::Detection, temp.path(), evaluate);
  CHECK(explicit_result.artifact.weights == r::EvaluatedWeights::Soup);
  CHECK(*explicit_result.artifact.selection_metric == .1);
  CHECK(explicit_result.ingredients.front().coefficient == 0);
  CHECK(explicit_result.ingredients.back().coefficient == 1);
  CHECK(r::decode_native_model_state(explicit_result.artifact.path)
            .entries()
            .front()
            .tensor.item<double>() == 5);
  const auto uniform = r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform,
                                                   r::ModelTask::Detection, temp.path(), evaluate);
  CHECK(
      r::decode_native_model_state(uniform.artifact.path).entries().front().tensor.item<double>() ==
      3);
  CHECK(fs::exists(candidates[0].artifact.path));
  CHECK(fs::exists(explicit_result.artifact.path));
  CHECK(r::read_training_selection(temp / "selected.json") == uniform);
  candidates[1].coefficient = 0;
  // CLEANUP-IGNORE: Invalid coefficient tests independently require rejection to preserve distinct previously selected artifacts.
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Explicit,
                                             r::ModelTask::Detection, temp.path(), evaluate));
  CHECK(r::read_training_selection(temp / "selected.json") == uniform);
}

TEST_CASE("greedy uses strict improvement stable ties and identified duplicate ingredients",
          kMergeTags) {
  test::ScopedTempDir temp("native-greedy");
  std::array candidates{ingredient(temp.path(), 9, 1, .8), ingredient(temp.path(), 4, 3, .8),
                        ingredient(temp.path(), 12, 5, .7)};
  std::size_t evaluations = 0;
  const auto equal = [&](const auto&) {
    ++evaluations;
    return evaluation(.8);
  };
  const auto retained =
      r::select_training_artifact(candidates, r::TrainFinalPolicy::ValidationGreedy,
                                  r::ModelTask::Detection, temp.path(), equal);
  CHECK(retained.artifact.model_id == 4);
  REQUIRE(retained.ingredients.size() == 1);
  CHECK(evaluations == 2);
  candidates[0].artifact.path = candidates[1].artifact.path;
  candidates[0].artifact.sha256 = candidates[1].artifact.sha256;
  candidates[0].artifact.content = candidates[1].artifact.content;
  evaluations = 0;
  const auto improve = [&](const auto&) {
    ++evaluations;
    return evaluation(.9);
  };
  const auto accepted =
      r::select_training_artifact(candidates, r::TrainFinalPolicy::ValidationGreedy,
                                  r::ModelTask::Detection, temp.path(), improve);
  REQUIRE(accepted.ingredients.size() == 2);
  CHECK(evaluations == 1);
  CHECK(accepted.ingredients[0].model_id == 4);
  CHECK(accepted.ingredients[1].model_id == 12);
  CHECK(accepted.ingredients[0].coefficient == .5);
  evaluations = 0;
  const auto off = r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                               r::ModelTask::Detection, temp.path(), improve);
  CHECK(off.artifact.model_id == 4);
  CHECK(evaluations == 0);
}

TEST_CASE(
    "final ingredients require common initialization complete identity and actual finite mask AP",
    kMergeTags) {
  test::ScopedTempDir temp("native-selection-admission");
  std::array candidates{ingredient(temp.path(), 1, 1, .8, true),
                        ingredient(temp.path(), 2, 2, .7, true)};
  const auto evaluate = [](const auto&) {
    return evaluation(.9, true);
  };
  const auto saved = r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                                 r::ModelTask::Segmentation, temp.path(), evaluate);
  candidates[1].artifact.initialization = std::string(64, '4');
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform,
                                             r::ModelTask::Segmentation, temp.path(), evaluate));
  candidates[1].artifact.initialization = candidates[0].artifact.initialization;
  candidates[1].artifact.evaluation->mask.reset();
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                             r::ModelTask::Segmentation, temp.path(), evaluate));
  candidates[1].artifact.evaluation = evaluation(std::numeric_limits<double>::quiet_NaN(), true);
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                             r::ModelTask::Segmentation, temp.path(), evaluate));
  CHECK(r::read_training_selection(temp / "selected.json") == saved);
}

TEST_CASE("Native selection keeps the chosen directory entry through save, decode and selection",
          kMergeTags) {
  test::ScopedTempDir temp("native-selection-entry");
  const auto work = temp / "work", actual = temp / "actual";
  fs::create_directories(work);
  fs::create_directories(actual / "child");
  fs::create_directory_symlink(actual / "child", work / "link");
  const auto via_link = work / "link" / "..";
  auto decoy = ingredient(work, 1, 2, .2);
  decoy.artifact.model_id = 2;
  const auto original = io::FileSnapshot::Read(decoy.artifact.path);
  auto chosen = ingredient(via_link, 1, 7, .8);
  REQUIRE(fs::is_regular_file(actual / "1.pt"));
  REQUIRE(io::FileSnapshot::Read(decoy.artifact.path) == original);
  REQUIRE(chosen.artifact.sha256 != decoy.artifact.sha256);
  const auto& selected_path = chosen.artifact.path;
  const auto admission = std::make_shared<r::TrainingArtifactAdmission>(chosen.artifact);
  const auto& proof = admission->evidence();
  CHECK(proof->artifact_path() == selected_path);
  CHECK(proof->Matches(actual / "1.pt"));
  CHECK_FALSE(proof->Matches(decoy.artifact.path));
  admission->release_decoded_state();
  const auto decoded = admission->decode();
  CHECK(r::native_state_fingerprint(decoded->entries()) == chosen.artifact.content);
  const auto resolved = r::resolve_admitted_model_artifacts(*decoded, actual / "1.pt", {}, 0);
  CHECK(resolved.weights_path == actual / "1.pt");
  CHECK_THROWS(r::resolve_admitted_model_artifacts(*decoded, decoy.artifact.path, {}, 0));
  chosen.admission = admission;
  const auto saved = r::select_training_artifact(std::array{chosen, decoy},
                                                 r::TrainFinalPolicy::Off, r::ModelTask::Detection,
                                                 work, [](const auto&) { return evaluation(.8); });
  CHECK(saved.artifact.path == selected_path);
  CHECK(r::read_training_selection(work / "selected.json") == saved);
  fs::remove(work / "link");
  fs::create_directories(work / "child");
  fs::create_directory_symlink(work / "child", work / "link");
  CHECK_THROWS(admission->require_unchanged());
}

TEST_CASE(
    "immutable session generations retain complete previous files through each publication fault",
    kCheckpointTags) {
  for (auto step :
       {r::TrainingPublicationStep::Created, r::TrainingPublicationStep::PlanWritten,
        r::TrainingPublicationStep::ModelWritten, r::TrainingPublicationStep::ModelValidated,
        r::TrainingPublicationStep::Serialized, r::TrainingPublicationStep::Validated,
        r::TrainingPublicationStep::Synced, r::TrainingPublicationStep::Published,
        r::TrainingPublicationStep::Retained}) {
    test::ScopedTempDir temp("session-publication");
    SessionFixture fixture(temp.path());
    fixture.publish();
    const auto previous = fixture.manifest;
    REQUIRE_THROWS(fixture.publish([&](auto observed) {
      if (observed == step)
        throw std::runtime_error("injected publication failure");
    }));
    r::TrainingSessionAdmission surviving(fixture.checkpoint.path());
    CHECK(fs::exists(temp / previous.models.front().path));
    CHECK(surviving.model_count() == 3);
    CHECK(r::inspect_training_checkpoint(fixture.checkpoint.path()).checkpoint().resumable);
    CHECK(
        r::inspect_training_checkpoint(temp / previous.models.front().path).checkpoint().resumable);
  }
}

TEST_CASE(
    "Generation rollback and retirement stay in the leased session when its selected parent moves",
    kCheckpointTags) {
  const test::ScopedTempDir temp("session-directory-custody");
  const auto first = temp / "first", second = temp / "second", link = temp / "selected";
  for (const auto& directory : {first, second})
    fs::create_directories(directory / "child");
  fs::create_directory_symlink(first / "child", link);
  SessionFixture active(link / ".."), neighbor(second);
  for (auto* session : {&active, &neighbor}) {
    session->publish();
    session->publish();
  }
  const auto previous = active.manifest, untouched = neighbor.manifest;
  auto retarget_at = r::TrainingPublicationStep::Synced;
  SECTION("before the pointer write the private generation is discarded") {
  }
  SECTION("after the pointer write the committed generation survives retirement") {
    retarget_at = r::TrainingPublicationStep::Published;
  }
  REQUIRE_THROWS(active.publish([&](auto step) {
    if (step == retarget_at) {
      fs::remove(link);
      fs::create_directory_symlink(second / "child", link);
    }
  }));
  if (retarget_at == r::TrainingPublicationStep::Synced)
    CHECK(active.manifest == previous);
  else
    CHECK(active.manifest.previous_generation == previous.generation);
  const auto check_session = [](const fs::path& root, const r::TrainingSessionManifest& expected) {
    REQUIRE(r::TrainingSessionAdmission(root / "session.json").manifest() == expected);
    const auto generations = root / "generations";
    CHECK(std::distance(fs::directory_iterator(generations), fs::directory_iterator{}) == 2);
    const auto prior =
        r::read_training_manifest(generations / expected.previous_generation / "manifest.json");
    REQUIRE(prior.generation == expected.previous_generation);
    CHECK(io::sha256_hex(io::sha256_file(generations / prior.generation / "plan.cbor")) ==
          prior.plan_sha256);
    for (const auto& model : prior.models)
      CHECK(io::sha256_hex(io::sha256_file(root / model.path)) == model.sha256);
  };
  check_session(first, active.manifest);
  check_session(second, untouched);
  CHECK_THROWS(active.publish());
}

TEST_CASE(
    "run directories and weights resolve complete sessions while standalone weights retain "
    "Transfer",
    kCheckpointTags) {
  test::ScopedTempDir temp("session-selection");
  SessionFixture fixture(temp.path());
  fixture.publish();
  const auto weights = fixture.candidate(temp.path()).path;
  const auto session = fs::canonical(fixture.checkpoint.path());
  for (const auto& path :
       {temp.path(), session, weights, temp / fixture.manifest.models.front().path}) {
    const auto admission = r::inspect_training_checkpoint(path);
    CHECK(admission.checkpoint().resumable);
    CHECK(admission.checkpoint().transferable == (path != temp.path() && path != session));
    CHECK(admission.checkpoint().path == session);
    CHECK(admission.checkpoint().session_id == fixture.manifest.session_id);
    CHECK(admission.checkpoint().attempt_id == fixture.manifest.attempt_id);
    CHECK(admission.checkpoint().configuration == fixture.request);
    CHECK_NOTHROW(admission.RequireUnchanged());
  }
  const auto admission = r::inspect_training_checkpoint(weights);
  const auto generation = fixture.manifest.generation;
  fixture.manifest.attempt_id = "next-attempt";
  fixture.publish();
  CHECK(fixture.manifest.generation != generation);
  CHECK_THROWS(admission.RequireUnchanged());
  const auto latest = r::inspect_training_checkpoint(weights);
  CHECK(latest.checkpoint().session_id == fixture.manifest.session_id);
  CHECK(latest.checkpoint().session_id == admission.checkpoint().session_id);
  CHECK(latest.checkpoint().attempt_id == fixture.manifest.attempt_id);
  CHECK(latest.checkpoint().attempt_id != admission.checkpoint().attempt_id);
  CHECK(latest.checkpoint().resumable);
  CHECK(latest.checkpoint().transferable);
  std::ofstream(weights, std::ios::app) << "changed";
  CHECK_THROWS(latest.RequireUnchanged());
  const auto standalone = fixture.candidate(temp.path()).path;
  fs::remove(session);
  const auto transfer = r::inspect_training_checkpoint(standalone);
  CHECK(transfer.checkpoint().transferable);
  CHECK_FALSE(transfer.checkpoint().resumable);
  CHECK(transfer.checkpoint().session_id.empty());
  CHECK_FALSE(transfer.checkpoint().resume_error.empty());
  CHECK(transfer.checkpoint().path == fs::canonical(standalone));
  std::ofstream(session) << "{}";
  const auto damaged = r::inspect_training_checkpoint(standalone).checkpoint();
  CHECK_FALSE(damaged.resumable);
  CHECK(damaged.transferable);
  CHECK(damaged.session_id.empty());
  CHECK_FALSE(damaged.resume_error.empty());
  CHECK(damaged.path == transfer.checkpoint().path);
  CHECK_THROWS(r::inspect_training_checkpoint(temp.path()));
}

TEST_CASE("session leases retain old generations and reject missing replaced or mixed sets",
          kCheckpointTags) {
  test::ScopedTempDir temp("session-leases");
  SessionFixture fixture(temp.path());
  fixture.publish();
  auto lease = std::make_unique<r::TrainingSessionAdmission>(fixture.checkpoint.path());
  lease->release_decoded_state();
  CHECK_NOTHROW(lease->require_unchanged());
  CHECK(lease->model_count() == 3);
  REQUIRE_THROWS(lease->model(0));
  REQUIRE_THROWS(lease->continuation(0));
  REQUIRE_THROWS(lease->plan());
  const auto old = fixture.manifest;
  fixture.publish();
  fixture.publish();
  CHECK(fs::exists(temp / old.models.front().path));
  REQUIRE_THROWS(lease->require_unchanged());
  lease.reset();
  fixture.publish();
  CHECK_FALSE(fs::exists(temp / old.models.front().path));
  auto invalid = fixture.manifest;
  invalid.models.front().path =
      fs::path("generations") / invalid.previous_generation /
      ("model-" + std::to_string(invalid.models.front().model_id) + ".pt");
  REQUIRE_THROWS(r::validate_training_session_manifest(invalid));
  const auto last = temp / fixture.manifest.models.back().path;
  auto retained = r::TrainingSessionAdmission(fixture.checkpoint.path());
  retained.release_decoded_state();
  test::replace_with_identical_copy(last, temp / "replacement.pt");
  CHECK_THROWS(retained.require_unchanged());
  CHECK_NOTHROW(r::TrainingSessionAdmission(fixture.checkpoint.path()));
  auto bad_checksum = fixture.manifest;
  auto& checksum = bad_checksum.models.back().sha256;
  checksum.front() = checksum.front() == '0' ? '1' : '0';
  r::write_training_manifest(fixture.checkpoint.path(), bad_checksum);
  CHECK_THROWS(r::TrainingSessionAdmission(fixture.checkpoint.path()));
  r::write_training_manifest(fixture.checkpoint.path(), fixture.manifest);
  fs::remove(temp / fixture.manifest.models.front().path);
  REQUIRE_THROWS(r::TrainingSessionAdmission(fixture.checkpoint.path()));
}

TEST_CASE(
    "final selection rejects incomplete coefficients and failures preserve the prior frozen output",
    kMergeTags) {
  test::ScopedTempDir temp("native-selection-failures");
  std::array candidates{ingredient(temp.path(), 2, 1, .8), ingredient(temp.path(), 1, 2, .8)};
  candidates[0].artifact.epoch = 2;
  candidates[1].artifact.epoch = 3;
  const auto evaluate = [](const auto&) {
    return evaluation(.9);
  };
  const auto old = r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                               r::ModelTask::Detection, temp.path(), evaluate);
  CHECK(old.artifact.model_id == 2);
  const auto reject = [&](double coefficient) {
    candidates[1].coefficient = coefficient;
    // CLEANUP-IGNORE: Invalid coefficient tests independently require rejection to preserve distinct previously selected artifacts.
    REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Explicit,
                                               r::ModelTask::Detection, temp.path(), evaluate));
    CHECK(r::read_training_selection(temp / "selected.json") == old);
  };
  reject(-1);
  reject(std::numeric_limits<double>::quiet_NaN());
  reject(std::numeric_limits<double>::infinity());
  candidates[1].coefficient = 1;
  REQUIRE_THROWS(
      r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection,
                                  temp.path(), [](const auto&) -> r::EvalSummary {
                                    throw std::runtime_error("selection evaluation failed");
                                  }));
  REQUIRE_THROWS(r::select_training_artifact(
      candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection, temp.path(),
      [](const auto&) { return evaluation(std::numeric_limits<double>::quiet_NaN()); }));
  CHECK(r::read_training_selection(temp / "selected.json") == old);
  candidates[1].artifact.weights = r::EvaluatedWeights::Ema;
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                             r::ModelTask::Detection, temp.path(), evaluate));
  candidates[1].artifact.weights = r::EvaluatedWeights::Ordinary;
  candidates[1].artifact.model_id = candidates[0].artifact.model_id;
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                             r::ModelTask::Detection, temp.path(), evaluate));
  CHECK(fs::exists(candidates[0].artifact.path));
  CHECK(fs::exists(candidates[1].artifact.path));
}

TEST_CASE("identical native content is one greedy ingredient even through separate saved files",
          kMergeTags) {
  test::ScopedTempDir temp("native-content-identity");
  // CLEANUP-IGNORE: Different selection policies independently assert equal content across separately named artifact inputs before distinct publication behavior.
  std::array candidates{ingredient(temp.path(), 1, 3, .5), ingredient(temp.path(), 2, 3, .5)};
  CHECK(candidates[0].artifact.content == candidates[1].artifact.content);
  std::size_t calls = 0;
  const auto select_without_evaluation = [&] {
    auto result =
        r::select_training_artifact(candidates, r::TrainFinalPolicy::ValidationGreedy,
                                    r::ModelTask::Detection, temp.path(), [&](const auto&) {
                                      ++calls;
                                      return evaluation(.9);
                                    });
    CHECK(calls == 0);
    return result;
  };
  const auto selected = select_without_evaluation();
  CHECK(selected.ingredients.size() == 1);
  CHECK(selected.artifact.model_id == 1);
  for (auto& candidate : candidates) {
    auto proof = std::make_shared<r::TrainingArtifactAdmission>(candidate.artifact);
    proof->release_decoded_state();
    candidate.admission = std::move(proof);
  }
  const auto retained = select_without_evaluation();
  CHECK(retained == selected);
}

TEST_CASE("session admission rejects a partial or mixed model set before replacing its pointer",
          kCheckpointTags) {
  test::ScopedTempDir temp("session-mixed-set");
  SessionFixture fixture(temp.path());
  fixture.publish();
  const auto previous = fixture.manifest;
  for (std::size_t model = 0; model < previous.models.size(); ++model) {
    fixture.corrupt_model = model;
    REQUIRE_THROWS(fixture.publish());
    r::TrainingSessionAdmission current(fixture.checkpoint.path());
    CHECK(current.manifest() == previous);
    for (const auto& file : previous.models)
      CHECK(io::sha256_hex(io::sha256_file(temp / file.path)) == file.sha256);
  }
  fixture.corrupt_model.reset();
  for (const auto step :
       {r::TrainingPublicationStep::ModelWritten, r::TrainingPublicationStep::ModelValidated}) {
    for (std::size_t model = 0; model < previous.models.size(); ++model) {
      std::size_t visited = 0;
      REQUIRE_THROWS(fixture.publish([&](auto observed) {
        if (observed == step && visited++ == model)
          throw std::runtime_error("partial model set");
      }));
      CHECK(r::TrainingSessionAdmission(fixture.checkpoint.path()).manifest() == previous);
    }
  }
  std::vector<std::unique_ptr<r::TrainingSessionAdmission>> readers;
  for (int count = 0; count < 16; ++count)
    readers.push_back(std::make_unique<r::TrainingSessionAdmission>(fixture.checkpoint.path()));
  REQUIRE_THROWS(r::TrainingSessionAdmission(fixture.checkpoint.path()));
  readers.erase(readers.begin());
  CHECK_NOTHROW(r::TrainingSessionAdmission(fixture.checkpoint.path()));
}

TEST_CASE("native artifact metadata remains authoritative under misleading legacy directory names",
          kCheckpointTags) {
  test::ScopedTempDir temp("output-seg-med");
  const auto candidate = ingredient(temp.path(), 1, 2, .5);
  CHECK(r::resolve_model_state(candidate.artifact.path, {}, 0).artifacts.config.preset_name ==
        "rf-detr-nano");
  auto unnamed = r::decode_native_model_state(candidate.artifact.path);
  unnamed.metadata.preset_name.clear();
  const auto path = temp / "checkpoint.pt";
  r::save_native_checkpoint(path, unnamed);
  CHECK(r::resolve_model_state(path, {}, 0).artifacts.config.preset_name == "rf-detr-nano");
  unnamed.metadata.native_configuration.clear();
  CHECK_THROWS(r::save_native_checkpoint(path, unnamed));
  CHECK(r::resolve_model_state(path, {}, 0).artifacts.config.preset_name == "rf-detr-nano");
}

TEST_CASE("native averaging checks mixed storage and invalid inputs before receiver mutation",
          kMergeTags) {
  std::vector<r::NormalizedModelStateEntry> a{{"half", torch::ones({2}, torch::kFloat16)},
                                              {"double", torch::ones({2}, torch::kFloat64)},
                                              {"integer", torch::ones({2}, torch::kInt64)}};
  auto b = a;
  for (auto& entry : b)
    entry.tensor = entry.tensor.clone();
  const std::array inputs{&a, &b};
  r::NativeModelAverage average;
  average.prepare(inputs, std::array{1., 1.});
  CHECK(average.values()[0].tensor.scalar_type() == torch::kFloat32);
  CHECK(average.values()[1].tensor.scalar_type() == torch::kFloat64);
  average.install(inputs);
  b[1].tensor.fill_(std::numeric_limits<double>::infinity());
  REQUIRE_THROWS(average.prepare(inputs, std::array{1., 0.}));
  REQUIRE_THROWS(average.prepare(inputs, std::array{1., 1.}));
  REQUIRE_THROWS(average.install(inputs));
  CHECK(torch::equal(a[1].tensor, torch::ones({2}, torch::kFloat64)));
  b[1].tensor.fill_(1);
  b[2].tensor.fill_(2);
  REQUIRE_THROWS(average.prepare(inputs, std::array{1., 1.}));
  CHECK(torch::equal(a[2].tensor, torch::ones({2}, torch::kInt64)));
}

TEST_CASE("selection retires unpublished trials and preserves every committed artifact",
          kMergeTags) {
  test::ScopedTempDir temp("native-trial-custody");
  const std::array candidates{ingredient(temp.path(), 1, 1, .8), ingredient(temp.path(), 2, 2, .7),
                              ingredient(temp.path(), 3, 3, .6)};
  const auto inventory = [&] {
    std::vector<fs::path> paths;
    for (const auto& entry : fs::directory_iterator(temp.path())) {
      const auto name = entry.path().filename().string();
      // Bundle lock inodes outlive retired artifacts so concurrent admissions
      // and publications continue to synchronize on the same lock.
      if (name.starts_with("selection-") && !name.ends_with(".classes.lock"))
        paths.push_back(entry.path());
    }
    return paths;
  };
  for (int repeat = 0; repeat < 3; ++repeat) {
    const auto selected = r::select_training_artifact(
        candidates, r::TrainFinalPolicy::ValidationGreedy, r::ModelTask::Detection, temp.path(),
        [](const auto&) { return evaluation(.1); });
    CHECK(inventory().empty());
    REQUIRE_THROWS(r::select_training_artifact(
        candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection, temp.path(),
        [](const auto&) -> r::EvalSummary { throw std::runtime_error("evaluation failure"); }));
    REQUIRE_THROWS(r::select_training_artifact(
        candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection, temp.path(),
        [](const auto&) { return evaluation(std::numeric_limits<double>::quiet_NaN()); }));
    CHECK(inventory().empty());
    CHECK(r::read_training_selection(temp / "selected.json") == selected);
  }
  double metric = .8;
  const auto first =
      r::select_training_artifact(candidates, r::TrainFinalPolicy::ValidationGreedy,
                                  r::ModelTask::Detection, temp.path(), [&](const auto&) {
                                    metric += .05;
                                    return evaluation(metric);
                                  });
  REQUIRE(inventory().size() == 1);
  CHECK(fs::exists(first.artifact.path));
  r::ArtifactEvidence first_deployment;
  REQUIRE(r::read_training_selection(temp / "selected.json", &first_deployment) == first);
  first_deployment.RequireNamedSourcesUnchanged({});
  const auto second =
      r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection,
                                  temp.path(), [](const auto&) { return evaluation(.5); });
  CHECK(inventory().size() == 2);
  CHECK_THROWS(first_deployment.RequireNamedSourcesUnchanged({}));
  CHECK(fs::exists(first.artifact.path));
  CHECK(fs::exists(second.artifact.path));
  fs::create_directory(temp / "selected.json.staging");
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform,
                                             r::ModelTask::Detection, temp.path(),
                                             [](const auto&) { return evaluation(.7); }));
  CHECK(inventory().size() == 2);
  CHECK(r::read_training_selection(temp / "selected.json") == second);
  for (const auto& candidate : candidates)
    CHECK(fs::exists(candidate.artifact.path));
}

TEST_CASE("periodic duplicate admissions retain all logical ingredient identities", kMergeTags) {
  test::ScopedTempDir temp("native-duplicate-admission");
  const auto first = ingredient(temp.path(), 1, 3, .5);
  std::vector<r::TrainingSelectionCandidate> candidates(r::kMaximumTrainingModels, first);
  for (std::size_t index = 0; index < candidates.size(); ++index)
    candidates[index].artifact.model_id = index + 1;
  const auto selected =
      r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection,
                                  temp.path(), [](const auto&) { return evaluation(.5); });
  REQUIRE(selected.ingredients.size() == r::kMaximumTrainingModels);
  for (std::size_t index = 0; index < candidates.size(); ++index)
    CHECK(selected.ingredients[index].model_id == index + 1);
  candidates.back().artifact.sha256 = std::string(64, '0');
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                             r::ModelTask::Detection, temp.path(),
                                             [](const auto&) { return evaluation(.5); }));
  candidates.back() = first;
  candidates.back().artifact.model_id = r::kMaximumTrainingModels;
  candidates.back().artifact.path = temp / "distinct.pt";
  fs::copy_file(first.artifact.path, candidates.back().artifact.path);
  std::ofstream(candidates.back().artifact.path, std::ios::binary | std::ios::app) << "changed";
  REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                             r::ModelTask::Detection, temp.path(),
                                             [](const auto&) { return evaluation(.5); }));
}

TEST_CASE("artifact evidence survives decoded readers and rejects identical named-file replacement",
          kCheckpointTags) {
  test::ScopedTempDir temp("artifact-retained-evidence");
  const auto candidate = ingredient(temp.path(), 1, 3, .5);
  r::TrainingArtifactAdmission admission(candidate.artifact);
  auto reader = admission.decode();
  const std::weak_ptr<const r::DecodedNativeModelState> decoded = reader;
  CHECK(admission.evidence()->file()->sha256 == reader->class_artifact->file()->sha256);
  admission.release_decoded_state();
  CHECK_FALSE(decoded.expired());
  CHECK(reader->entries().front().tensor.item<double>() == 3);
  reader.reset();
  CHECK(decoded.expired());
  CHECK_NOTHROW(admission.require_matches(candidate.artifact));
  r::TrainingSelection selected;
  selected.artifact = candidate.artifact;
  selected.validation = *candidate.artifact.evaluation;
  selected.best_individual_metric = *candidate.artifact.selection_metric;
  selected.ingredients.push_back({candidate.artifact.model_id, candidate.artifact.sha256, 1});
  r::publish_training_selection(temp / "selected.json", selected, admission);
  CHECK(decoded.expired());
  CHECK(r::read_training_selection(temp / "selected.json") == selected);
  test::replace_with_identical_copy(candidate.artifact.path, temp / "replacement.pt");
  REQUIRE_THROWS(admission.require_unchanged());
  REQUIRE_THROWS(admission.decode());
  REQUIRE_THROWS(r::publish_training_selection(temp / "selected.json", selected, admission));
  CHECK(r::read_training_selection(temp / "selected.json") == selected);
}

TEST_CASE("session publication retains only its unchanged current candidate evidence",
          kCheckpointTags) {
  test::ScopedTempDir temp("session-candidate-evidence");
  SessionFixture fixture(temp.path());
  std::vector<std::weak_ptr<const r::TrainingArtifactAdmission>> proofs;
  for (auto& model : fixture.manifest.models) {
    auto candidate =
        ingredient(temp.path(), model.model_id, static_cast<double>(model.model_id), .5);
    candidate.artifact.configuration = fixture.manifest.configuration;
    candidate.artifact.validation = fixture.manifest.validation;
    model.best = candidate.artifact;
    auto admission = std::make_shared<r::TrainingArtifactAdmission>(candidate.artifact);
    admission->release_decoded_state();
    proofs.push_back(admission);
    fixture.admissions.push_back(std::move(admission));
  }
  fixture.publish();
  fixture.admissions.clear();
  fixture.publish();
  for (const auto& proof : proofs)
    CHECK_FALSE(proof.expired());
  // A replaced logical best retires the prior proof, while the individual file survives.
  const auto previous = fixture.manifest.models.front().best->path;
  auto replacement = ingredient(temp.path(), 100, 8, .7);
  replacement.artifact.model_id = fixture.manifest.models.front().model_id;
  replacement.artifact.configuration = fixture.manifest.configuration;
  replacement.artifact.validation = fixture.manifest.validation;
  fixture.manifest.models.front().best = replacement.artifact;
  fixture.publish();
  CHECK(proofs.front().expired());
  CHECK_FALSE(proofs.back().expired());
  CHECK(fs::exists(previous));
  r::TrainingSessionAdmission inspected(fixture.checkpoint.path());
  const auto best = inspected.best_admission(0);
  inspected.release_decoded_state();
  CHECK_NOTHROW(best->require_matches(replacement.artifact));
  CHECK_NOTHROW(inspected.require_unchanged());
}

TEST_CASE("session shared candidate paths preserve logical IDs and reject conflicting facts",
          kCheckpointTags) {
  test::ScopedTempDir temp("session-shared-candidate");
  SessionFixture fixture(temp.path());
  const auto source = temp / "weights", other = temp / "other", alias = temp / "selected";
  const auto shared = fixture.candidate(source);
  static_cast<void>(ingredient(other, 1, 5, .5));
  fs::create_directory_symlink(source, alias);
  for (auto& model : fixture.manifest.models) {
    model.best = shared;
    model.best->model_id = model.model_id;
    model.best->attempt = model.model_id;
  }
  fixture.publish();
  const auto previous = fixture.manifest;
  fixture.manifest.models[1].best->path = alias / shared.path.filename();
  const auto retarget = [&](const auto& directory) {
    fs::remove(alias);
    fs::create_directory_symlink(directory, alias);
  };
  SECTION("each name survives shared admission and release of decoded state") {
    fixture.publish();
    r::TrainingSessionAdmission admitted(fixture.checkpoint.path());
    for (std::size_t index = 0; index < admitted.model_count(); ++index) {
      CHECK(admitted.manifest().models[index].best == fixture.manifest.models[index].best);
      CHECK(admitted.best_admission(index) == admitted.best_admission(0));
    }
    admitted.release_decoded_state();
    REQUIRE_NOTHROW(admitted.require_unchanged());
    retarget(other);
    CHECK_NOTHROW(admitted.best_admission(0)->require_matches(shared));
    CHECK_THROWS(admitted.require_unchanged());
    retarget(source);
    CHECK_NOTHROW(admitted.require_unchanged());
  }
  SECTION("retargeting a secondary name before the pointer write preserves the earlier session") {
    REQUIRE_THROWS(fixture.publish([&](auto step) {
      if (step == r::TrainingPublicationStep::Synced)
        retarget(other);
    }));
    CHECK(r::TrainingSessionAdmission(fixture.checkpoint.path()).manifest() == previous);
  }
  SECTION("conflicting logical facts on shared weights are refused") {
    ++fixture.manifest.models.back().best->epoch;
    REQUIRE_THROWS(fixture.publish());
    CHECK(r::TrainingSessionAdmission(fixture.checkpoint.path()).manifest() == previous);
  }
}

TEST_CASE(
    "each named equal-content artifact and late companion is checked before selection publication",
    kMergeTags) {
  test::ScopedTempDir temp("selection-named-evidence");
  // CLEANUP-IGNORE: Different selection policies independently assert equal content across separately named artifact inputs before distinct publication behavior.
  std::array candidates{ingredient(temp.path(), 1, 3, .5), ingredient(temp.path(), 2, 3, .5)};
  CHECK(candidates[0].artifact.content == candidates[1].artifact.content);
  const auto selected =
      r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection,
                                  temp.path(), [](const auto&) { return evaluation(.5); });
  REQUIRE(selected.ingredients.size() == 2);
  CHECK(selected.ingredients[0].model_id == 1);
  CHECK(selected.ingredients[1].model_id == 2);
  SECTION("a new companion on either distinct file invalidates the trial") {
    for (const auto& candidate : candidates) {
      const auto companion = r::class_companion_path(candidate.artifact.path);
      REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform,
                                                 r::ModelTask::Detection, temp.path(),
                                                 [&](const auto&) {
                                                   std::ofstream(companion) << "late companion";
                                                   return evaluation(.6);
                                                 }));
      fs::remove(companion);
      CHECK(r::read_training_selection(temp / "selected.json") == selected);
    }
  }
  SECTION("equal content in another file cannot supply its proof") {
    candidates[1].admission =
        std::make_shared<r::TrainingArtifactAdmission>(candidates[0].artifact);
    REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Off,
                                               r::ModelTask::Detection, temp.path(),
                                               [](const auto&) { return evaluation(.5); }));
  }
  SECTION("two spellings of one ingredient remain admitted through soup evaluation") {
    const auto other = temp / "other", alias = temp / "alias";
    static_cast<void>(ingredient(other, 1, 8, .7));
    fs::create_directory_symlink(temp.path(), alias);
    candidates[1].artifact = candidates[0].artifact;
    candidates[1].artifact.model_id = 2;
    candidates[1].artifact.path = alias / candidates[0].artifact.path.filename();
    fs::path trial;
    REQUIRE_THROWS(r::select_training_artifact(candidates, r::TrainFinalPolicy::Uniform,
                                               r::ModelTask::Detection, temp.path(),
                                               [&](const auto& path) {
                                                 trial = path;
                                                 fs::remove(alias);
                                                 fs::create_directory_symlink(other, alias);
                                                 return evaluation(.6);
                                               }));
    REQUIRE_FALSE(trial.empty());
    CHECK_FALSE(fs::exists(trial));
    CHECK(r::read_training_selection(temp / "selected.json") == selected);
  }
}

TEST_CASE("last session publication checks include retained candidates and all generation files",
          kCheckpointTags) {
  for (const auto target : {0, 1, 2}) {
    test::ScopedTempDir temp("session-late-evidence");
    SessionFixture fixture(temp.path());
    auto candidate = fixture.candidate(temp.path());
    fixture.manifest.models.front().best = candidate;
    fixture.publish();
    const auto previous = fixture.manifest;
    fs::path changed;
    const auto change_before_publication = [&](auto step) {
      if (step != r::TrainingPublicationStep::Synced)
        return;
      if (target == 0)
        changed = candidate.path.string() + ".classes.json";
      else {
        for (const auto& entry : fs::directory_iterator(temp / "generations")) {
          if (entry.path().filename() == previous.generation ||
              entry.path().filename() == previous.previous_generation)
            continue;
          changed = entry.path() / (target == 1 ? "model-1.pt.classes.json" : "plan.cbor");
        }
      }
      REQUIRE_FALSE(changed.empty());
      std::ofstream(changed, std::ios::binary | std::ios::app) << "late change";
    };
    REQUIRE_THROWS(fixture.publish(change_before_publication));
    if (target == 0)
      fs::remove(changed);
    CHECK(r::TrainingSessionAdmission(fixture.checkpoint.path()).manifest() == previous);
    for (const auto& model : previous.models)
      CHECK(fs::exists(temp / model.path));
  }
}

TEST_CASE("Selection requires the task metric and exact joint topology before averaging",
          "[rfdetr][training][merge][keypoints]") {
  auto summary = evaluation(.9);
  summary.keypoint.emplace();
  summary.keypoint->available = true;
  summary.keypoint->ap = .25;
  CHECK(r::training_selection_metric(summary, r::ModelTask::Keypoints) == .25);
  CHECK(r::training_selection_metric(summary, r::ModelTask::Detection) == .9);
  summary.keypoint->available = false;
  REQUIRE_THROWS(r::training_selection_metric(summary, r::ModelTask::Keypoints));
  summary.keypoint.reset();
  REQUIRE_THROWS(r::training_selection_metric(summary, r::ModelTask::Keypoints));
  auto config = r::native_config_from_preset(
      *r::find_model_preset_by_weight_filename("rf-detr-keypoint-preview-xlarge.pth"));
  config.num_classes = 2;
  config.keypoints_per_class = {2, 0};
  namespace catalog = mmltk::backend::data::catalog;
  catalog::OrderedClassCatalog record;
  record.names = {{"marker"}};
  record.keypoints =
      std::vector{catalog::ClassKeypointSchema{{"left", "right"}, {{0, 1}}, {1, 0}, {.1, .2}}};
  const auto layout = r::native_training_class_layout(catalog::ClassCatalog(record));
  r::NativeCheckpointMetadata a;
  a.preset_name = config.preset_name;
  a.num_classes = config.num_classes;
  a.num_queries = config.num_queries;
  a.num_select = config.num_select;
  a.native_configuration = r::encode_checkpoint_configuration(config);
  a.class_layout = layout;
  auto b = a;
  CHECK(r::same_native_model_semantics(a, b));
  b.class_layout.foreground.keypoints->front().oks_sigmas.front() = .3;
  CHECK_FALSE(r::same_native_model_semantics(a, b));
  b = a;
  config.keypoints_per_class = {1, 0};
  b.native_configuration = r::encode_checkpoint_configuration(config);
  CHECK_FALSE(r::same_native_model_semantics(a, b));
  REQUIRE_THROWS(r::require_checkpoint_model_topology(config, a));
}

TEST_CASE("selection keeps only unanimous lineage among actual averaging contributors",
          "[model][rfdetr][training][merge][encoder_pretraining]") {
  const r::EncoderPretrainingProvenance lineage{"merge.fixture", std::string(40, 'a'),
                                                std::string(64, 'b'), 3};
  auto other = lineage;
  other.adaptation_revision = 4;
  for (const auto& second : {std::optional{lineage}, std::optional{other},
                             std::optional<r::EncoderPretrainingProvenance>{}}) {
    const test::ScopedTempDir root("merge-lineage");
    std::array candidates{ingredient(root.path(), 1, 1, .8, false, lineage),
                          ingredient(root.path(), 2, 5, .7, false, second)};
    const auto evaluate = [](const auto&) {
      return evaluation(.6);
    };
    const auto individual = r::select_training_artifact(
        candidates, r::TrainFinalPolicy::Off, r::ModelTask::Detection, root.path(), evaluate);
    CHECK(r::decode_native_model_state(individual.artifact.path).metadata.encoder_pretraining ==
          lineage);
    const auto average = r::select_training_artifact(
        candidates, r::TrainFinalPolicy::Uniform, r::ModelTask::Detection, root.path(), evaluate);
    CHECK(r::decode_native_model_state(average.artifact.path).metadata.encoder_pretraining ==
          (second == lineage ? second : std::nullopt));
    candidates[0].coefficient = 0;
    candidates[1].coefficient = 1;
    const auto sole = r::select_training_artifact(candidates, r::TrainFinalPolicy::Explicit,
                                                  r::ModelTask::Detection, root.path(), evaluate);
    CHECK(r::decode_native_model_state(sole.artifact.path).metadata.encoder_pretraining == second);
  }
}

TEST_CASE("session manifests migrate absent launch fields without weakening admission",
          "[model][rfdetr][training][session][encoder_pretraining]") {
  const test::ScopedTempDir root("legacy-session-request");
  SessionFixture fixture(root.path());
  fixture.publish();
  const auto path = root / "session.json";
  std::ifstream input(path);
  auto document = nlohmann::json::parse(input);
  input.close();
  document["request"].erase("from_scratch");
  document["request"].erase("encoder_weights_path");
  const auto write = [&](const auto& value) {
    std::ofstream(path, std::ios::trunc) << value.dump();
  };
  write(document);
  const auto legacy = r::read_training_manifest(path);
  CHECK_FALSE(legacy.request.from_scratch);
  CHECK(legacy.request.encoder_weights_path.empty());
  REQUIRE_NOTHROW(r::TrainingSessionAdmission(path));
  for (const auto* field : {"from_scratch", "encoder_weights_path"}) {
    auto invalid = document;
    invalid["request"][field] = nullptr;
    write(invalid);
    REQUIRE_THROWS(r::read_training_manifest(path));
  }
  auto missing = document;
  missing["request"].erase("epochs");
  write(missing);
  REQUIRE_THROWS(r::read_training_manifest(path));
  document["request"]["unknown"] = true;
  write(document);
  REQUIRE_THROWS(r::read_training_manifest(path));
}
