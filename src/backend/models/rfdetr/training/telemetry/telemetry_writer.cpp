#include "telemetry_writer.h"
#include "checkpoint/detail/training_document.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "pch_std.h"
#include "pch_linux.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/contract/training_document_limits.h"
#include "common/io/json_file.h"
#include "frameworks/serialization/reflected_json.h"

namespace mmltk::backend::models::rfdetr {
/// Selects reflected JSON serialization for bounded training records and run documents.
namespace serial = mmltk::frameworks::serialization;

namespace {
/// Reserves space for ordinary evaluation, every model’s EMA or optimizer facts and the session
/// checkpoint during blocked persistence.
constexpr std::size_t epoch_capacity = kMaximumTrainingModels + 2;
/// Limits independent boundary records to twelve without consuming epoch or terminal capacity.
constexpr std::size_t boundary_capacity = 12;
/// Bounds all reserved record payloads together at sixteen MiB, including one coalescing live slot
/// and one terminal slot.
constexpr std::size_t queue_bytes =
    (epoch_capacity + boundary_capacity + 2) * kTrainingRecordLimits.max_bytes;
static_assert(queue_bytes == 16U * 1024U * 1024U);

// Boundary traffic cannot consume epoch or terminal reservations. Only Live
// records coalesce; every other accepted record retains independent custody.
/// Checks reflected byte limits for progress paths and optionally clears only offending paths.
bool admit_paths(TrainingMetricProgress& progress, bool clear_invalid) {
  bool valid = true;
  frameworks::reflection::visit_materialized_members<TrainingMetricProgress>(
      [&]<class Field>(const auto& policy) {
        if constexpr (std::same_as<typename Field::member_type, std::filesystem::path>) {
          auto& path = progress.*Field::pointer;
          if (path.native().size() > policy.constraint.maximum_bytes) {
            valid = false;
            if (clear_invalid)
              path.clear();
          }
        }
      });
  return valid;
}

/// Atomically replaces a telemetry JSON document or throws with the affected pathname.
void write_file(const std::filesystem::path& path, const nlohmann::json& value) {
  mmltk::common::io::throw_on_json_write_failure(
      mmltk::common::io::write_json_file_atomic(path, value), path, "training telemetry");
}

/// Appends one JSON line to training history and reports write failures with path context.
void append_file(const std::filesystem::path& path, const nlohmann::json& value) {
  mmltk::common::io::throw_on_json_write_failure(mmltk::common::io::append_json_line(path, value),
                                                 path, "training telemetry");
}

/// Writes the persistence warning to stderr without throwing, retrying interruptions and short
/// writes.
void report_persistence_failure() noexcept {
  constexpr std::string_view notice = kTrainingPersistenceFailureLine;
  std::size_t offset = 0;
  while (offset < notice.size()) {
    const auto written = ::write(STDERR_FILENO, notice.data() + offset, notice.size() - offset);
    if (written < 0 && errno == EINTR)
      continue;
    if (written <= 0)
      break;
    offset += static_cast<std::size_t>(written);
  }
}
}  // namespace

TrainingPreparationWriter::TrainingPreparationWriter(const TrainRequest& request) {
  if (request.distributed_worker && request.distributed_rank != 0)
    return;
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
  if (path_.empty())
    return;
  progress_ = {.stage = stage};
  Publish();
}

void TrainingPreparationWriter::Publish() noexcept {
  try {
    std::array<std::byte, kTrainingPreparationLimits.max_bytes> scratch{};
    write_file(path_, serial::reflected_json(progress_, scratch, kTrainingPreparationLimits));
  } catch (...) {
    path_.clear();
    report_persistence_failure();
  }
}

/// Owns bounded publication queues and the worker that persists a single training attempt.
struct TrainingTelemetryWriter::Impl final {
  /// Resolves resume settings, checks worker placement, assigns a new attempt identity and starts
  /// asynchronous persistence.
  explicit Impl(TrainingRun value, std::filesystem::path resume)
      : run(std::move(value)),
        resume_path(resume.empty() ? run.configuration.resume_path : std::move(resume)) {
    run.configuration = reusable_train_request(std::move(run.configuration));
    if (run.execution.worker_plan.empty())
      run.execution.worker_plan = run.configuration.worker_plan;
    if (run.configuration.worker_plan != run.execution.worker_plan)
      throw std::invalid_argument("telemetry placement differs from admitted ranks");
    run.attempt_id = training_artifact_identity();
    run.sources = training_source_catalog(run.configuration);
    if (run.sources.default_source)
      run.evaluated_weights = run.sources.default_source->weights;
    document.sources.catalog = run.sources;
    document.sources.execution = run.execution;
    document.sources.observations.reserve(run.sources.available.size());
    document.sources.failures.reserve(kMaximumTrainingModels + 1U);
    document.sources.distributions.reserve(kMaximumTrainingModels);
    worker = std::jthread([this] { Work(); });
  }

  /// Holds the reusable run configuration, execution placement and artifact identities.
  TrainingRun run;
  /// Names the resume checkpoint used to check the output directory and previous attempt identity
  /// against the saved history.
  std::filesystem::path resume_path;
  /// Accumulates the latest record, retained source facts and optional final selection for progress
  /// output.
  TrainingProgressDocument document;
  /// Protects queue admission, terminal handoff and stored persistence diagnostics.
  std::mutex mutex;
  /// Advances on notifications so the worker cannot sleep through a rejection or shutdown.
  std::atomic<std::uint64_t> wake_generation{0};
  /// Keeps only the newest pending live update and counts superseded records as lost.
  std::optional<TrainingRecord> live;
  /// Reserves independent ordered slots for accepted phase transitions.
  std::inplace_vector<TrainingRecord, boundary_capacity> boundaries;
  /// Retains epoch records independently of live coalescing and boundary capacity.
  std::inplace_vector<TrainingRecord, epoch_capacity> epochs;
  /// Reserves one final progress record even when other queues are full.
  std::optional<TrainingRecord> terminal;
  /// Holds optional selection and result facts paired with the terminal record.
  std::optional<TrainingFinalFacts> final;
  /// Allocates monotonically increasing submission positions including rejected attempts.
  std::atomic<std::uint64_t> sequence{0};
  /// Counts rejected, superseded or unpersisted records and terminal records with oversized paths.
  std::atomic<std::uint64_t> dropped{0};
  /// Marks any known publication loss or persistence failure.
  std::atomic<bool> degraded{false};
  /// Closes admission and requests worker exit once pending records drain.
  std::atomic<bool> stopping{false};
  /// Retains the first available persistence diagnostic truncated to 1,024 bytes.
  std::string error;
  /// Reuses a bounded serialization buffer for individual records and progress documents.
  std::vector<std::byte> scratch = std::vector<std::byte>(kTrainingProgressWireBytes);
  /// Provides separate serialization space for the training run manifest.
  std::vector<std::byte> manifest_scratch =
      std::vector<std::byte>(kTrainingManifestLimits.max_bytes);
  /// Suppresses duplicate persistence warnings on the captured stderr channel.
  bool reported_failure = false;
  /// Captures exception depth at construction to detect teardown during unwinding.
  const int uncaught = std::uncaught_exceptions();
  /// Preserves the latest formed nonterminal record for error publication during unwinding.
  TrainingRecord last_record;
  /// Closes further submissions once a terminal handoff has been accepted.
  bool finished = false;
  /// Records successful publication of the authoritative results document before its progress
  /// mirror.
  bool terminal_committed = false;
  /// Lazily samples CUDA device metrics for live training updates on the writer thread.
  std::optional<mmltk::frameworks::gpu::CudaDeviceMonitor> device_monitor;
  /// Runs initialization, queue draining, serialization and persistence failure reporting.
  std::jthread worker;

  /// Advances the notification generation and wakes the persistence worker.
  void Wake() noexcept {
    wake_generation.fetch_add(1);
    wake_generation.notify_one();
  }

  /// Counts one lost record and marks the attempt’s history incomplete.
  void RecordLoss() noexcept {
    dropped.fetch_add(1);
    degraded.store(true);
  }

  /// Records publication loss and wakes the worker even when no record was queued.
  void Drop() noexcept {
    RecordLoss();
    Wake();
  }

  /// Adds a record with the latest loss count or reports a drop when its reserved queue is full.
  void Enqueue(auto& queue, TrainingRecord&& record) {
    if (queue.size() == queue.capacity()) {
      Drop();
      return;
    }
    record.dropped_before = dropped.load();
    queue.push_back(std::move(record));
    Wake();
  }

  /// Combines progress and ordering information, preferring artifact-specific evaluated weights
  /// over the supplied default.
  static TrainingRecord Record(TrainingMetricProgress progress, TrainingRecordRole role,
                               EvaluatedWeights weights, std::uint64_t sequence) {
    TrainingRecord record;
    record.sequence = sequence;
    record.role = role;
    record.evaluated_weights = progress.artifact ? progress.artifact->weights : weights;
    record.progress = std::move(progress);
    return record;
  }

  /// Queues terminal facts under the publication lock and converts oversized paths into an error
  /// terminal without success results.
  void Complete(TrainingMetricProgress progress, std::optional<TrainingFinalFacts> facts,
                EvaluatedWeights weights = EvaluatedWeights::Ordinary) noexcept {
    const auto next = sequence.fetch_add(1);
    try {
      // Training has ended. Only this bounded publication lock may wait;
      // serialization, filesystem access and pipe reporting stay on Work.
      std::lock_guard lock(mutex);
      if (finished || stopping.load()) {
        Drop();
        return;
      }
      if (!admit_paths(progress, true)) {
        RecordLoss();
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
    } catch (...) {
      Drop();
    }
  }

  /// Records a bounded persistence diagnostic and emits a single warning through captured child
  /// stderr.
  void Fail(std::string_view message) noexcept {
    degraded.store(true);
    {
      std::lock_guard lock(mutex);
      try {
        if (error.empty())
          error.assign(message.substr(0, 1024));
      } catch (...) {
      }
    }
    if (!reported_failure) {
      // Product status travels through the already-captured child output.
      report_persistence_failure();
      reported_failure = true;
    }
  }

  /// Validates compatible resume history or creates fresh metrics and writes the manifest,
  /// preserving selection on continuation.
  void Initialize() {
    const auto& directory = run.configuration.output_dir;
    const auto manifest = directory / kTrainingRunFile;
    if (!resume_path.empty() && std::filesystem::exists(manifest)) {
      if (!std::filesystem::exists(directory / kTrainingMetricsFile) ||
          !std::filesystem::equivalent(std::filesystem::absolute(resume_path).parent_path(),
                                       directory))
        throw std::runtime_error(
            "selected output history is not associated with the resume checkpoint");
      auto previous = decode_training_run_json(
          read_training_document(manifest, kTrainingManifestLimits.max_bytes));
      if (previous.format_version != kTrainingRunFormat || previous.run_id.empty() ||
          (!run.run_id.empty() && previous.run_id != run.run_id) || previous.attempt_id.empty() ||
          previous.evaluated_weights != run.evaluated_weights ||
          previous.class_layout != run.class_layout || run.source_checkpoint_attempt_id.empty() ||
          (previous.checkpoint_attempt_id != run.source_checkpoint_attempt_id &&
           previous.attempt_id != run.source_checkpoint_attempt_id))
        throw std::runtime_error("resume history has an unsupported or incompatible run format");
      run.run_id = previous.run_id;
      run.checkpoint_attempt_id = run.source_checkpoint_attempt_id;
    } else {
      if (run.run_id.empty())
        run.run_id = training_artifact_identity();
      std::ofstream metrics(directory / kTrainingMetricsFile, std::ios::binary | std::ios::trunc);
      if (!metrics)
        throw std::runtime_error("cannot create training metric history");
      // This directory now describes a fresh session. Exact continuation above
      // retains the last published selection until its replacement succeeds.
      if (resume_path.empty())
        std::filesystem::remove(directory / kTrainingSelectionFile);
    }
    write_file(manifest, serial::reflected_json(run, manifest_scratch, kTrainingManifestLimits));
  }

  /// Projects persistence status and validates terminal run identity or standalone source facts
  /// before serialization.
  nlohmann::json ProgressJson() {
    document.persistence = {degraded.load(), dropped.load(), error};
    // Session-bound progress and selected results carry the complete run
    // identity. A standalone history may have no assigned session.
    if (document.record.role == TrainingRecordRole::Terminal) {
      if (!document.record.progress.session_id.empty() || document.sources.selected ||
          document.sources.deployment)
        validate_training_progress_document(document, run.sources,
                                            run.configuration.requested_deployment_precision());
      else
        validate_training_sources(document.sources, document.record);
    }
    return serial::reflected_json(document, scratch, kTrainingProgressDocumentLimits);
  }

  /// Appends attempt history, updates progress and publishes final results before the progress
  /// mirror when facts are available.
  void Persist(TrainingRecord record, const std::optional<TrainingFinalFacts>& completed) {
    if (record.role == TrainingRecordRole::Live && record.progress.phase == TrainingPhase::Train) {
      if (!device_monitor)
        device_monitor.emplace(run.configuration.device_id);
      static_cast<mmltk::frameworks::gpu::CudaDeviceTelemetry&>(record.progress.scalars) =
          device_monitor->Sample();
    }
    record.run_id = run.run_id;
    record.attempt_id = run.attempt_id;
    if (record.progress.phase == TrainingPhase::Starting)
      record.attempt_configuration = run.configuration;
    const auto& directory = run.configuration.output_dir;
    auto record_json = serial::reflected_json(
        record, std::span{scratch}.first(kTrainingRecordLimits.max_bytes), kTrainingRecordLimits);
    try {
      append_file(directory / kTrainingMetricsFile, record_json);
    } catch (const std::exception& failure) {
      if (!completed || !run.configuration.deployment)
        throw;
      Fail(failure.what());
    }
    retain_training_source(document.sources, record);
    if (completed) {
      document.sources.selected = completed->selected;
      if (completed->selected && run.configuration.deployment)
        document.sources.deployment =
            TrainingDeployment{.precision = run.configuration.deployment->precision};
    }
    document.record = std::move(record);
    document.final = completed;
    const auto progress_json = ProgressJson();
    if (completed) {
      write_file(directory / kTrainingResultsFile, progress_json);
      terminal_committed = true;
    }
    write_file(directory / kTrainingProgressFile, progress_json);
    const auto& persisted = document.record;
    if (persisted.role == TrainingRecordRole::Epoch &&
        persisted.progress.scope == TrainingRecordScope::Session &&
        !persisted.progress.full_checkpoint_path.empty()) {
      run.checkpoint_attempt_id = run.attempt_id;
      write_file(directory / kTrainingRunFile,
                 serial::reflected_json(run, manifest_scratch, kTrainingManifestLimits));
    }
    if (persisted.role == TrainingRecordRole::Epoch)
      append_file(directory / kTrainingLogFile, record_json);
  }

  /// Drains records in sequence order and reports failures before sleeping or shutting down,
  /// including an empty-queue close.
  void Work() noexcept {
    bool initialized = false;
    try {
      Initialize();
      initialized = true;
    } catch (const std::exception& failure) {
      Fail(failure.what());
    } catch (...) {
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
          if (candidate && (!oldest || candidate->sequence < oldest->sequence))
            oldest = candidate;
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
      if (degraded.load() && !reported_failure)
        Fail("training telemetry is incomplete; history contains gaps");
      if (stop)
        return;
      if (record && !initialized)
        Drop();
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
      if (!record)
        wake_generation.wait(observed);
    }
  }
};

TrainingTelemetryWriter::TrainingTelemetryWriter(TrainingRun run, std::filesystem::path resume_path)
    : impl_(std::make_unique<Impl>(std::move(run), std::move(resume_path))) {
}

TrainingTelemetryWriter::~TrainingTelemetryWriter() noexcept {
  if (!impl_->finished && std::uncaught_exceptions() > impl_->uncaught) {
    auto progress = std::move(impl_->last_record.progress);
    progress.phase = TrainingPhase::Error;
    impl_->Complete(std::move(progress), std::nullopt, impl_->last_record.evaluated_weights);
  }
  Close();
}

const std::string& TrainingTelemetryWriter::attempt_id() const noexcept {
  return impl_->run.attempt_id;
}

const TrainingSourceCatalog& TrainingTelemetryWriter::scheduled_sources() const noexcept {
  return impl_->run.sources;
}

void TrainingTelemetryWriter::Submit(TrainingMetricProgress progress, TrainingRecordRole role,
                                     EvaluatedWeights weights) noexcept {
  const auto next = impl_->sequence.fetch_add(1);
  try {
    if (!admit_paths(progress, false) ||
        (role != TrainingRecordRole::Live && role != TrainingRecordRole::Boundary &&
         role != TrainingRecordRole::Epoch)) {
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
      if (impl_->live)
        impl_->RecordLoss();
      record.dropped_before = impl_->dropped.load();
      impl_->live = std::move(record);
      impl_->Wake();
    } else if (role == TrainingRecordRole::Epoch)
      impl_->Enqueue(impl_->epochs, std::move(record));
    else
      impl_->Enqueue(impl_->boundaries, std::move(record));
  } catch (...) {
    impl_->Drop();
  }
}

void TrainingTelemetryWriter::Finish(TrainingMetricProgress progress,
                                     TrainingFinalFacts facts) noexcept {
  impl_->Complete(std::move(progress), std::move(facts));
}

void TrainingTelemetryWriter::Fail(TrainingMetricProgress progress) noexcept {
  impl_->Complete(std::move(progress), std::nullopt);
}

void TrainingTelemetryWriter::Close() noexcept {
  impl_->stopping.store(true);
  impl_->Wake();
  if (impl_->worker.joinable())
    impl_->worker.join();
}

bool TrainingTelemetryWriter::HasCommittedSelection(const TrainingSelection& selected) const {
  const auto& state = *impl_;
  return !state.worker.joinable() && state.terminal_committed &&
         state.document.sources.selected == selected;
}

void TrainingTelemetryWriter::PublishDeployment(const TrainingDeployment& outcome) {
  auto& state = *impl_;
  if (state.worker.joinable() || !state.terminal_committed || !state.document.final ||
      !state.document.final->selected || !state.document.sources.deployment ||
      state.document.sources.deployment->precision != outcome.precision)
    throw std::logic_error("deployment requires a durable training terminal");
  auto previous = std::exchange(state.document.sources.deployment, outcome);
  nlohmann::json value;
  const auto& directory = state.run.configuration.output_dir;
  try {
    value = state.ProgressJson();
    write_file(directory / kTrainingResultsFile, value);
  } catch (...) {
    state.document.sources.deployment = std::move(previous);
    throw;
  }
  // Results is authoritative. A failed progress mirror remains a persistence gap.
  try {
    write_file(directory / kTrainingProgressFile, value);
  } catch (const std::exception& error) {
    state.Fail(error.what());
  }
}

TrainingPersistence TrainingTelemetryWriter::persistence() const {
  std::lock_guard lock(impl_->mutex);
  return {impl_->degraded.load(), impl_->dropped.load(), impl_->error};
}
}  // namespace mmltk::backend::models::rfdetr
