#include "pch_std.h"
#include "telemetry_writer.h"
#include "checkpoint/detail/training_document.h"
#include "frameworks/serialization/reflected_json.h"
#include "test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include "pch_linux.h"

namespace {
namespace test = mmltk::testsupport;
namespace serial = mmltk::frameworks::serialization;
namespace reflection = mmltk::frameworks::reflection;
constexpr char kTelemetryTags[] = "[model][rfdetr][training][telemetry]";
namespace r = mmltk::backend::models::rfdetr;

void check_scratch_lineage(const r::TrainingRun& saved, const r::TrainingRun& source) {
  CHECK(saved.configuration.from_scratch);
  CHECK(saved.configuration.encoder_weights_path.empty());
  CHECK(saved.encoder_pretraining == source.encoder_pretraining);
}

r::TrainingRun finish_and_read_run(r::TrainingTelemetryWriter& writer,
                                   const std::filesystem::path& directory) {
  writer.Finish({}, {});
  writer.Close();
  REQUIRE_FALSE(writer.persistence().degraded);
  std::ifstream file(directory / "run.json");
  return r::decode_training_run_json(
      std::string{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()});
}

TEST_CASE(
    "Training telemetry publishes only the admitted attempt placement and reads historical "
    "progress",
    "[training][placement]") {
  test::ScopedTempDir directory("training-placement-telemetry");
  r::TrainingRun run;
  run.configuration.output_dir = directory.path();
  run.configuration.device_ids = {0, 1};
  run.configuration.workers = 2;
  run.configuration.worker_plan = {{0, 2, 0, 1, 0, 0, "GPU-A", "0"},
                                   {1, 2, 1, 1, 1, 0, "GPU-B", "1"}};
  r::TrainingTelemetryWriter writer(run);
  const auto saved = finish_and_read_run(writer, directory.path());
  CHECK(saved.execution.worker_plan == run.configuration.worker_plan);
  const auto previous = [&](const char* name) {
    std::ifstream input(directory / name);
    return nlohmann::json::parse(input);
  };
  auto progress = previous("progress.json");
  const auto current = r::decode_training_progress_document_json(progress.dump());
  REQUIRE(current);
  REQUIRE(current->sources.execution);
  CHECK(current->record.attempt_id == saved.attempt_id);
  CHECK(current->sources.execution->worker_plan == saved.execution.worker_plan);
  progress["sources"]["execution"].erase("worker_plan");
  const auto legacy = r::decode_training_progress_document_json(progress.dump());
  REQUIRE(legacy);
  REQUIRE(legacy->sources.execution);
  CHECK(legacy->sources.execution->worker_plan.empty());
  auto old = previous("run.json");
  old["execution"].erase("worker_plan");
  CHECK(r::decode_training_run_json(old.dump()).execution.worker_plan.empty());
}

TEST_CASE("test_telemetry_persistence_failure_is_nonfatal", kTelemetryTags) {
  test::ScopedTempDir temp{"mmltk-telemetry-failure"};
  r::TrainingRun run;
  run.configuration.output_dir = temp / "missing" / "directory";
  r::TrainingTelemetryWriter writer(run);
  r::TrainingMetricProgress progress;
  progress.phase = r::TrainingPhase::Completed;
  writer.Submit(progress, r::TrainingRecordRole::Epoch);
  writer.Finish(progress, {});
  writer.Close();
  REQUIRE(writer.persistence().degraded);
  REQUIRE_FALSE(writer.persistence().error.empty());
}
}  // namespace

TEST_CASE("Training history preserves device counters and reads older scalar records",
          "[rfdetr][training][telemetry]") {
  r::TrainingScalars scalars;
  scalars.images_per_second = 107;
  scalars.gpu_utilization_percent = 95;
  scalars.gpu_memory_used_bytes = 20.0 * 1024 * 1024 * 1024;
  scalars.gpu_memory_total_bytes = 24.0 * 1024 * 1024 * 1024;
  scalars.gpu_temperature_celsius = 72;
  std::array<std::byte, 4096> scratch{};
  const serial::wire::Limits limits{.max_bytes = scratch.size(), .max_items = 256, .max_depth = 8};
  auto json = serial::reflected_json(scalars, scratch, limits);
  CHECK(serial::decode_reflected_json<r::TrainingScalars>(json.dump(), limits) == scalars);
  reflection::visit_materialized_members<mmltk::frameworks::gpu::CudaDeviceTelemetry>(
      [&]<class>(const auto& fact) { json.erase(std::string(fact.member_name)); });
  static_cast<mmltk::frameworks::gpu::CudaDeviceTelemetry&>(scalars) = {};
  CHECK(serial::decode_reflected_json<r::TrainingScalars>(json.dump(), limits) == scalars);
}

TEST_CASE("Training preparation publishes stages only from rank zero",
          "[rfdetr][training][telemetry]") {
  test::ScopedTempDir temp{"mmltk-training-preparation"};
  r::TrainRequest request;
  request.output_dir = temp.path();
  const auto read = [&] {
    std::ifstream stream(temp / r::kTrainingPreparationFile);
    const std::string text{std::istreambuf_iterator<char>(stream), {}};
    return serial::decode_reflected_json<r::TrainingPreparationProgress>(
        text, {.max_bytes = 1024, .max_items = 16, .max_depth = 4});
  };
  r::TrainingPreparationWriter writer(request);
  CHECK(read().stage == r::TrainingPreparationStage::Runtime);
  writer.Stage(r::TrainingPreparationStage::Dataset);
  CHECK(read().stage == r::TrainingPreparationStage::Dataset);
  request.distributed_worker = true;
  request.distributed_rank = 1;
  r::TrainingPreparationWriter peer(request);
  peer.Stage(r::TrainingPreparationStage::Model);
  CHECK(read().stage == r::TrainingPreparationStage::Dataset);
  for (const auto stage :
       {r::TrainingPreparationStage::Sampling, r::TrainingPreparationStage::Checkpoint,
        r::TrainingPreparationStage::Model, r::TrainingPreparationStage::Weights,
        r::TrainingPreparationStage::Synchronization, r::TrainingPreparationStage::Optimizers}) {
    writer.Stage(stage);
    CHECK(read().stage == stage);
  }
  request.distributed_rank = 0;
  std::filesystem::remove(temp / r::kTrainingPreparationFile);
  std::filesystem::create_directory(temp / r::kTrainingPreparationFile);
  REQUIRE_NOTHROW(r::TrainingPreparationWriter(request).Stage(r::TrainingPreparationStage::Model));
}

namespace {
TEST_CASE("test_telemetry_pressure_preserves_a_terminal_boundary", kTelemetryTags) {
  test::ScopedTempDir temp{"mmltk-telemetry-pressure"};
  r::TrainingRun run;
  run.configuration.output_dir = temp.path();
  r::TrainingTelemetryWriter writer(run);
  r::TrainingMetricProgress progress;
  progress.phase = r::TrainingPhase::Train;
  progress.total_images = 4096U * 7U;
  for (int sample = 0; sample < 4096; ++sample) {
    progress.optimizer_steps = sample;
    progress.completed_images = static_cast<std::uint64_t>(sample + 1) * 7U;
    writer.Submit(progress, r::TrainingRecordRole::Live);
  }
  progress.phase = r::TrainingPhase::Completed;
  writer.Finish(progress, {});
  writer.Close();
  std::ifstream stream(temp / "metrics.jsonl");
  std::string line;
  std::optional<r::TrainingRecord> previous;
  while (std::getline(stream, line)) {
    auto record = serial::decode_reflected_json<r::TrainingRecord>(
        line, {.max_bytes = r::kTrainingRecordBytes, .max_items = 8192, .max_depth = 32});
    if (previous)
      REQUIRE(record.sequence > previous->sequence);
    previous = std::move(record);
  }
  REQUIRE(previous.has_value());
  REQUIRE(previous->role == r::TrainingRecordRole::Terminal);
  REQUIRE(previous->sequence == 4096);
  REQUIRE(previous->format_version == 3);
  REQUIRE(previous->progress.completed_images == 4096U * 7U);
  REQUIRE(previous->progress.total_images == previous->progress.completed_images);
  REQUIRE(previous->dropped_before == writer.persistence().dropped_records);
}
}  // namespace

namespace {
// The writer's actual Initialize open blocks on this FIFO until Release. No
// sleeps, scheduler assumptions or production-only persistence hooks are used.
class HeldHistory final {
public:
  explicit HeldHistory(const std::filesystem::path& directory, r::TrainingRun run = {})
      : path_(directory / "metrics.jsonl") {
    if (::mkfifo(path_.c_str(), 0600) != 0)
      throw std::runtime_error("create telemetry history FIFO");
    run.configuration.output_dir = directory;
    writer = std::make_unique<r::TrainingTelemetryWriter>(std::move(run));
  }

  ~HeldHistory() { Drain(); }

  void Finish(r::TrainingMetricProgress& progress) {
    progress.phase = r::TrainingPhase::Completed;
    writer->Finish(progress, {});
    Drain();
  }

  void Drain() {
    if (drained_)
      return;
    const int stream = ::open(path_.c_str(), O_RDWR | O_CLOEXEC);
    if (stream < 0)
      std::terminate();  // fixture cannot leave its writer blocked
    std::jthread reader([&] {
      std::array<char, 4096> bytes{};
      for (;;) {
        const auto count = ::read(stream, bytes.data(), bytes.size());
        if (count < 0 && errno == EINTR)
          continue;
        if (count <= 0)
          return;
        for (ssize_t index = 0; index < count; ++index) {
          if (bytes[index] == '\0')
            return;
          history.push_back(bytes[index]);
        }
      }
    });
    writer->Close();
    const char end = '\0';
    while (::write(stream, &end, 1) < 0 && errno == EINTR) {
    }
    reader.join();
    ::close(stream);
    drained_ = true;
  }

  std::unique_ptr<r::TrainingTelemetryWriter> writer;
  std::string history;

private:
  std::filesystem::path path_;
  bool drained_ = false;
};

class PersistenceNotice final {
public:
  explicit PersistenceNotice(const std::filesystem::path& directory)
      : path_(directory / "stderr.txt") {
    saved_ = ::dup(STDERR_FILENO);
    const int output = ::open(path_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (saved_ < 0 || output < 0 || ::dup2(output, STDERR_FILENO) < 0)
      std::terminate();
    ::close(output);
  }

  ~PersistenceNotice() {
    ::dup2(saved_, STDERR_FILENO);
    ::close(saved_);
  }

  bool observed() const {
    std::ifstream stream(path_);
    const std::string text{std::istreambuf_iterator<char>(stream),
                           std::istreambuf_iterator<char>{}};
    const auto first = text.find(r::kTrainingPersistenceFailureLine);
    return first != std::string::npos && first == text.rfind(r::kTrainingPersistenceFailureLine);
  }

private:
  std::filesystem::path path_;
  int saved_ = -1;
};

TEST_CASE("Training document readers reject excess bytes before decoding a run or Resume",
          "[rfdetr][training][telemetry]") {
  const test::ScopedTempDir root("training-document-size");
  const auto manifest = root / "run.json";
  std::ofstream(manifest) << "abcd";
  CHECK(r::read_training_document(manifest, 4) == "abcd");
  CHECK_THROWS(r::read_training_document(manifest, 3));
  std::filesystem::resize_file(manifest, r::kTrainingManifestBytes + 1);
  CHECK_THROWS(r::read_training_manifest(manifest));
  std::ofstream(root / "metrics.jsonl") << "prior";
  r::TrainingRun run;
  run.configuration.output_dir = root.path();
  PersistenceNotice notice(root.path());
  r::TrainingTelemetryWriter writer(run, root / "session.json");
  writer.Close();
  CHECK(writer.persistence().degraded);
  CHECK(writer.persistence().error.contains(manifest.string()));
  CHECK(notice.observed());
  CHECK(test::read_text_file(root / "metrics.jsonl") == "prior");
}

TEST_CASE("Telemetry interleaves full reservations and accounts for losses at acceptance",
          "[rfdetr][training][telemetry]") {
  using Role = r::TrainingRecordRole;
  const test::ScopedTempDir root("training-interleaved-reservations");
  PersistenceNotice notice(root.path());
  HeldHistory held(root.path());
  r::TrainingMetricProgress progress;
  progress.phase = r::TrainingPhase::Validate;
  for (int round = 0; round < 18; ++round) {
    if (round < 12)
      held.writer->Submit(progress, Role::Boundary);
    held.writer->Submit(progress, Role::Epoch);
  }
  held.writer->Submit(progress, Role::Live);
  held.writer->Submit(progress, Role::Boundary);
  held.writer->Submit(progress, Role::Epoch);
  held.writer->Submit(progress, Role::Live);
  held.Finish(progress);
  std::istringstream input(held.history);
  std::string line;
  std::size_t row = 0;
  while (std::getline(input, line)) {
    const auto record = r::decode_training_record_json(line);
    const auto expected = row < 30    ? ((row < 24 && row % 2 == 0) ? Role::Boundary : Role::Epoch)
                          : row == 30 ? Role::Live
                                      : Role::Terminal;
    CHECK(record.role == expected);
    CHECK(record.sequence == (row < 30 ? row : row + 3));
    CHECK(record.dropped_before == (row < 30 ? 0 : 3));
    ++row;
  }
  CHECK(row == 32);
  CHECK(held.writer->persistence().dropped_records == 3);
  CHECK(notice.observed());
}

TEST_CASE("Terminal path admission retains every representable field and reports one loss",
          "[rfdetr][training][telemetry]") {
  for (const bool both : {false, true}) {
    const test::ScopedTempDir root("training-terminal-paths");
    PersistenceNotice notice(root.path());
    HeldHistory held(root.path());
    r::TrainingMetricProgress progress;
    progress.completed_images = 57;
    progress.checkpoint_path = std::string(reflection::kMaximumPathBytes + both, 'p');
    progress.full_checkpoint_path = std::string(reflection::kMaximumPathBytes + 1, 'r');
    held.Finish(progress);
    const auto record = r::decode_training_record_json(held.history);
    CHECK(record.progress.phase == r::TrainingPhase::Error);
    CHECK(record.progress.checkpoint_path ==
          (both ? std::filesystem::path{} : progress.checkpoint_path));
    CHECK(record.progress.full_checkpoint_path.empty());
    CHECK(record.progress.completed_images == 57);
    CHECK(record.dropped_before == 1);
    CHECK(held.writer->persistence().dropped_records == 1);
    CHECK_FALSE(std::filesystem::exists(root / "results.json"));
    CHECK(notice.observed());
  }
}

TEST_CASE("test_telemetry_boundary_pressure_reserves_epoch_and_terminal", kTelemetryTags) {
  test::ScopedTempDir temp{"mmltk-telemetry-boundaries"};
  // CLEANUP-IGNORE: The notice and held-history owners are shared fixtures; these independent tests inject different persistence boundaries and terminal failures.
  PersistenceNotice notice(temp.path());
  HeldHistory held(temp.path());
  r::TrainingMetricProgress progress;
  progress.phase = r::TrainingPhase::Validate;
  progress.evaluation_purpose = r::EvaluationPurpose::SelectionValidation;
  progress.scope = r::TrainingRecordScope::Session;
  // With persistence held, these cannot drain. Later boundary attempts must
  // reject rather than replacing any earlier accepted non-live observation.
  for (int index = 0; index < 32; ++index) {
    progress.completed_images = index;
    held.writer->Submit(progress, r::TrainingRecordRole::Boundary, r::EvaluatedWeights::Soup);
  }
  progress.evaluation_purpose.reset();
  progress.phase = r::TrainingPhase::EpochComplete;
  progress.full_checkpoint_path = temp / "checkpoint.pt";
  held.writer->Submit(progress, r::TrainingRecordRole::Epoch);
  held.writer->Submit(progress, r::TrainingRecordRole::Boundary);  // still full
  held.Finish(progress);
  std::istringstream stream(held.history);
  std::string line;
  std::vector<r::TrainingRecord> records;
  while (std::getline(stream, line))
    records.push_back(serial::decode_reflected_json<r::TrainingRecord>(
        line, {.max_bytes = r::kTrainingRecordBytes, .max_items = 8192, .max_depth = 32}));
  REQUIRE(records.size() > 2);
  for (std::size_t index = 1; index < records.size(); ++index)
    REQUIRE(records[index].sequence > records[index - 1].sequence);
  for (std::size_t index = 0; index + 2 < records.size(); ++index) {
    REQUIRE(records[index].role == r::TrainingRecordRole::Boundary);
    REQUIRE(records[index].sequence == index);
    REQUIRE(records[index].progress.completed_images == index);
    REQUIRE(records[index].evaluated_weights == r::EvaluatedWeights::Soup);
    REQUIRE(records[index].progress.evaluation_purpose ==
            r::EvaluationPurpose::SelectionValidation);
  }
  REQUIRE(records[records.size() - 2].role == r::TrainingRecordRole::Epoch);
  REQUIRE(records[records.size() - 2].sequence == 32);
  REQUIRE(records.back().role == r::TrainingRecordRole::Terminal);
  REQUIRE(records.back().sequence == 34);
  REQUIRE(records.back().progress.full_checkpoint_path == progress.full_checkpoint_path);
  REQUIRE(records.back().dropped_before == 35 - records.size());
  REQUIRE(records.back().dropped_before == held.writer->persistence().dropped_records);
  REQUIRE(held.writer->persistence().degraded);
  REQUIRE(notice.observed());
  REQUIRE(std::filesystem::file_size(temp / "log.txt") > 0);
}

TEST_CASE("test_invalid_terminal_has_truthful_degraded_custody_and_notice", kTelemetryTags) {
  test::ScopedTempDir temp{"mmltk-telemetry-invalid-terminal"};
  // CLEANUP-IGNORE: The notice and held-history owners are shared fixtures; these independent tests inject different persistence boundaries and terminal failures.
  PersistenceNotice notice(temp.path());
  HeldHistory held(temp.path());
  r::TrainingMetricProgress progress;
  progress.phase = r::TrainingPhase::Completed;
  progress.checkpoint_path = std::string(reflection::kMaximumPathBytes + 1, 'x');
  progress.full_checkpoint_path = temp / "checkpoint.pt";
  held.writer->Finish(progress, {});
  held.Drain();
  const auto record = serial::decode_reflected_json<r::TrainingRecord>(
      held.history, {.max_bytes = r::kTrainingRecordBytes, .max_items = 8192, .max_depth = 32});
  REQUIRE(record.role == r::TrainingRecordRole::Terminal);
  REQUIRE(record.progress.phase == r::TrainingPhase::Error);
  REQUIRE(record.progress.checkpoint_path.empty());
  REQUIRE(record.progress.full_checkpoint_path == progress.full_checkpoint_path);
  REQUIRE(record.dropped_before == 1);
  REQUIRE(held.writer->persistence().degraded);
  // CLEANUP-IGNORE: Independent terminal-pressure and empty-close failures explicitly require the notice and absence of a persisted result.
  REQUIRE(notice.observed());
  REQUIRE_FALSE(std::filesystem::exists(temp / "results.json"));
}

TEST_CASE("test_rejected_only_submission_notifies_before_empty_close", kTelemetryTags) {
  test::ScopedTempDir temp{"mmltk-telemetry-empty-close"};
  // CLEANUP-IGNORE: The notice and held-history owners are shared fixtures; these independent tests inject different persistence boundaries and terminal failures.
  PersistenceNotice notice(temp.path());
  HeldHistory held(temp.path());
  r::TrainingMetricProgress progress;
  progress.full_checkpoint_path = std::string(reflection::kMaximumPathBytes + 1, 'x');
  held.writer->Submit(progress, r::TrainingRecordRole::Boundary);
  held.Drain();
  REQUIRE(held.history.empty());
  REQUIRE(held.writer->persistence().dropped_records == 1);
  REQUIRE(held.writer->persistence().degraded);
  REQUIRE(notice.observed());
}

TEST_CASE("test_unencodable_terminal_notifies_without_later_submission", kTelemetryTags) {
  test::ScopedTempDir temp{"mmltk-telemetry-unencodable-terminal"};
  // CLEANUP-IGNORE: The notice and held-history owners are shared fixtures; these independent tests inject different persistence boundaries and terminal failures.
  PersistenceNotice notice(temp.path());
  HeldHistory held(temp.path());
  r::TrainingMetricProgress progress;
  progress.phase = static_cast<r::TrainingPhase>(255);
  held.writer->Finish(progress, {});
  held.Drain();
  REQUIRE(held.history.empty());
  REQUIRE(held.writer->persistence().degraded);
  REQUIRE(held.writer->persistence().dropped_records == 1);
  // CLEANUP-IGNORE: Independent terminal-pressure and empty-close failures explicitly require the notice and absence of a persisted result.
  REQUIRE(notice.observed());
  REQUIRE_FALSE(std::filesystem::exists(temp / "results.json"));
}

TEST_CASE("test_telemetry_distinct_heads_drain_by_sequence", kTelemetryTags) {
  test::ScopedTempDir temp{"mmltk-telemetry-ordered-heads"};
  HeldHistory held(temp.path());
  r::TrainingMetricProgress progress;
  progress.phase = r::TrainingPhase::Train;
  for (const auto role : {r::TrainingRecordRole::Boundary, r::TrainingRecordRole::Epoch,
                          r::TrainingRecordRole::Live, r::TrainingRecordRole::Boundary})
    held.writer->Submit(progress, role);
  held.Finish(progress);
  std::istringstream stream(held.history);
  std::string line;
  std::uint64_t sequence = 0;
  while (std::getline(stream, line)) {
    const auto record = serial::decode_reflected_json<r::TrainingRecord>(
        line, {.max_bytes = r::kTrainingRecordBytes, .max_items = 8192, .max_depth = 32});
    REQUIRE(record.sequence == sequence++);
    REQUIRE(record.dropped_before == 0);
  }
  REQUIRE(sequence == 5);
  REQUIRE_FALSE(held.writer->persistence().degraded);
}
}  // namespace

TEST_CASE("telemetry retains complete history JSON through progress epoch and terminal projections",
          kTelemetryTags) {
  test::ScopedTempDir temp{"mmltk-telemetry-projections"};
  HeldHistory held(temp.path());
  std::array<r::TrainingMetricProgress, 3U> progress{};
  progress[0].phase = r::TrainingPhase::Starting;
  progress[0].total_images = 4096U;
  progress[1] = progress[0];
  progress[1].phase = r::TrainingPhase::EpochComplete;
  progress[1].scope = r::TrainingRecordScope::Session;
  progress[1].completed_images = 4096U;
  progress[1].scalars.total = 0.125;
  progress[1].epoch_global_loss = 0.25;
  progress[1].checkpoint_path = temp / "best.pt";
  progress[1].full_checkpoint_path = temp / "session.json";
  progress[2] = progress[1];
  progress[2].phase = r::TrainingPhase::Completed;
  held.writer->Submit(progress[0], r::TrainingRecordRole::Boundary);
  held.writer->Submit(progress[1], r::TrainingRecordRole::Epoch);
  held.writer->Finish(progress[2], {.history_size = 1U});
  held.Drain();
  REQUIRE_FALSE(held.writer->persistence().degraded);
  const auto read_json = [&](const char* name) {
    std::ifstream input(temp / name);
    REQUIRE(input.good());
    return nlohmann::json::parse(input);
  };
  const auto manifest = read_json("run.json");
  std::vector<std::byte> scratch(r::kTrainingManifestBytes);
  const serial::wire::Limits limits{
    .max_bytes = scratch.size(), .max_items = 65536U, .max_depth = 32U};
  r::TrainingRun run;
  run.configuration.output_dir = temp.path();
  run.run_id = manifest.at("run_id").get<std::string>();
  run.attempt_id = held.writer->attempt_id();
  run.checkpoint_attempt_id = run.attempt_id;
  run.sources = r::training_source_catalog(run.configuration);
  CHECK(manifest == serial::reflected_json(run, scratch, limits));
  const std::array roles{r::TrainingRecordRole::Boundary, r::TrainingRecordRole::Epoch,
                         r::TrainingRecordRole::Terminal};
  std::array<nlohmann::json, 3U> records;
  std::istringstream history(held.history);
  for (std::size_t index = 0U; index < records.size(); ++index) {
    std::string line;
    REQUIRE(static_cast<bool>(std::getline(history, line)));
    r::TrainingRecord expected;
    expected.run_id = run.run_id;
    expected.attempt_id = run.attempt_id;
    expected.sequence = index;
    expected.role = roles[index];
    expected.progress = progress[index];
    if (index == 0U)
      expected.attempt_configuration = run.configuration;
    records[index] = serial::reflected_json(expected, scratch, limits);
    CHECK(nlohmann::json::parse(line) == records[index]);
    CHECK(line == records[index].dump());
  }
  std::string excess;
  CHECK_FALSE(static_cast<bool>(std::getline(history, excess)));
  CHECK(read_json("log.txt") == records[1]);
  r::TrainingProgressDocument terminal;
  terminal.record = serial::decode_reflected_json<r::TrainingRecord>(records[2].dump(), limits);
  terminal.final = r::TrainingFinalFacts{.history_size = 1U};
  terminal.sources.catalog = run.sources;
  terminal.sources.execution = run.execution;
  const auto expected = serial::reflected_json(terminal, scratch, limits);
  CHECK(read_json("progress.json") == expected);
  CHECK(read_json("results.json") == expected);
}

TEST_CASE("telemetry reserves both complete periodic epoch traffic shapes", kTelemetryTags) {
  for (const bool ema : {false, true})
    for (const bool overflow : {false, true}) {
      test::ScopedTempDir temp{"mmltk-telemetry-epoch-burst"};
      r::TrainingRun run;
      run.run_id = "session";
      run.configuration.use_ema = ema;
      run.configuration.lane_configuration.mode = r::TrainLaneMode::PeriodicAveraging;
      r::resize_training_models(run.configuration.lane_configuration, r::kMaximumTrainingModels,
                                run.configuration.recipe, run.configuration.seed);
      HeldHistory held(temp.path(), run);
      r::TrainingMetricProgress progress;
      progress.phase = r::TrainingPhase::EpochComplete;
      progress.session_id = run.run_id;
      const auto synchronized = [&] {
        auto evaluated = progress;
        evaluated.scope = r::TrainingRecordScope::SynchronizedSession;
        evaluated.model_id = 0;
        evaluated.distribution.reset();
        evaluated.val.emplace();
        evaluated.val->bbox.ap = .5;
        evaluated.artifact.emplace();
        evaluated.artifact->session_id = run.run_id;
        evaluated.artifact->model_id = 1;
        evaluated.artifact->path = "synchronized.pt";
        held.writer->Submit(evaluated, r::TrainingRecordRole::Epoch);
      };
      if (ema)
        synchronized();
      for (std::uint64_t model = 1; model <= r::kMaximumTrainingModels; ++model) {
        progress.scope = r::TrainingRecordScope::Model;
        progress.model_id = model;
        progress.scalars.total = static_cast<double>(model);
        progress.distribution = r::TrainingDistributionFacts{.model_id = model,
                                                             .unique_images = model,
                                                             .scheduled_draws = model * 2,
                                                             .repeated_class_exposure = model * 3};
        if (ema) {
          progress.val.emplace();
          progress.val->bbox.ap = static_cast<double>(model) / 100;
          progress.artifact.emplace();
          progress.artifact->session_id = run.run_id;
          progress.artifact->model_id = model;
          progress.artifact->path = "ema-" + std::to_string(model) + ".pt";
          progress.artifact->weights = r::EvaluatedWeights::Ema;
        }
        held.writer->Submit(progress, r::TrainingRecordRole::Epoch);
      }
      if (!ema)
        synchronized();
      progress = {};
      progress.session_id = run.run_id;
      progress.phase = r::TrainingPhase::EpochComplete;
      progress.scope = r::TrainingRecordScope::Session;
      held.writer->Submit(progress, r::TrainingRecordRole::Epoch);
      if (overflow)
        held.writer->Submit(progress, r::TrainingRecordRole::Epoch);
      progress.phase = r::TrainingPhase::Completed;
      held.writer->Finish(progress, {.history_size = ema ? r::kMaximumTrainingModels + 1 : 1});
      held.Drain();
      std::istringstream history(held.history);
      std::string line;
      std::uint64_t count = 0, evaluated_count = 0, models = 0, synchronized_count = 0;
      while (std::getline(history, line)) {
        const auto record = serial::decode_reflected_json<r::TrainingRecord>(
            line, {.max_bytes = r::kTrainingRecordBytes, .max_items = 8192, .max_depth = 32});
        CHECK(record.sequence == count + (overflow && count == 18 ? 1 : 0));
        if (record.progress.scope == r::TrainingRecordScope::SynchronizedSession) {
          ++synchronized_count;
          REQUIRE(record.progress.val);
          REQUIRE(record.progress.artifact);
          CHECK(record.evaluated_weights == r::EvaluatedWeights::Ordinary);
        } else if (record.progress.scope == r::TrainingRecordScope::Model) {
          ++models;
          CHECK(record.progress.model_id == models);
          CHECK(record.progress.scalars.total == static_cast<double>(models));
          REQUIRE(record.progress.distribution);
          CHECK(record.progress.distribution->model_id == models);
          CHECK(record.progress.distribution->scheduled_draws == models * 2);
          CHECK(record.progress.val.has_value() == ema);
          CHECK(record.progress.artifact.has_value() == ema);
        }
        evaluated_count += record.progress.val.has_value();
        CHECK(record.role ==
              (count == 18 ? r::TrainingRecordRole::Terminal : r::TrainingRecordRole::Epoch));
        ++count;
      }
      CHECK(count == 19);
      CHECK(models == r::kMaximumTrainingModels);
      CHECK(synchronized_count == 1);
      CHECK(evaluated_count == (ema ? r::kMaximumTrainingModels + 1 : 1));
      std::ifstream input(temp / "results.json");
      const auto document = serial::decode_reflected_json<r::TrainingProgressDocument>(
          nlohmann::json::parse(input).dump(),
          {.max_bytes = r::kTrainingProgressDocumentBytes, .max_items = 131072, .max_depth = 32});
      CHECK(document.sources.distributions.size() == r::kMaximumTrainingModels);
      for (std::size_t index = 0; index < document.sources.distributions.size(); ++index) {
        const auto& distribution = document.sources.distributions[index];
        CHECK(distribution.model_id == index + 1);
        CHECK(distribution.unique_images == index + 1);
        CHECK(distribution.scheduled_draws == (index + 1) * 2);
        CHECK(distribution.repeated_class_exposure == (index + 1) * 3);
      }
      CHECK(document.sources.observations.size() == evaluated_count);
      REQUIRE(document.final);
      CHECK(document.final->history_size == evaluated_count);
      CHECK(document.record.sequence == (overflow ? 19 : 18));
      CHECK(document.record.dropped_before == (overflow ? 1 : 0));
      CHECK_NOTHROW(r::validate_training_progress_document(
          document, r::training_source_catalog(run.configuration),
          run.configuration.requested_deployment_precision()));
      CHECK(held.writer->persistence().degraded == overflow);
      CHECK(held.writer->persistence().dropped_records == (overflow ? 1 : 0));
    }
}

TEST_CASE("Scheduled metrics retain request order and prefer the lowest ID of the evaluated kind",
          "[rfdetr][training][telemetry]") {
  r::TrainRequest request;
  request.lane_configuration.mode = r::TrainLaneMode::PeriodicAveraging;
  r::resize_training_models(request.lane_configuration, 3, request.recipe, request.seed);
  std::ranges::reverse(request.lane_configuration.models);
  for (const bool ema : {false, true}) {
    request.use_ema = ema;
    const auto sources = r::training_source_catalog(request);
    const auto kind = ema ? r::EvaluatedWeights::Ema : r::EvaluatedWeights::Ordinary;
    const r::TrainingMetricSource sync{r::TrainingRecordScope::SynchronizedSession, 0,
                                       r::EvaluatedWeights::Ordinary};
    CHECK(sources.available ==
          std::vector<r::TrainingMetricSource>{sync,
                                               {r::TrainingRecordScope::Model, 3, kind},
                                               {r::TrainingRecordScope::Model, 2, kind},
                                               {r::TrainingRecordScope::Model, 1, kind}});
    REQUIRE(sources.default_source);
    CHECK(*sources.default_source == (ema ? sources.available.back() : sync));
  }
}

TEST_CASE("live projection retains every scheduled source beside current progress",
          kTelemetryTags) {
  for (const bool ema : {false, true}) {
    test::ScopedTempDir temp{"mmltk-telemetry-observation"};
    r::TrainingRun run;
    run.configuration.use_ema = ema;
    run.evaluated_weights = ema ? r::EvaluatedWeights::Ema : r::EvaluatedWeights::Ordinary;
    run.configuration.lane_configuration.mode = r::TrainLaneMode::PeriodicAveraging;
    r::resize_training_models(run.configuration.lane_configuration, 2, run.configuration.recipe,
                              42);
    HeldHistory held(temp.path(), run);
    r::TrainingMetricProgress observed;
    observed.phase = r::TrainingPhase::EpochComplete;
    observed.scope = r::TrainingRecordScope::SynchronizedSession;
    observed.artifact.emplace();
    observed.artifact->path = "ordinary.pt";
    observed.artifact->model_id = 1;
    observed.val.emplace();
    observed.val->bbox.ap = .2;
    held.writer->Submit(observed, r::TrainingRecordRole::Epoch);
    if (ema) {
      observed.scope = r::TrainingRecordScope::Model;
      observed.model_id = 1;
      observed.artifact->weights = r::EvaluatedWeights::Ema;
      observed.artifact->path = "ema-1.pt";
      observed.val->bbox.ap = .4;
      held.writer->Submit(observed, r::TrainingRecordRole::Epoch);
      auto other = observed;
      other.model_id = 2;
      other.artifact->model_id = 2;
      other.artifact->path = "ema-2.pt";
      other.val->bbox.ap = .8;
      held.writer->Submit(other, r::TrainingRecordRole::Epoch);
    }
    r::TrainingMetricProgress current;
    current.phase = r::TrainingPhase::EpochComplete;
    current.scope = r::TrainingRecordScope::Session;
    current.full_checkpoint_path = "session.json";
    held.writer->Submit(current, r::TrainingRecordRole::Epoch);
    current.phase = r::TrainingPhase::Train;
    current.scope = r::TrainingRecordScope::Model;
    current.epoch = 1;
    current.model_id = 2;
    current.completed_images = 3;
    current.total_images = 9;
    held.writer->Submit(current, r::TrainingRecordRole::Live);
    held.Drain();
    std::ifstream input(temp / "progress.json");
    const auto document = serial::decode_reflected_json<r::TrainingProgressDocument>(
        nlohmann::json::parse(input).dump(),
        {.max_bytes = r::kTrainingProgressDocumentBytes, .max_items = 24576, .max_depth = 32});
    // The writer adds device measurements independently of the submitted CPU facts.
    static_cast<mmltk::frameworks::gpu::CudaDeviceTelemetry&>(current.scalars) =
        document.record.progress.scalars;
    CHECK(document.record.progress == current);
    REQUIRE(document.sources.observations.size() == (ema ? 3 : 1));
    const auto selected =
        std::ranges::find_if(document.sources.observations, [&](const auto& record) {
          return r::training_metric_source(record) == *document.sources.catalog.default_source;
        });
    REQUIRE(selected != document.sources.observations.end());
    CHECK(selected->progress == observed);
    CHECK(selected->sequence == (ema ? 1 : 0));
    CHECK(selected->role == r::TrainingRecordRole::Epoch);
    CHECK(selected->evaluated_weights == run.evaluated_weights);
    CHECK_NOTHROW(r::validate_training_sources(document.sources, document.record));
    if (ema)
      CHECK(document.sources.observations.back().progress.val->bbox.ap == .8);
    CHECK_FALSE(held.writer->persistence().degraded);
  }
}

TEST_CASE(
    "Retained selectable sources reject foreign duplicate inconsistent and future observations",
    kTelemetryTags) {
  r::TrainRequest request;
  request.use_ema = true;
  request.lanes = 16;
  // CLEANUP-IGNORE: Telemetry and browser-contract fixtures independently select the maximal periodic model catalog before distinct projections.
  request.lane_configuration.mode = r::TrainLaneMode::PeriodicAveraging;
  r::resize_training_models(request.lane_configuration, r::kMaximumTrainingModels, request.recipe,
                            request.seed);
  r::TrainingSources sources;
  sources.catalog = r::training_source_catalog(request);
  REQUIRE(sources.catalog.available.size() == r::kMaximumTrainingModels + 1);
  r::TrainingRecord current;
  current.run_id = "run";
  current.attempt_id = "attempt";
  current.progress.session_id = "session";
  current.progress.epoch = 4;
  current.role = r::TrainingRecordRole::Epoch;
  current.progress.phase = r::TrainingPhase::EpochComplete;
  for (const auto& source : sources.catalog.available) {
    ++current.sequence;
    current.progress.scope = source.scope;
    current.progress.model_id = source.model_id;
    current.evaluated_weights = source.weights;
    current.progress.artifact.emplace();
    auto& artifact = *current.progress.artifact;
    artifact.session_id = "session";
    artifact.model_id = source.model_id;
    artifact.epoch = 4;
    artifact.weights = source.weights;
    artifact.path = "model-" + std::to_string(source.model_id) + ".pt";
    current.progress.val.emplace();
    current.progress.val->bbox.ap = static_cast<double>(current.sequence) / 100;
    r::retain_training_source(sources, current);
  }
  CHECK(sources.observations.size() == sources.catalog.available.size());
  CHECK_NOTHROW(r::validate_training_sources(sources, current));
  const auto retained = sources.observations;
  current.sequence += 50;
  current.dropped_before = 9;
  current.role = r::TrainingRecordRole::Live;
  current.progress.phase = r::TrainingPhase::Train;
  current.progress.artifact.reset();
  current.progress.val.reset();
  r::retain_training_source(sources, current);
  CHECK(sources.observations == retained);
  CHECK(sources.observations.back().sequence < current.sequence);
  for (int fault = 0; fault != 12; ++fault) {
    auto invalid = sources;
    auto& record = invalid.observations.front();
    switch (fault) {
      case 0:
        record.run_id = "foreign";
        break;
      case 1:
        record.attempt_id = "foreign";
        break;
      case 2:
        record.sequence = current.sequence + 1;
        break;
      case 3:
        record.progress.artifact->session_id = "foreign";
        break;
      case 4:
        invalid.observations.push_back(record);
        break;
      case 5:
        record.progress.artifact->weights = r::EvaluatedWeights::Ema;
        break;
      case 6:
        record.attempt_configuration.emplace();
        break;
      case 7:
        record.progress.model_id = 999;
        break;
      case 8:
        record.progress.artifact->evaluation.emplace();
        record.progress.artifact->evaluation->bbox.ap = .99;
        break;
      case 9:
        record.sequence = invalid.observations.back().sequence;
        break;
      case 10:
        record.progress.artifact->epoch = ++record.progress.epoch;
        break;
      case 11:
        invalid.observations.back() = record;
        break;
    }
    CHECK_THROWS(r::validate_training_sources(invalid, current));
  }
  CHECK_THROWS(r::retain_training_source(sources, retained.front()));
  r::TrainingProgressDocument document;
  document.record = current;
  document.sources = sources;
  const auto validate = [&] {
    r::validate_training_progress_document(document, sources.catalog,
                                           request.requested_deployment_precision());
  };
  document.record.run_id = document.record.progress.session_id;
  for (auto& observation : document.sources.observations)
    observation.run_id = document.record.run_id;
  CHECK_NOTHROW(validate());
  document.record.run_id = "foreign";
  for (auto& observation : document.sources.observations)
    observation.run_id = document.record.run_id;
  CHECK_NOTHROW(r::validate_training_sources(document.sources, document.record));
  CHECK_THROWS(validate());
  document.record.run_id = document.record.progress.session_id;
  for (auto& observation : document.sources.observations)
    observation.run_id = document.record.run_id;
  document.record.role = r::TrainingRecordRole::Terminal;
  document.record.progress.phase = r::TrainingPhase::Error;
  document.record.progress.epoch = 0;
  CHECK_NOTHROW(validate());
  CHECK(document.sources.observations.front().progress.epoch == 4);
  CHECK(document.record.sequence == current.sequence);
  CHECK(document.record.dropped_before == 9);
  document.final.emplace();
  CHECK_THROWS(validate());
  // Selected terminal progress and its validated selection describe one exact
  // evaluation, including the complete summary rather than only its AP scalar.
  r::TrainingSelection selection;
  selection.artifact.session_id = document.record.run_id;
  selection.artifact.model_id = 1;
  // CLEANUP-IGNORE: Independent persisted run and telemetry fixtures specify fixed artifact identity bytes before distinct publication checks.
  selection.artifact.path = "selected.pt";
  selection.artifact.initialization = selection.artifact.configuration =
      selection.artifact.content = selection.artifact.sha256 = selection.artifact.validation =
          std::string(64, 'a');
  selection.validation.bbox.ap = .5;
  selection.validation.bbox.available = true;
  selection.artifact.evaluation = selection.validation;
  selection.artifact.selection_metric = .5;
  selection.best_individual_metric = .5;
  selection.ingredients.push_back({1, std::string(64, 'a'), 1});
  document.sources.selected = selection;
  document.final->selected = selection;
  document.record.progress.phase = r::TrainingPhase::Completed;
  document.record.progress.scope = r::TrainingRecordScope::SelectedOutput;
  document.record.progress.model_id = selection.artifact.model_id;
  document.record.evaluated_weights = selection.artifact.weights;
  document.record.progress.artifact = selection.artifact;
  document.record.progress.val = selection.validation;
  CHECK_NOTHROW(validate());
  {
    test::ScopedTempDir output("committed-selected-deployment");
    r::TrainingRun run;
    run.run_id = document.record.run_id;
    run.configuration.output_dir = output.path();
    run.configuration.deployment.emplace();
    PersistenceNotice notice(output.path());
    // A directory occupying the optional progress mirror cannot prevent a durable result.
    std::filesystem::create_directory(output / "progress.json");
    r::TrainingTelemetryWriter writer(run);
    auto dropped = document.record.progress;
    dropped.checkpoint_path = std::string(10000, 'x');
    writer.Submit(std::move(dropped), r::TrainingRecordRole::Live);
    writer.Finish(document.record.progress, *document.final);
    writer.Close();
    REQUIRE(writer.HasCommittedSelection(selection));
    CHECK(writer.persistence().degraded);
    r::TrainingDeployment partial{.status = r::TrainingDeploymentStatus::Failed,
                                  .onnx_path = "selected.onnx",
                                  .detail = "engine retirement failed"};
    writer.PublishDeployment(partial);
    auto invalid = partial;
    invalid.artifact.emplace().precision = partial.precision;
    CHECK_THROWS(writer.PublishDeployment(invalid));
    const auto committed =
        r::decode_training_progress_document_json(test::read_text_file(output / "results.json"));
    REQUIRE(committed);
    CHECK(committed->sources.deployment == partial);
    CHECK(committed->persistence.dropped_records > 0);
    CHECK(committed->record.progress.phase == r::TrainingPhase::Completed);
    const auto result = output / "results.json";
    const auto prior = output / "prior.json";
    std::filesystem::rename(result, prior);
    std::filesystem::create_directory(result);
    auto replacement = partial;
    replacement.detail = "retry after failure";
    CHECK_THROWS(writer.PublishDeployment(replacement));
    CHECK(writer.HasCommittedSelection(selection));
    std::filesystem::remove(result);
    std::filesystem::rename(prior, result);
    auto wrong = replacement;
    wrong.precision = r::DeploymentPrecision::Float32;
    CHECK_THROWS(writer.PublishDeployment(wrong));
    REQUIRE_NOTHROW(writer.PublishDeployment(replacement));
    const auto retried = r::decode_training_progress_document_json(test::read_text_file(result));
    REQUIRE(retried);
    CHECK(retried->sources.deployment == replacement);
    CHECK(notice.observed());
  }
  document.sources.deployment = r::TrainingDeployment{.status = r::TrainingDeploymentStatus::Failed,
                                                      .precision = r::DeploymentPrecision::Float16,
                                                      .onnx_path = "selected.onnx",
                                                      .detail = "engine failed"};
  CHECK_THROWS(validate());
  auto& build = request.deployment.emplace();
  build.precision = r::DeploymentPrecision::Float32;
  CHECK_THROWS(validate());
  build.precision = r::DeploymentPrecision::Float16;
  CHECK_NOTHROW(validate());
  document.sources.deployment->status = r::TrainingDeploymentStatus::Deployed;
  CHECK_THROWS(validate());
  document.sources.deployment->engine_path = "selected.engine";
  CHECK_THROWS(validate());
  document.sources.deployment->artifact = r::DeploymentArtifactFact{
    .precision = r::DeploymentPrecision::Float16, .recipe = std::string(r::kDeploymentRecipe)};
  auto& fact = *document.sources.deployment->artifact;
  const auto reject = [&](auto change) {
    const auto saved = fact;
    change(fact);
    CHECK_THROWS(validate());
    fact = saved;
  };
  CHECK_NOTHROW(validate());
  reject([](auto& value) { ++value.version; });
  reject([](auto& value) { value.recipe = "unknown"; });
  reject([](auto& value) { value.source_sha256 = std::string(64, 'z'); });
  reject([](auto& value) { value.calibration_rows = 1; });
  reject([](auto& value) { value.calibration_sha256 = std::string(64, 'a'); });
  reject([](auto& value) { value.preprocessing = "unexpected"; });
  fact.precision = document.sources.deployment->precision = build.precision =
      r::DeploymentPrecision::MixedInt8Float16;
  build.calibration.emplace().source = r::CalibrationSource::TrainingSplit;
  fact.calibration_rows = 3;
  fact.preprocessing = "training-split";
  fact.calibration_sha256 = std::string(64, 'b');
  CHECK_NOTHROW(validate());
  fact.source_sha256 = std::string(64, 'C');
  CHECK_NOTHROW(validate());
  reject([](auto& value) { value.calibration_rows = 0; });
  reject([](auto& value) { value.calibration_sha256.clear(); });
  reject([](auto& value) { value.calibration_sha256[8] = 'x'; });
  reject([](auto& value) { value.preprocessing.clear(); });
  document.record.progress.val.reset();
  CHECK_THROWS(validate());
  document.record.progress.val = selection.validation;
  document.record.progress.val->bbox.ap50 = .75;
  CHECK_THROWS(validate());
}

TEST_CASE("scratch history retains original choice and lineage without a launch path",
          "[rfdetr][training][telemetry][encoder_pretraining]") {
  const test::ScopedTempDir root("scratch-history");
  r::TrainingRun run;
  run.configuration.output_dir = root.path();
  run.configuration.from_scratch = true;
  run.configuration.preset_name = "rf-detr-atto";
  run.configuration.encoder_weights_path = "/removed/launch-source.safetensors";
  run.encoder_pretraining = r::EncoderPretrainingProvenance{"history.fixture", std::string(40, 'a'),
                                                            std::string(64, 'b'), 2};
  r::TrainingTelemetryWriter writer(run);
  const auto saved = finish_and_read_run(writer, root.path());
  check_scratch_lineage(saved, run);
  CHECK(saved.original_weights.empty());
  auto resumed = saved;
  resumed.source_checkpoint_attempt_id = saved.attempt_id;
  r::TrainingTelemetryWriter continuation(resumed, root / "session.json");
  const auto restored = finish_and_read_run(continuation, root.path());
  check_scratch_lineage(restored, run);
}
