#include "telemetry_writer.h"
#include <utility>
#include "src/pch_std.h"
#include "src/pch_linux.h"
#include "src/common/io/json_file.h"
#include "src/frameworks/serialization/reflected_json.h"
namespace mmltk::backend::models::rfdetr {
namespace serial = mmltk::frameworks::serialization;
namespace {
constexpr std::size_t record_bytes = kTrainingRecordBytes;
constexpr serial::wire::Limits manifest_limits{.max_bytes = kTrainingManifestBytes, .max_items = 65536, .max_depth = 32};
constexpr serial::wire::Limits limits{.max_bytes = record_bytes, .max_items = 8192, .max_depth = 32};
// One synchronized ordinary evaluation, every model's EMA evaluation or
// evaluation-free ordinary optimizer facts, and the session checkpoint must
// fit even while the persistence worker is blocked.
constexpr std::size_t epoch_capacity = kMaximumTrainingModels + 2;
constexpr std::size_t boundary_capacity = 12;
constexpr std::size_t queue_bytes = (epoch_capacity + boundary_capacity + 2) * record_bytes;
static_assert(queue_bytes == 16U * 1024U * 1024U);
// Boundary traffic cannot consume epoch or terminal reservations. Only Live
// records coalesce; every other accepted record retains independent custody.
bool bounded_paths(const TrainingMetricProgress& progress) {
 return progress.checkpoint_path.native().size() <= mmltk::frameworks::reflection::kMaximumPathBytes &&
        progress.full_checkpoint_path.native().size() <= mmltk::frameworks::reflection::kMaximumPathBytes;
}
std::string identity() {
 std::random_device random;
 return std::format("{:08x}{:08x}{:08x}{:08x}", random(), random(), random(), random());
}
std::string read_manifest(const std::filesystem::path& path) {
 std::ifstream input(path, std::ios::binary);
 if (!input) throw std::runtime_error("cannot read current training manifest");
 std::string text(kTrainingManifestBytes + 1, '\0');
 input.read(text.data(), static_cast<std::streamsize>(text.size()));
 text.resize(static_cast<std::size_t>(input.gcount()));
 if (text.size() > kTrainingManifestBytes) throw std::runtime_error("training manifest exceeds byte limit");
 return text;
}
void write_file(const std::filesystem::path& path, const nlohmann::json& value) {
 mmltk::common::io::throw_on_json_write_failure(mmltk::common::io::write_json_file_atomic(path, value), path, "training telemetry");
}
void append_file(const std::filesystem::path& path, const nlohmann::json& value) {
 mmltk::common::io::throw_on_json_write_failure(mmltk::common::io::append_json_line(path, value), path, "training telemetry");
}
void report_persistence_failure() noexcept {
 constexpr std::string_view notice = kTrainingPersistenceFailureLine;
 std::size_t offset = 0;
 while (offset < notice.size()) {
  const auto written = ::write(STDERR_FILENO, notice.data() + offset, notice.size() - offset);
  if (written < 0 && errno == EINTR) continue;
  if (written <= 0) break;
  offset += static_cast<std::size_t>(written);
 }
}
}  // namespace
TrainingPreparationWriter::TrainingPreparationWriter(const TrainRequest& request) {
 if (request.distributed_worker && request.distributed_rank != 0) return;
 path_ = request.output_dir / kTrainingPreparationFile;
 try {
  std::filesystem::create_directories(path_.parent_path());
 } catch (...) {
  path_.clear();
  report_persistence_failure();
  return;
 }
 Publish();
}
void TrainingPreparationWriter::Stage(TrainingPreparationStage stage) {
 if (path_.empty()) return;
 progress_ = {.stage = stage};
 Publish();
}
void TrainingPreparationWriter::Publish() noexcept {
 try {
  std::array<std::byte, 1024> scratch{};
  write_file(path_, serial::reflected_json(progress_, scratch, {.max_bytes = scratch.size(), .max_items = 16, .max_depth = 4}));
 } catch (...) {
  path_.clear();
  report_persistence_failure();
 }
}
struct TrainingTelemetryWriter::Impl final {
 explicit Impl(TrainingRun value, std::filesystem::path resume) : run(std::move(value)), resume_path(resume.empty() ? run.configuration.resume_path : std::move(resume)) {
  run.configuration = reusable_train_request(std::move(run.configuration));
  if (run.execution.worker_plan.empty()) run.execution.worker_plan = run.configuration.worker_plan;
  if (run.configuration.worker_plan != run.execution.worker_plan) throw std::invalid_argument("telemetry placement differs from admitted ranks");
  run.attempt_id = identity();
  run.sources = training_source_catalog(run.configuration);
  document.sources.catalog = run.sources;
  document.sources.execution = run.execution;
  document.sources.observations.reserve(run.sources.available.size());
  document.sources.failures.reserve(kMaximumTrainingModels + 1U);
  document.sources.distributions.reserve(kMaximumTrainingModels);
  worker = std::jthread([this] { Work(); });
 }
 TrainingRun run;
 std::filesystem::path resume_path;
 TrainingProgressDocument document;
 std::mutex mutex;
 std::atomic<std::uint64_t> wake_generation{0};
 std::optional<TrainingRecord> live;
 std::inplace_vector<TrainingRecord, boundary_capacity> boundaries;
 std::inplace_vector<TrainingRecord, epoch_capacity> epochs;
 std::optional<TrainingRecord> terminal;
 std::optional<TrainingFinalFacts> final;
 std::atomic<std::uint64_t> sequence{0};
 std::atomic<std::uint64_t> dropped{0};
 std::atomic<bool> degraded{false};
 std::atomic<bool> stopping{false};
 std::string error;
 std::vector<std::byte> scratch = std::vector<std::byte>(kTrainingProgressWireBytes);
 std::vector<std::byte> manifest_scratch = std::vector<std::byte>(kTrainingManifestBytes);
 bool reported_failure = false;
 const int uncaught = std::uncaught_exceptions();
 TrainingRecord last_record;
 bool finished = false;
 bool terminal_committed = false;
 std::optional<mmltk::frameworks::gpu::CudaDeviceMonitor> device_monitor;
 std::jthread worker;
 void Wake() noexcept {
  wake_generation.fetch_add(1);
  wake_generation.notify_one();
 }
 void Drop() noexcept {
  dropped.fetch_add(1);
  degraded.store(true);
  Wake();
 }
 static TrainingRecord Record(TrainingMetricProgress progress, TrainingRecordRole role, EvaluatedWeights weights, std::uint64_t sequence) {
  TrainingRecord record;
  record.sequence = sequence;
  record.role = role;
  record.evaluated_weights = progress.artifact ? progress.artifact->weights : weights;
  record.progress = std::move(progress);
  return record;
 }
 void Complete(TrainingMetricProgress progress, std::optional<TrainingFinalFacts> facts, EvaluatedWeights weights = EvaluatedWeights::Ordinary) noexcept {
  const auto next = sequence.fetch_add(1);
  try {
   // Training has ended. Only this bounded publication lock may wait;
   // serialization, filesystem access and pipe reporting stay on Work.
   std::lock_guard lock(mutex);
   if (finished || stopping.load()) {
    Drop();
    return;
   }
   if (!bounded_paths(progress)) {
    Drop();
    if (progress.checkpoint_path.native().size() > mmltk::frameworks::reflection::kMaximumPathBytes) progress.checkpoint_path.clear();
    if (progress.full_checkpoint_path.native().size() > mmltk::frameworks::reflection::kMaximumPathBytes) progress.full_checkpoint_path.clear();
    // Retain every representable fact, but do not emit success or
    // a results projection for an incomplete terminal payload.
    progress.phase = TrainingPhase::Error;
    facts.reset();
   }
   progress.evaluation_purpose.reset();
   terminal = Record(std::move(progress), TrainingRecordRole::Terminal, weights, next);
   terminal->dropped_before = dropped.load();
   final = std::move(facts);
   finished = true;
   Wake();
  } catch (...) { Drop(); }
 }
 void Fail(std::string_view message) noexcept {
  degraded.store(true);
  {
   std::lock_guard lock(mutex);
   try {
    if (error.empty()) error.assign(message.substr(0, 1024));
   } catch (...) {}
  }
  if (!reported_failure) {
   // Product status travels through the already-captured child output.
   report_persistence_failure();
   reported_failure = true;
  }
 }
 void Initialize() {
  const auto directory = run.configuration.output_dir;
  const auto manifest = directory / "run.json";
  if (!resume_path.empty() && std::filesystem::exists(manifest)) {
   if (!std::filesystem::exists(directory / "metrics.jsonl") || !std::filesystem::equivalent(std::filesystem::absolute(resume_path).parent_path(), directory))
    throw std::runtime_error("selected output history is not associated with the resume checkpoint");
   auto previous = decode_training_run_json(read_manifest(manifest));
   if (previous.format_version != kTrainingRunFormat || previous.run_id.empty() || (!run.run_id.empty() && previous.run_id != run.run_id) || previous.attempt_id.empty() ||
       previous.evaluated_weights != run.evaluated_weights || previous.class_layout != run.class_layout || run.source_checkpoint_attempt_id.empty() ||
       (previous.checkpoint_attempt_id != run.source_checkpoint_attempt_id && previous.attempt_id != run.source_checkpoint_attempt_id))
    throw std::runtime_error("resume history has an unsupported or incompatible run format");
   run.run_id = previous.run_id;
   run.checkpoint_attempt_id = run.source_checkpoint_attempt_id;
  } else {
   if (run.run_id.empty()) run.run_id = identity();
   std::ofstream metrics(directory / "metrics.jsonl", std::ios::binary | std::ios::trunc);
   if (!metrics) throw std::runtime_error("cannot create training metric history");
   // This directory now describes a fresh session. Exact continuation above
   // retains the last published selection until its replacement succeeds.
   if (resume_path.empty()) std::filesystem::remove(directory / "selected.json");
  }
  write_file(manifest, serial::reflected_json(run, manifest_scratch, manifest_limits));
 }
 void Persist(TrainingRecord record, const std::optional<TrainingFinalFacts>& completed) {
  if (record.role == TrainingRecordRole::Live && record.progress.phase == TrainingPhase::Train) {
   if (!device_monitor) device_monitor.emplace(run.configuration.device_id);
   static_cast<mmltk::frameworks::gpu::CudaDeviceTelemetry&>(record.progress.scalars) = device_monitor->Sample();
  }
  record.run_id = run.run_id;
  record.attempt_id = run.attempt_id;
  if (record.progress.phase == TrainingPhase::Starting) record.attempt_configuration = run.configuration;
  const auto directory = run.configuration.output_dir;
  auto record_json = serial::reflected_json(record, std::span{scratch}.first(record_bytes), limits);
  try {
   append_file(directory / "metrics.jsonl", record_json);
  } catch (const std::exception& failure) {
   if (!completed || !run.configuration.deployment) throw;
   Fail(failure.what());
  }
  retain_training_source(document.sources, record);
  if (completed) {
   document.sources.selected = completed->selected;
   if (completed->selected && run.configuration.deployment) document.sources.deployment = TrainingDeployment{.precision = run.configuration.deployment->precision};
  }
  document.record = std::move(record);
  document.persistence = {degraded.load(), dropped.load(), error};
  document.final = completed;
  const auto progress_json = serial::reflected_json(document, scratch, {.max_bytes = kTrainingProgressDocumentBytes, .max_items = 131072, .max_depth = 32});
  if (completed) {
   write_file(directory / "results.json", progress_json);
   terminal_committed = true;
  }
  write_file(directory / "progress.json", progress_json);
  const auto& persisted = document.record;
  if (persisted.role == TrainingRecordRole::Epoch && persisted.progress.scope == TrainingRecordScope::Session && !persisted.progress.full_checkpoint_path.empty()) {
   run.checkpoint_attempt_id = run.attempt_id;
   write_file(directory / "run.json", serial::reflected_json(run, manifest_scratch, manifest_limits));
  }
  if (persisted.role == TrainingRecordRole::Epoch) append_file(directory / "log.txt", record_json);
 }
 void Work() noexcept {
  bool initialized = false;
  try {
   Initialize();
   initialized = true;
  } catch (const std::exception& failure) { Fail(failure.what()); } catch (...) {
   Fail("cannot initialize training persistence");
  }
  for (;;) {
   // Snapshot before examining queues. Atomic wait cannot miss a
   // rejection or Close between the queue check and sleeping.
   const auto observed = wake_generation.load();
   std::optional<TrainingRecord> record;
   std::optional<TrainingFinalFacts> completed;
   bool stop = false;
   {
    std::lock_guard lock(mutex);
    TrainingRecord* oldest = live ? &*live : nullptr;
    const auto consider = [&](TrainingRecord* candidate) {
     if (candidate && (!oldest || candidate->sequence < oldest->sequence)) oldest = candidate;
    };
    consider(boundaries.empty() ? nullptr : &boundaries.front());
    consider(epochs.empty() ? nullptr : &epochs.front());
    consider(terminal ? &*terminal : nullptr);
    if (oldest) {
     record = std::move(*oldest);
     if (live && oldest == &*live)
      live.reset();
     else if (!boundaries.empty() && oldest == &boundaries.front())
      boundaries.erase(boundaries.begin());
     else if (!epochs.empty() && oldest == &epochs.front())
      epochs.erase(epochs.begin());
     else {
      terminal.reset();
      completed = std::move(final);
     }
    } else
     stop = stopping.load();
   }
   // Failure notification precedes even an empty-queue shutdown.
   if (degraded.load() && !reported_failure) Fail("training telemetry is incomplete; history contains gaps");
   if (stop) return;
   if (record && !initialized) Drop();
   if (record && initialized) {
    try {
     Persist(std::move(*record), completed);
    } catch (const std::exception& failure) {
     Drop();
     Fail(failure.what());
    } catch (...) {
     Drop();
     Fail("cannot persist training telemetry record");
    }
   }
   if (!record) wake_generation.wait(observed);
  }
 }
};
TrainingTelemetryWriter::TrainingTelemetryWriter(TrainingRun run, std::filesystem::path resume_path) : impl_(std::make_unique<Impl>(std::move(run), std::move(resume_path))) {}
TrainingTelemetryWriter::~TrainingTelemetryWriter() noexcept {
 if (!impl_->finished && std::uncaught_exceptions() > impl_->uncaught) {
  auto progress = std::move(impl_->last_record.progress);
  progress.phase = TrainingPhase::Error;
  impl_->Complete(std::move(progress), std::nullopt, impl_->last_record.evaluated_weights);
 }
 Close();
}
const std::string& TrainingTelemetryWriter::attempt_id() const noexcept { return impl_->run.attempt_id; }
void TrainingTelemetryWriter::Submit(TrainingMetricProgress progress, TrainingRecordRole role, EvaluatedWeights weights) noexcept {
 const auto next = impl_->sequence.fetch_add(1);
 try {
  if (!bounded_paths(progress) || (role != TrainingRecordRole::Live && role != TrainingRecordRole::Boundary && role != TrainingRecordRole::Epoch)) {
   impl_->Drop();
   return;
  }
  auto record = Impl::Record(std::move(progress), role, weights, next);
  impl_->last_record = record;
  std::unique_lock lock(impl_->mutex, std::try_to_lock);
  if (!lock.owns_lock() || impl_->finished || impl_->stopping.load()) {
   impl_->Drop();
   return;
  }
  if (role == TrainingRecordRole::Live) {
   if (impl_->live) impl_->Drop();
   record.dropped_before = impl_->dropped.load();
   impl_->live = std::move(record);
  } else if (role == TrainingRecordRole::Epoch) {
   if (impl_->epochs.size() == epoch_capacity) {
    impl_->Drop();
    return;
   }
   record.dropped_before = impl_->dropped.load();
   impl_->epochs.push_back(std::move(record));
  } else {
   if (impl_->boundaries.size() == boundary_capacity) {
    impl_->Drop();
    return;
   }
   record.dropped_before = impl_->dropped.load();
   impl_->boundaries.push_back(std::move(record));
  }
  impl_->Wake();
 } catch (...) { impl_->Drop(); }
}
void TrainingTelemetryWriter::Finish(TrainingMetricProgress progress, TrainingFinalFacts facts) noexcept { impl_->Complete(std::move(progress), std::move(facts)); }
void TrainingTelemetryWriter::Fail(TrainingMetricProgress progress) noexcept { impl_->Complete(std::move(progress), std::nullopt); }
void TrainingTelemetryWriter::Close() noexcept {
 impl_->stopping.store(true);
 impl_->Wake();
 if (impl_->worker.joinable()) impl_->worker.join();
}
bool TrainingTelemetryWriter::HasCommittedSelection(const TrainingSelection& selected) const {
 const auto& state = *impl_;
 return !state.worker.joinable() && state.terminal_committed && state.document.sources.selected == selected;
}
void TrainingTelemetryWriter::PublishDeployment(const TrainingDeployment& outcome) {
 auto& state = *impl_;
 if (state.worker.joinable() || !state.terminal_committed || !state.document.final || !state.document.final->selected || !state.document.sources.deployment ||
     state.document.sources.deployment->precision != outcome.precision)
  throw std::logic_error("deployment requires a durable training terminal");
 auto previous = std::exchange(state.document.sources.deployment, outcome);
 nlohmann::json value;
 const auto& directory = state.run.configuration.output_dir;
 try {
  state.document.persistence = persistence();
  validate_training_progress_document(state.document, state.run.sources, state.run.configuration.requested_deployment_precision());
  value = serial::reflected_json(state.document, state.scratch, {.max_bytes = kTrainingProgressDocumentBytes, .max_items = 131072, .max_depth = 32});
  write_file(directory / "results.json", value);
 } catch (...) {
  state.document.sources.deployment = std::move(previous);
  throw;
 }
 // Results is authoritative. A failed progress mirror remains a persistence gap.
 try {
  write_file(directory / "progress.json", value);
 } catch (const std::exception& error) { state.Fail(error.what()); }
}
TrainingPersistence TrainingTelemetryWriter::persistence() const {
 std::lock_guard lock(impl_->mutex);
 return {impl_->degraded.load(), impl_->dropped.load(), impl_->error};
}
}  // namespace mmltk::backend::models::rfdetr
