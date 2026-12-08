#include "src/frameworks/serialization/reflected_json.h"
#include <catch2/matchers/catch_matchers_string.hpp>
#include "src/controller/services/training/train_run_store.h"
#include "src/backend/models/rfdetr/training/telemetry_writer.h"
#include "src/test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <fstream>
#include <array>
#include <future>
#include <set>
using mmltk::controller::services::TrainRunStore;
namespace {
void test_current_training_history_pages_and_attempt_configuration() {
 namespace r = mmltk::backend::models::rfdetr;
 mmltk::testsupport::ScopedTempDir temp{"mmltk-training-history"};
 r::TrainingRun run;
 run.configuration.train_compiled_path = temp.path() / "train.bin";
 run.configuration.val_compiled_path = temp.path() / "val.bin";
 run.configuration.weights_path = temp.path() / "weights.pt";
 run.configuration.output_dir = temp.path();
 r::TrainingTelemetryWriter writer(run);
 r::TrainingMetricProgress progress;
 progress.phase = r::TrainingPhase::Starting;
 progress.total_images = 35;
 writer.Submit(progress, r::TrainingRecordRole::Boundary);
 for (int epoch = 0; epoch < 4; ++epoch) {
  progress.epoch = epoch;
  progress.completed_images = 35;
  progress.phase = r::TrainingPhase::EpochComplete;
  progress.scalars.total = 4.0 - epoch;
  writer.Submit(progress, r::TrainingRecordRole::Epoch);
 }
 progress.phase = r::TrainingPhase::Completed;
 writer.Finish(progress, {.history_size = 4});
 writer.Close();
 INFO(writer.persistence().error);
 TrainRunStore store;
 const auto opened = store.Open(temp.path());
 REQUIRE(opened.run.has_value());
 CHECK(opened.checkpoint_path == std::filesystem::canonical(temp.path()) / "session.json");
 const auto& manifest = *opened.run;
 REQUIRE(manifest.configuration == run.configuration);
 REQUIRE(manifest.attempt_id == writer.attempt_id());
 std::uint64_t cursor = 0;
 std::optional<r::TrainingRecord> last;
 std::ifstream history(temp.path() / "metrics.jsonl");
 REQUIRE(history.good());
 do {
  auto page = store.Read({store.generation(), cursor, 1});
  REQUIRE(page.records.size() <= 1);
  if (page.records.empty()) break;
  REQUIRE(page.next_cursor > cursor);
  cursor = page.next_cursor;
  last = page.records.back();
  std::string line;
  REQUIRE(static_cast<bool>(std::getline(history, line)));
  const auto persisted = mmltk::frameworks::serialization::decode_reflected_json<r::TrainingRecord>(line, {.max_bytes = r::kTrainingRecordBytes, .max_items = 8192U, .max_depth = 32U});
  CHECK(*last == persisted);
  if (last->progress.phase == r::TrainingPhase::Starting) CHECK(last->attempt_configuration == run.configuration);
  if (!page.more) break;
 } while (true);
 REQUIRE(last.has_value());
 REQUIRE(last->role == r::TrainingRecordRole::Terminal);
 REQUIRE(last->progress.phase == r::TrainingPhase::Completed);
 REQUIRE(last->attempt_id == manifest.attempt_id);
 REQUIRE(last->format_version == 3);
 REQUIRE(last->progress.completed_images == 35);
 REQUIRE(last->progress.total_images == 35);
 REQUIRE_THROWS(store.Read({store.generation() + 1, 0, 1}));
 REQUIRE_THROWS(store.Read({store.generation(), 1, 1}));
 REQUIRE_THROWS(store.Read({store.generation(), 0, 0}));
 {
  std::ofstream partial(temp.path() / "metrics.jsonl", std::ios::app);
  partial << "{\"format_version\":";
 }
 const auto partial = store.Read({store.generation(), cursor, 1});
 REQUIRE(partial.records.empty());
 REQUIRE(partial.next_cursor == cursor);
 {
  std::ofstream malformed(temp.path() / "metrics.jsonl", std::ios::app);
  malformed << "999}\n";
 }
 REQUIRE_THROWS(store.Read({store.generation(), cursor, 1}));
 {
  std::ofstream oversized(temp.path() / "metrics.jsonl", std::ios::trunc);
  oversized << std::string(r::kTrainingRecordBytes + 1U, ' ') << '\n';
 }
 REQUIRE_THROWS_WITH(store.Read({store.generation(), 0, 1}), Catch::Matchers::ContainsSubstring("training history record exceeds byte limit"));
 const auto fresh = TrainRunStore::ResolveOutput(temp.path());
 REQUIRE(fresh != temp.path());
 REQUIRE(fresh.filename() == "run-0001");
 REQUIRE(std::filesystem::is_directory(fresh / ".mmltk-run-claim"));
 r::TrainingCheckpoint continuation;
 continuation.path = temp.path() / "session.json";
 continuation.resumable = true;
 continuation.session_id = manifest.run_id;
 continuation.attempt_id = manifest.checkpoint_attempt_id;
 continuation.class_layout = manifest.class_layout;
 continuation.evaluated_weights = manifest.evaluated_weights;
 REQUIRE(TrainRunStore::ResolveOutput(temp.path(), continuation) == std::filesystem::absolute(temp.path()));
 continuation.attempt_id += "-different";
 REQUIRE(TrainRunStore::ResolveOutput(temp.path(), continuation).filename() == "run-0002");
 REQUIRE(TrainRunStore::ResolveOutput(fresh, continuation).filename() == "run-0001");
 const auto old_generation = store.generation();
 REQUIRE_FALSE(store.Open(fresh).run);
 REQUIRE_FALSE(store.run());
 REQUIRE_THROWS(store.Read({old_generation, 0, 1}));
}
}  // namespace
TEST_CASE("test_current_training_history_pages_and_attempt_configuration", "[gui][train][history]") { test_current_training_history_pages_and_attempt_configuration(); }
TEST_CASE("saved training format one is explicitly incompatible", "[gui][train][history]") {
 namespace r = mmltk::backend::models::rfdetr;
 mmltk::testsupport::ScopedTempDir temp{"training-old-format"};
 r::TrainingRun run;
 run.format_version = 1;
 run.run_id = "old-run";
 run.attempt_id = "old-attempt";
 std::ofstream(temp.path() / "metrics.jsonl");
 std::vector<std::byte> scratch(r::kTrainingManifestBytes);
 std::ofstream(temp.path() / "run.json") << mmltk::frameworks::serialization::reflected_json(run, scratch, {.max_bytes = r::kTrainingManifestBytes, .max_items = 65536, .max_depth = 32});
 TrainRunStore store;
 REQUIRE_THROWS_WITH(store.Open(temp.path()), Catch::Matchers::ContainsSubstring("unsupported or inconsistent training run format"));
}
TEST_CASE("automatic output reserves increasing directories across owners", "[gui][train][history]") {
 mmltk::testsupport::ScopedTempDir temp{"training-output-reservation"};
 const auto root = temp.path() / "output";
 CHECK(TrainRunStore::ResolveOutput(root, {}, true).filename() == "run-0001");
 std::filesystem::create_directory(root / "run-0041");
 std::ofstream(root / "run-0042");
 std::filesystem::create_directory(root / "unrelated");
 CHECK(TrainRunStore::ResolveOutput(root, {}, true).filename() == "run-0043");
 std::array<std::future<std::filesystem::path>, 8> starts;
 for (auto& start : starts) start = std::async(std::launch::async, [&] { return TrainRunStore::ResolveOutput(root, {}, true); });
 std::set<std::filesystem::path> paths;
 for (auto& start : starts) {
  const auto path = start.get();
  CHECK(std::filesystem::is_directory(path / ".mmltk-run-claim"));
  CHECK(paths.insert(path).second);
 }
 CHECK(TrainRunStore::ResolveOutput(root, {}, true).filename() == "run-0052");
}
TEST_CASE("output opening distinguishes absent history and corrupt claimed history", "[gui][train][history]") {
 mmltk::testsupport::ScopedTempDir temp{"training-output-open"};
 TrainRunStore store;
 const auto empty = store.Open(temp.path());
 CHECK_FALSE(empty.run);
 std::ofstream(temp.path() / "notes.txt") << "unrelated";
 const auto unrelated = store.Open(temp.path());
 CHECK_FALSE(unrelated.run);
 CHECK(unrelated.generation > empty.generation);
 CHECK_THROWS(store.Read({unrelated.generation, 0, 1}));
 std::ofstream(temp.path() / "run.json") << "{}";
 CHECK_THROWS(store.Open(temp.path()));
}
TEST_CASE("training history pages retain scoped identities and reject replacement and truncation", "[gui][train][history]") {
 namespace r = mmltk::backend::models::rfdetr;
 namespace serial = mmltk::frameworks::serialization;
 mmltk::testsupport::ScopedTempDir temp("training-history-pages");
 r::TrainingRun run;
 run.run_id = "session";
 run.attempt_id = "attempt";
 run.sources = r::training_source_catalog(run.configuration);
 std::vector<std::byte> scratch(r::kTrainingManifestBytes);
 const auto encode = [&](const auto& value) { return serial::reflected_json(value, scratch, {.max_bytes = scratch.size(), .max_items = 65536, .max_depth = 32}).dump(); };
 std::ofstream(temp.path() / "run.json") << encode(run);
 const auto history = temp.path() / "metrics.jsonl";
 {
  std::ofstream stream(history);
  for (std::uint64_t index = 0; index < 67; ++index) {
   r::TrainingRecord record;
   record.run_id = run.run_id;
   record.attempt_id = run.attempt_id;
   record.sequence = index;
   record.role = r::TrainingRecordRole::Epoch;
   record.progress.phase = r::TrainingPhase::EpochComplete;
   record.progress.session_id = run.run_id;
   record.progress.model_id = index % 3 + 1;
   record.progress.scope = index % 3 == 0 ? r::TrainingRecordScope::SynchronizedSession : r::TrainingRecordScope::Model;
   stream << encode(record) << '\n';
  }
 }
 TrainRunStore store;
 const auto opened = store.Open(temp.path());
 std::uint64_t cursor = 0, seen = 0;
 for (const auto count : {32U, 32U, 3U}) {
  const auto page = store.Read({opened.generation, cursor, r::kTrainingHistoryPageSize});
  REQUIRE(page.records.size() == count);
  for (const auto& record : page.records) {
   CHECK(record.sequence == seen);
   CHECK(record.progress.model_id == seen % 3 + 1);
   CHECK(record.progress.session_id == run.run_id);
   ++seen;
  }
  CHECK(page.more == (seen < 67));
  cursor = page.next_cursor;
 }
 std::filesystem::copy_file(history, temp.path() / "replacement");
 std::filesystem::rename(temp.path() / "replacement", history);
 CHECK_THROWS_WITH(store.Read({opened.generation, cursor, 1}), Catch::Matchers::ContainsSubstring("replaced or truncated"));
 const auto reopened = store.Open(temp.path());
 CHECK_THROWS(store.Read({opened.generation, 0, 1}));
 std::ofstream(history, std::ios::trunc) << "";
 CHECK_THROWS_WITH(store.Read({reopened.generation, 0, 1}), Catch::Matchers::ContainsSubstring("replaced or truncated"));
}
TEST_CASE("saved training output admits complete selected provenance and rejects foreign selections", "[gui][train][history]") {
 namespace r = mmltk::backend::models::rfdetr;
 namespace serial = mmltk::frameworks::serialization;
 mmltk::testsupport::ScopedTempDir temp("training-selected-history");
 r::TrainingRun run;
 run.run_id = "session";
 run.attempt_id = "attempt";
 run.sources = r::training_source_catalog(run.configuration);
 r::TrainingSelection selected;
 selected.artifact.session_id = run.run_id;
 // CLEANUP-IGNORE: Independent persisted run and telemetry fixtures specify fixed artifact identity bytes before distinct publication checks.
 selected.artifact.path = "selected.pt";
 selected.artifact.initialization = selected.artifact.configuration = selected.artifact.content = selected.artifact.sha256 = selected.artifact.validation = std::string(64, 'a');
 selected.artifact.selection_metric = .5;
 selected.validation.bbox.ap = .5;
 selected.validation.bbox.available = true;
 selected.artifact.evaluation = selected.validation;
 selected.best_individual_metric = .5;
 selected.ingredients.push_back({0, std::string(64, 'a'), 1});
 std::vector<std::byte> scratch(r::kTrainingManifestBytes);
 const auto save = [&](const auto& value, const char* file) {
  std::ofstream(temp.path() / file) << serial::reflected_json(value, scratch, {.max_bytes = scratch.size(), .max_items = 65536, .max_depth = 32}).dump();
 };
 save(run, "run.json");
 save(selected, "selected.json");
 std::ofstream(temp.path() / "metrics.jsonl");
 TrainRunStore store;
 const auto opened = store.Open(temp.path());
 REQUIRE(opened.selected == selected);
 CHECK(opened.run->sources == run.sources);
 run.configuration.deployment.emplace();
 save(run, "run.json");
 r::TrainingProgressDocument terminal;
 terminal.record.run_id = terminal.record.progress.session_id = run.run_id;
 terminal.record.attempt_id = run.attempt_id;
 terminal.record.role = r::TrainingRecordRole::Terminal;
 terminal.record.progress.phase = r::TrainingPhase::Completed;
 terminal.record.progress.scope = r::TrainingRecordScope::SelectedOutput;
 terminal.record.progress.artifact = selected.artifact;
 terminal.record.progress.val = selected.validation;
 terminal.record.evaluated_weights = selected.artifact.weights;
 terminal.sources.catalog = run.sources;
 terminal.sources.selected = selected;
 terminal.final.emplace().selected = selected;
 terminal.sources.deployment = r::TrainingDeployment{.status = r::TrainingDeploymentStatus::Cancelled, .onnx_path = "selected.onnx"};
 save(terminal, "results.json");
 CHECK(store.Open(temp.path()).deployment == terminal.sources.deployment);
 terminal.sources.deployment->status = r::TrainingDeploymentStatus::Pending;
 save(terminal, "results.json");
 CHECK(store.Open(temp.path()).deployment == terminal.sources.deployment);
 auto& outcome = *terminal.sources.deployment;
 outcome.artifact = r::DeploymentArtifactFact{.precision = outcome.precision, .recipe = std::string(r::kDeploymentRecipe)};
 outcome.status = r::TrainingDeploymentStatus::Deployed;
 outcome.engine_path = "selected.engine";
 save(terminal, "results.json");
 CHECK(store.Open(temp.path()).deployment == terminal.sources.deployment);
 run.configuration.deployment->precision = r::DeploymentPrecision::Float32;
 save(run, "run.json");
 CHECK_THROWS_WITH(store.Open(temp.path()), Catch::Matchers::ContainsSubstring("attempt configuration"));
 run.configuration.deployment.reset();
 save(run, "run.json");
 CHECK_THROWS_WITH(store.Open(temp.path()), Catch::Matchers::ContainsSubstring("attempt configuration"));
 auto legacy = nlohmann::json::parse(mmltk::testsupport::read_text_file(temp.path() / "results.json"));
 legacy["sources"].erase("deployment");
 std::ofstream(temp.path() / "results.json") << legacy;
 const auto old_selection = store.Open(temp.path());
 CHECK(old_selection.selected == selected);
 CHECK_FALSE(old_selection.deployment);
 run.configuration.deployment.emplace();
 save(run, "run.json");
 outcome.artifact->recipe.clear();
 save(terminal, "results.json");
 CHECK_THROWS_WITH(store.Open(temp.path()), Catch::Matchers::ContainsSubstring("deployment provenance"));
 // Foreign terminal facts cannot attach to the current attempt, even when
 // their artifact recipe would be inadmissible in the current selection.
 terminal.record.attempt_id = "previous";
 save(terminal, "results.json");
 CHECK_FALSE(store.Open(temp.path()).deployment);
 // Exact Resume retains the published output even when the new attempt fails
 // before publishing another selection. A fresh run replaces that provenance.
 for (const bool resume : {true, false}) {
  auto next = run;
  next.configuration.output_dir = temp.path();
  if (resume) {
   next.configuration.resume_path = temp.path() / "session.json";
   next.source_checkpoint_attempt_id = run.attempt_id;
  } else
   next.run_id = "replacement";
  r::TrainingTelemetryWriter writer(next);
  r::TrainingMetricProgress progress;
  progress.session_id = next.run_id;
  progress.phase = r::TrainingPhase::Error;
  writer.Fail(progress);
  writer.Close();
  INFO(writer.persistence().error);
  REQUIRE_FALSE(writer.persistence().degraded);
  const auto replaced = store.Open(temp.path());
  REQUIRE(replaced.run);
  CHECK(replaced.run->run_id == next.run_id);
  CHECK(replaced.selected == (resume ? std::optional{selected} : std::nullopt));
  const auto page = store.Read({store.generation(), 0, 1});
  REQUIRE(page.records.size() == 1);
  CHECK(page.records.front().run_id == next.run_id);
 }
 save(run, "run.json");
 selected.artifact.session_id = "foreign";
 save(selected, "selected.json");
 CHECK_THROWS(store.Open(temp.path()));
 selected.artifact.session_id = run.run_id;
 selected.ingredients.push_back(selected.ingredients.front());
 save(selected, "selected.json");
 CHECK_THROWS(store.Open(temp.path()));
 std::filesystem::remove(temp.path() / "selected.json");
 CHECK_FALSE(store.Open(temp.path()).selected);
}
TEST_CASE("legacy history reopens and appends with owned request migration", "[gui][train_run_store][encoder_pretraining]") {
 namespace r = mmltk::backend::models::rfdetr;
 const mmltk::testsupport::ScopedTempDir root("legacy-run-history");
 r::TrainingRun run;
 run.configuration.train_compiled_path = "train.bin";
 run.configuration.val_compiled_path = "val.bin";
 run.configuration.weights_path = "removed-seed.pt";
 run.configuration.output_dir = root.path();
 {
  r::TrainingTelemetryWriter writer(run);
  r::TrainingMetricProgress starting;
  starting.phase = r::TrainingPhase::Starting;
  writer.Submit(starting, r::TrainingRecordRole::Boundary);
  writer.Finish({}, {});
  writer.Close();
  REQUIRE_FALSE(writer.persistence().degraded);
 }
 nlohmann::json legacy;
 {
  std::ifstream input(root.path() / "run.json");
  legacy = nlohmann::json::parse(input);
 }
 legacy.erase("encoder_pretraining");
 legacy["configuration"]["validation_loss"] = true;
 legacy["configuration"].erase("from_scratch");
 legacy["configuration"].erase("encoder_weights_path");
 const auto write = [&](const auto& document) { std::ofstream(root.path() / "run.json", std::ios::trunc) << document.dump(); };
 write(legacy);
 std::vector<nlohmann::json> records;
 {
  std::ifstream history(root.path() / "metrics.jsonl");
  std::string line;
  while (std::getline(history, line)) {
   auto record = nlohmann::json::parse(line);
   if (record.contains("attempt_configuration") && !record["attempt_configuration"].is_null()) {
    record["attempt_configuration"]["validation_loss"] = false;
    record["attempt_configuration"].erase("from_scratch");
    record["attempt_configuration"].erase("encoder_weights_path");
   }
   record["progress"].erase("evaluation_purpose");
   if (record["role"] == "Terminal") record["progress"]["val_loss"] = 2.75;
   if (record["role"] == "Boundary") {
    auto old_validation = record;
    old_validation["role"] = "Live";
    old_validation["progress"]["phase"] = "Validate";
    old_validation["progress"]["completed_images"] = 32;
    old_validation["progress"]["total_images"] = 32;
    old_validation.erase("attempt_configuration");
    records.push_back(std::move(record));
    record = std::move(old_validation);
   }
   records.push_back(std::move(record));
  }
 }
 {
  std::ofstream history(root.path() / "metrics.jsonl", std::ios::trunc);
  for (const auto& record : records) history << record.dump() << '\n';
 }
 TrainRunStore store;
 const auto opened = store.Open(root.path());
 REQUIRE(opened.run);
 CHECK_FALSE(opened.run->configuration.from_scratch);
 CHECK(opened.run->configuration.encoder_weights_path.empty());
 CHECK_FALSE(opened.run->encoder_pretraining);
 const auto page = store.Read({store.generation(), 0, 32});
 REQUIRE(page.records.size() == records.size());
 REQUIRE(page.records.front().attempt_configuration);
 CHECK_FALSE(page.records.front().attempt_configuration->from_scratch);
 REQUIRE(page.records.back().progress.val_loss == 2.75);
 REQUIRE(page.records[1].progress.phase == r::TrainingPhase::Validate);
 CHECK_FALSE(page.records[1].progress.evaluation_purpose);
 CHECK(page.records[1].progress.completed_images == 32);
 // progress.json and results.json use the same envelope. Starting contains a
 // saved configuration; terminal history can contain a recorded loss.
 for (const auto* name : {"progress.json", "results.json"}) {
  std::ifstream input(root.path() / name);
  auto document = nlohmann::json::parse(input);
  for (const auto& record : records) {
   document["record"] = record;
   const auto decoded = r::decode_training_progress_document_json(document.dump());
   REQUIRE(decoded);
   CHECK(decoded->record == r::decode_training_record_json(record.dump()));
  }
  document["record"] = records.front();
  document["record"]["attempt_configuration"]["validation_loss"] = 1;
  CHECK_THROWS(r::decode_training_progress_document_json(document.dump()));
  CHECK_THROWS(r::decode_training_record_json(document["record"].dump()));
 }
 for (const auto* name : {"from_scratch", "encoder_weights_path", "validation_loss"}) {
  auto malformed = legacy;
  malformed["configuration"][name] = nullptr;
  write(malformed);
  CHECK_THROWS(store.Open(root.path()));
 }
 auto malformed = legacy;
 malformed["configuration"].erase("epochs");
 write(malformed);
 CHECK_THROWS(store.Open(root.path()));
 malformed = legacy;
 malformed["encoder_pretraining"] = {{"asset_id", "invalid"}};
 write(malformed);
 CHECK_THROWS(store.Open(root.path()));
 write(legacy);
 auto resumed = *opened.run;
 resumed.source_checkpoint_attempt_id = resumed.attempt_id;
 resumed.configuration.resume_path = root.path() / "session.json";
 resumed.configuration.weights_path.clear();
 {
  r::TrainingTelemetryWriter writer(resumed);
  writer.Finish({}, {});
  writer.Close();
  INFO(writer.persistence().error);
  REQUIRE_FALSE(writer.persistence().degraded);
 }
 const auto appended = store.Open(root.path());
 REQUIRE(appended.run);
 CHECK(appended.run->run_id == opened.run->run_id);
 CHECK(appended.run->attempt_id != opened.run->attempt_id);
 CHECK(store.Read({store.generation(), 0, 32}).records.size() == records.size() + 1);
}
