#include "src/controller/subsystems/train/training_system.h"
#include <algorithm>
#include "src/common/types/utf8.h"
#include "src/frameworks/reflection/record_projection.h"
#include <atomic>
#include <condition_variable>
#include <future>
#include <format>
#include <thread>
#include <ranges>
#include <stdexcept>
#include <utility>
#include "src/common/concurrency/event_cancellation.h"
#include "src/controller/services/training/train_process_client.h"
#include "src/controller/services/training/train_run_store.h"
#include "src/backend/models/rfdetr/training/checkpoint.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/backend/models/rfdetr/core/class_layout.h"
#include "src/controller/subsystems/system/compute_intent_materializer.h"
import mmltk.common.logging.mmltk_logging;
namespace mmltk::controller {
namespace {
[[nodiscard]] std::string_view training_diagnostic_text(const std::string_view text) noexcept {
 std::size_t size = 0;
 while (size < text.size()) {
  const auto length = mmltk::common::types::utf8_prefix_length(text.substr(size));
  if (length == 0 || size + length > 1024U) break;
  size += length;
 }
 return text.substr(0, size);
}
[[nodiscard]] contracts::ProviderEffectResult reconcile_result(const services::VastReconciliation& result, const int fallback) {
 const int instance = result.instance ? result.instance->instance_id : fallback;
 using Source = services::VastReconciliation::Disposition;
 using Target = contracts::ProviderReconciliationDisposition;
 if (result.disposition == Source::Applied) return {.disposition = Target::Applied, .instance_id = instance};
 if (result.disposition == Source::NotApplied) return {.disposition = Target::NotApplied};
 return {.disposition = Target::Inconclusive, .instance_id = instance};
}
}  // namespace
mmltk::backend::models::rfdetr::TrainingCheckpointAdmission TrainingRuntime::InspectCheckpoint(const std::filesystem::path& path, std::stop_token stop) {
 return mmltk::backend::models::rfdetr::inspect_training_checkpoint(path, stop);
}
void TrainingRuntime::ReportFailure(const std::string_view detail, const std::optional<int> status) const noexcept {
 if (report_failures_) mmltk::common::logging::report_fatal("local training", detail, status);
}
NativeTrainingRuntime::NativeTrainingRuntime(NativeTrainingConfiguration configuration) : config_(std::move(configuration)) {}
contracts::ComputeTerminal NativeTrainingRuntime::Train(
 mmltk::backend::models::rfdetr::TrainRequest request, const std::stop_token stop, const std::function<void(const services::TrainProcessProgress&)>& progress, std::uint64_t generation) {
 const auto emit_terminal = [&](const services::TrainProcessExit* terminal, const std::string_view failure) {
  std::string diagnostic_message;
  config_.diagnostics.Emit([&] {
   diagnostic_message = "batch_size=" + std::to_string(request.batch_size) + " lanes=" + std::to_string(request.lanes);
   if (terminal && terminal->final_progress && terminal->final_progress->metrics) {
    const auto& metrics = *terminal->final_progress->metrics;
    diagnostic_message += " run_id=" + metrics.run_id + " attempt_id=" + metrics.attempt_id;
   }
   diagnostic_message += ' ';
   diagnostic_message.append(failure.substr(0, contracts::kComputeErrorCapacity));
   return services::RuntimeDiagnosticFact{
    .owner = contracts::DiagnosticOwner::Training,
    .event = terminal == nullptr            ? "training.failed"
             : terminal->signal_number != 0 ? "child.signaled"
                                            : "child.exited",
    .value = terminal ? static_cast<std::uint64_t>(terminal->exit_code) : 0U,
    .detail = terminal ? static_cast<std::uint64_t>(terminal->signal_number) : 0U,
    .device = request.device_ids.empty() ? request.device_id : request.device_ids.front(),
    .context = {.document_resource = request.output_dir.native()},
    .message = training_diagnostic_text(diagnostic_message)
   };
  });
 };
 try {
  if (config_.training_executable.empty()) throw contracts::UnavailableError("local training executable is unavailable");
  auto process = services::TrainProcessClient::launch(request, config_.training_executable, {}, {.diagnostics = config_.diagnostics, .source_memory = config_.source_memory});
  if (config_.diagnostics.valid()) {
   const auto ranks = mmltk::backend::models::rfdetr::training_devices(request);
   for (std::size_t rank = 0; rank < ranks.size(); ++rank)
    config_.diagnostics.Emit([&] {
     return services::RuntimeDiagnosticFact{
      .owner = contracts::DiagnosticOwner::Training, .event = "workflow.gpu_execution", .participant = "train", .sequence = generation, .value = rank, .detail = ranks.size(), .device = ranks[rank]
     };
    });
  }
  mmltk::common::concurrency::ScopedEventCancellation<services::TrainProcessStopSource> cancellation{stop};
  struct Observer final {
   const std::function<void(const services::TrainProcessProgress&)>* sink;
   static void Report(void* context, const services::TrainProcessProgress& value) noexcept {
    try {
     (*static_cast<Observer*>(context)->sink)(value);
    } catch (...) {}
   }
  } observer{&progress};
  const auto result = process.Run(cancellation.ConsumeToken(), {.context = &observer, .report = &Observer::Report});
  const auto& final = result.terminal.final_progress;
  const bool trained = final && final->sources.deployment && final->sources.selected && final->metrics && final->metrics->progress.phase == mmltk::backend::models::rfdetr::TrainingPhase::Completed;
  const auto outcome = (trained && result.terminal.outcome == services::TrainProcessExitOutcome::Cancelled) || result.terminal.outcome == services::TrainProcessExitOutcome::Succeeded
                        ? contracts::ComputeOperationOutcome::Succeeded
                       : result.terminal.outcome == services::TrainProcessExitOutcome::Cancelled ? contracts::ComputeOperationOutcome::Cancelled
                                                                                                 : contracts::ComputeOperationOutcome::Failed;
  auto terminal = contracts::make_compute_terminal(outcome, 0, result.terminal.final_progress ? result.terminal.final_progress->progress.completed : 0, {},
   outcome == contracts::ComputeOperationOutcome::Failed ? std::string_view{result.terminal.error} : std::string_view{});
  emit_terminal(&result.terminal, result.terminal.error);
  if (outcome == contracts::ComputeOperationOutcome::Failed) ReportFailure(result.terminal.error, result.terminal.exit_code);
  return terminal;
 } catch (const std::exception& error) {
  emit_terminal(nullptr, error.what());
  ReportFailure(error.what());
  throw;
 }
}
// CLEANUP-IGNORE: Query and reconciliation share only the provider guard and scoped cancellation; their provider operations and failure policies differ.
contracts::ProviderQueryResult NativeTrainingRuntime::Query(const contracts::ProviderPreferences& preferences, const std::stop_token stop) {
 if (!config_.provider.valid()) throw contracts::UnavailableError("provider access is unavailable");
 mmltk::common::concurrency::ScopedEventCancellation<services::VastCancellationSource> cancellation{stop};
 const auto offers = services::VastClient{config_.provider}.query(preferences, cancellation.token());
 return services::materialize_provider_query_result(offers);
}
contracts::ProviderEffectResult NativeTrainingRuntime::Mutate(const contracts::ProviderMutation mutation, const contracts::ProviderPreferences& preferences,
 const contracts::ProviderOfferIdentity offer, const int instance,
 // CLEANUP-IGNORE: Only the provider guard and scoped cancellation agree; query, mutation, and reconciliation settle differently.
 const std::string_view launch_token, const std::stop_token stop) {
 if (!config_.provider.valid()) throw contracts::UnavailableError("provider access is unavailable");
 mmltk::common::concurrency::ScopedEventCancellation<services::VastCancellationSource> cancellation{stop};
 services::VastEffectAttempt attempt;
 try {
  services::VastClient client{config_.provider};
  if (mutation == contracts::ProviderMutation::Create) {
   const auto created = client.create(offer.offer_id, preferences, launch_token, attempt, cancellation.token());
   if (!created.success || created.instance_id <= 0) return contracts::provider_effect_not_applied("provider did not allocate the selected offer");
   return {.disposition = contracts::ProviderReconciliationDisposition::Applied, .instance_id = created.instance_id};
  }
  client.mutate(mutation, instance, attempt, cancellation.token());
  return reconcile_result(client.reconcile({.mutation = mutation, .instance_id = instance, .launch_token = {}}, cancellation.token()), instance);
 } catch (const services::VastBridgeError& error) {
  const bool cancelled = error.kind() == services::VastBridgeFailureKind::Cancelled;
  return attempt.started() ? contracts::provider_effect_inconclusive(error.what(), cancelled) : contracts::provider_effect_not_applied(error.what(), cancelled);
 } catch (const std::exception& error) { return attempt.started() ? contracts::provider_effect_inconclusive(error.what()) : contracts::provider_effect_not_applied(error.what()); } catch (...) {
  return attempt.started() ? contracts::provider_effect_inconclusive("provider mutation failed") : contracts::provider_effect_not_applied("provider mutation failed");
 }
 // CLEANUP-IGNORE: Only the provider guard and scoped cancellation agree; query, mutation, and reconciliation settle differently.
}
contracts::ProviderEffectResult NativeTrainingRuntime::Reconcile(const services::VastReconciliationRequest& request, const std::stop_token stop) {
 if (!config_.provider.valid()) throw contracts::UnavailableError("provider access is unavailable");
 mmltk::common::concurrency::ScopedEventCancellation<services::VastCancellationSource> cancellation{stop};
 try {
  return reconcile_result(services::VastClient{config_.provider}.reconcile(request, cancellation.token()), request.instance_id);
 } catch (const services::VastBridgeError& error) {
  return contracts::provider_effect_inconclusive(error.what(), error.kind() == services::VastBridgeFailureKind::Cancelled);
 } catch (const std::exception& error) { return contracts::provider_effect_inconclusive(error.what()); } catch (...) {
  return contracts::provider_effect_inconclusive("provider reconciliation failed");
 }
}
class TrainingSystem::Impl final {
private:
 friend class TrainingSystem;

public:
 struct Pending final {
  contracts::ProviderMutation mutation = contracts::ProviderMutation::Create;
  contracts::ProviderOfferIdentity offer{};
  contracts::ProviderPreferences preferences{};
  int instance = 0;
  std::string launch_token;
 };
 Impl(SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model, std::optional<mmltk::common::system::ExecutionPolicyRequest> policy, RuntimeFactory factory,
  SystemEventSink<event_type> events, services::RuntimeDiagnosticTarget diagnostics)
     : settings_(settings), dataset_(dataset), model_(model), factory_(std::move(factory)), events_(std::move(events)), diagnostics_(std::move(diagnostics)) {
  if (!factory_) throw contracts::UnavailableError("training runtime factory is unavailable");
  std::promise<void> initialized;
  auto ready = initialized.get_future();
  inspection_worker_ = std::jthread([this, policy = std::move(policy), initialized = std::move(initialized)]() mutable {
   std::optional<mmltk::common::system::ScopedExecutionPolicy> placement;
   try {
    if (policy) placement.emplace(*policy);
   } catch (...) {
    initialized.set_exception(std::current_exception());
    return;
   }
   initialized.set_value();
   InspectLoop();
  });
  // Constructor failure unwinds through jthread's join before any captured
  // state disappears. No archive work is admitted until policy is verified.
  ready.get();
 }
 ~Impl() { StopInspection(); }
 void StopInspection() noexcept {
  std::stop_source stop{std::nostopstate};
  {
   std::scoped_lock lock(mutex_);
   inspection_shutdown_ = true;
   inspection_pending_.reset();
   inspection_admission_.reset();
   prepared_admission_.reset();
   stop = inspection_stop_;
  }
  stop.request_stop();
  inspection_ready_.notify_one();
  if (inspection_worker_.joinable()) inspection_worker_.join();
 }
 mmltk::backend::models::rfdetr::TrainingCheckpointInspection Inspect(std::filesystem::path path) {
  using Status = mmltk::backend::models::rfdetr::TrainingInspectionStatus;
  std::stop_source previous{std::nostopstate};
  mmltk::backend::models::rfdetr::TrainingCheckpointInspection result;
  {
   std::scoped_lock lock(mutex_);
   if (inspection_shutdown_) throw contracts::UnavailableError("checkpoint inspection is shutting down");
   const auto generation = contracts::next_compute_generation(state_.inspection.generation);
   if (!generation) throw contracts::FailedError("checkpoint inspection generation exhausted");
   previous = inspection_stop_;
   inspection_stop_ = path.empty() ? std::stop_source{std::nostopstate} : std::stop_source{};
   state_.inspection = {.generation = *generation, .path = std::move(path), .status = Status::Running, .checkpoint = {}, .error = {}};
   inspection_admission_.reset();
   prepared_admission_.reset();
   if (state_.inspection.path.empty()) {
    state_.inspection.status = Status::Cancelled;
    inspection_pending_.reset();
   } else {
    inspection_pending_ = state_.inspection;
   }
   result = state_.inspection;
   AdvanceObservation();
  }
  previous.request_stop();
  inspection_ready_.notify_one();
  return result;
 }
 void InspectLoop() noexcept {
  using Status = mmltk::backend::models::rfdetr::TrainingInspectionStatus;
  std::unique_ptr<TrainingRuntime> inspector;
  for (;;) {
   mmltk::backend::models::rfdetr::TrainingCheckpointInspection current;
   std::stop_token stop;
   {
    std::unique_lock lock(mutex_);
    inspection_ready_.wait(lock, [&] { return inspection_shutdown_ || inspection_pending_.has_value(); });
    if (inspection_shutdown_) return;
    current = std::move(*inspection_pending_);
    inspection_pending_.reset();
    stop = inspection_stop_.get_token();
   }
   std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> admission;
   try {
    if (!inspector) inspector = factory_();
    if (!inspector) throw std::runtime_error("checkpoint inspection runtime unavailable");
    admission = std::make_shared<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission>(inspector->InspectCheckpoint(current.path, stop));
    admission->RequireUnchanged(stop);
    current.checkpoint = mmltk::frameworks::reflection::project_record<mmltk::backend::models::rfdetr::TrainingCheckpointCapability>(admission->checkpoint());
    current.status = Status::Ready;
   } catch (const std::exception& error) {
    current.status = Status::Failed;
    current.error = std::string_view{error.what()}.substr(0, 1024);
   } catch (...) {
    current.status = Status::Failed;
    current.error = "checkpoint inspection failed";
   }
   if (stop.stop_requested()) current.status = Status::Cancelled;
   if (current.status != Status::Ready) {
    current.checkpoint.reset();
    admission.reset();
   }
   {
    std::scoped_lock lock(mutex_);
    if (inspection_shutdown_ || state_.inspection.generation != current.generation) continue;
    state_.inspection = current;
    inspection_admission_ = std::move(admission);
    AdvanceObservation();
   }
   direct::PublishLazyNoexcept(events_, [&] { return event_type{TrainingInspectionChanged{std::move(current)}}; });
  }
 }
 std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> PreparedCheckpoint(const std::filesystem::path& path) const {
  std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> admission;
  {
   std::scoped_lock lock(mutex_);
   const auto& inspection = state_.inspection;
   if (inspection.status != mmltk::backend::models::rfdetr::TrainingInspectionStatus::Ready || !inspection_admission_ || (path != inspection.path && path != inspection_admission_->checkpoint().path))
    throw contracts::InvalidIntentError("inspect the selected checkpoint before preparing resume");
   admission = inspection_admission_;
  }
  admission->RequireUnchanged();
  {
   std::scoped_lock lock(mutex_);
   if (admission != inspection_admission_) throw contracts::InvalidIntentError("checkpoint inspection selection changed");
  }
  return admission;
 }
 TrainingRuntime& runtime() {
  if (!runtime_) {
   runtime_ = factory_();
   if (runtime_) runtime_->report_failures_ = false;
  }
  if (!runtime_) throw std::runtime_error("training runtime is unavailable");
  return *runtime_;
 }
 [[nodiscard]] TrainingSnapshot snapshot() const {
  std::scoped_lock lock(mutex_);
  return state_;
 }
 [[nodiscard]] direct::LocalRun::Notification notification(event_type event) {
  return [this, event = std::move(event)]() mutable noexcept {
   if (!events_) return;
   try {
    events_(std::move(event));
   } catch (...) {}
  };
 }
 services::TrainRunStore run_store_;
 std::mutex run_store_mutex_;
 [[nodiscard]] TrainingSnapshot Start(std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> admission = {}) {
  const auto resume = admission ? admission->checkpoint().path : std::filesystem::path{};
  auto facts = settings_.materialization_facts();
  if (!facts.loaded) throw contracts::UnavailableError("settings are unavailable");
  if (resume.empty())
   facts.settings.workflows.train.request.resume_path.clear();
  else if (facts.settings.workflows.train.request.resume_path != resume)
   throw contracts::InvalidIntentError("Resume settings no longer match the selected checkpoint");
  contracts::ModelSelection selection;
  if (admission) {
   // Session inspection already admitted every model; its manifest is not a weights archive.
   auto input = subsystems::system::ComputeIntentMaterializer::ModelInputFor(facts.settings, contracts::FeatureId::Train);
   if (!input) throw contracts::InvalidIntentError(input.error().detail);
   if (input->key.from_scratch) throw contracts::InvalidIntentError("Resume requires the restored session selection");
   selection = {.key = std::move(input->key), .inspection_device = input->inspection_device, .artifact = resume.string(), .encoder_pretraining = admission->checkpoint().encoder_pretraining};
   if (admission->checkpoint().class_layout) selection.class_layout = mmltk::backend::models::rfdetr::ResolvedClassLayout(*admission->checkpoint().class_layout).summary();
  } else {
   selection = model_.selection();
  }
  run_.Start({
   .prepare =
    [this, admission, revision = facts.revision] {
   settings_.LockTrainingConfiguration(revision);
   try {
    std::scoped_lock lock(mutex_);
    if (admission && (admission != inspection_admission_ || admission != prepared_admission_)) throw contracts::InvalidIntentError("prepare the selected checkpoint before Resume");
    prepared_admission_.reset();
    const auto next = contracts::next_compute_generation(state_.local.generation_frontier);
    if (!next) throw contracts::FailedError("training operation generation exhausted");
    state_.activity = TrainingActivity::Local;
    state_.local.output = {};
    state_.metrics.reset();
    state_.sources = {};
    state_.persistence = {};
    state_.local.active = true;
    state_.local.generation_frontier = *next;
    state_.local.progress = {};
    state_.local.terminal = contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Running, state_.local.generation_frontier);
    state_.local.terminal.detail = "Inspecting selected training inputs";
    AdvanceObservation();
   } catch (...) {
    settings_.UnlockTrainingConfiguration();
    throw;
   }
  },
   .work = [this, settings = facts.settings, revision = facts.revision, selection, admission](const std::stop_token stop) mutable -> direct::LocalRun::Notification {
   contracts::ComputeTerminal terminal;
   bool failed = false;
   std::atomic_bool malformed_progress = false;
   try {
    const auto& selected = settings.workflows.train.request;
    const auto generation = [this] {
     std::scoped_lock lock(mutex_);
     return state_.local.generation_frontier;
    }();
    std::string diagnostic_message;
    diagnostics_.Emit([&] {
     diagnostic_message = std::format("requested_preset={} requested_resolution={} prepared_preset={} prepared_resolution={} validation={} test={}", selected.preset_name, selected.resolution,
      selection.key.preset, selection.key.resolution, selected.val_compiled_path.native(), selected.test_compiled_path.native());
     return services::RuntimeDiagnosticFact{
      .owner = contracts::DiagnosticOwner::Training,
      .event = "training.inputs",
      .participant = "train",
      .sequence = generation,
      .value = revision,
      .detail = selection.key.resolution,
      .context = {.document_resource = selected.train_compiled_path.native()},
      .message = training_diagnostic_text(diagnostic_message)
     };
    });
    contracts::ArtifactInspection inspection;
    if (!stop.stop_requested()) {
     inspection = dataset_.Inspect({selected.train_compiled_path, selected.val_compiled_path, selected.test_compiled_path}, selection.key.preset, selection.key.resolution, stop);
    }
    if (stop.stop_requested()) {
     terminal = contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
    } else {
     auto request = subsystems::system::ComputeIntentMaterializer::LocalTrain(settings, inspection, selection);
     if (!request) throw contracts::InvalidIntentError(request.error().detail);
     std::optional<mmltk::backend::models::rfdetr::TrainingCheckpoint> continuation;
     if (!request->resume_path.empty()) {
      if (!admission || admission->checkpoint().path != request->resume_path) throw contracts::InvalidIntentError("Resume does not match its admitted checkpoint");
      admission->RequireUnchanged(stop);
      continuation = admission->checkpoint();
      if (!continuation->resumable) throw contracts::InvalidIntentError("selected artifact is not resumable");
     }
     if (stop.stop_requested()) throw mmltk::backend::models::rfdetr::ArtifactPublicationCancelled{};
     request->output_dir = services::TrainRunStore::ResolveOutput(request->output_dir, continuation, settings.workflows.train.output.automatic);
     {
      std::scoped_lock lock(mutex_);
      state_.local.output.directory = request->output_dir.string();
      state_.metrics.reset();
      state_.sources = {};
      state_.persistence = {};
      AdvanceObservation();
     }
     direct::PublishLazyNoexcept(events_, [&] { return event_type{TrainingChanged{snapshot()}}; });
     if (admission) admission->RequireUnchanged(stop);
     terminal = runtime().Train(std::move(*request), stop, [this, revision, &malformed_progress](const services::TrainProcessProgress& update) {
      const auto& progress = update.progress;
      if (!progress.valid()) {
       malformed_progress.store(true, std::memory_order_relaxed);
       return;
      }
      TrainingProgress observation;
      {
       std::scoped_lock lock(mutex_);
       if (!state_.local.active || !contracts::compute_progress_follows(progress, state_.local.progress.sequence)) return;
       if (update.metrics || update.failure.empty()) {
        state_.local.progress = progress;
        state_.sources = update.sources;
        state_.persistence = update.persistence;
       } else {
        state_.local.progress.sequence = progress.sequence;
        state_.local.progress.status = progress.status;
       }
       if (update.metrics) state_.metrics = update.metrics;
       if (state_.sources.execution) {
        state_.sources.execution->training.settings_revision = revision;
        state_.sources.execution->validation.settings_revision = revision;
        state_.sources.execution->training.operation_generation = state_.local.generation_frontier;
        state_.sources.execution->validation.operation_generation = state_.local.generation_frontier;
       }
       if (!update.failure.empty())
        state_.local.terminal = contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Failed, state_.local.generation_frontier, state_.local.progress.completed, {}, update.failure);
       else if (state_.local.terminal.outcome == contracts::ComputeOperationOutcome::Running)
        state_.local.terminal.detail.clear();
       AdvanceObservation();
       observation = {
        .revision = state_.revision,
        .activity = state_.activity,
        .local = state_.local,
        .metrics = state_.metrics,
        .sources = state_.sources,
        .persistence = state_.persistence,
       };
      }
      if (!update.metrics && update.failure.empty())
       diagnostics_.Emit([&] {
        return services::RuntimeDiagnosticFact{
         .owner = contracts::DiagnosticOwner::Training,
         .event = "training.preparation",
         .participant = "train",
         .sequence = observation.local.generation_frontier,
         .value = progress.completed,
         .detail = progress.total,
         .message = progress.status
        };
       });
      direct::PublishLazyNoexcept(events_, [&] { return event_type{std::move(observation)}; });
     }, generation);
    }
    if (malformed_progress.load(std::memory_order_relaxed) || !terminal.valid_worker_terminal()) throw std::runtime_error("local training runtime returned an invalid result");
    failed = terminal.outcome == contracts::ComputeOperationOutcome::Failed;
   } catch (const mmltk::backend::models::rfdetr::ArtifactPublicationCancelled&) { terminal = contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled); } catch (...) {
    failed = true;
    terminal = contracts::compute_failure_terminal(std::current_exception(), "local training failed");
   }
   if (stop.stop_requested() && !failed) {
    std::scoped_lock lock(mutex_);
    if (!(state_.sources.selected && state_.sources.deployment && state_.metrics && state_.metrics->progress.phase == mmltk::backend::models::rfdetr::TrainingPhase::Completed))
     terminal = contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
   }
   return SettleLocal(std::move(terminal));
  },
   .failure = [this](std::exception_ptr failure) { return FailLocal(failure); },
  });
  return snapshot();
 }
 [[nodiscard]] TrainingSnapshot Query() {
  const auto preferences = settings_.provider_preferences();
  if (!preferences.valid()) throw contracts::UnavailableError("provider preferences are unavailable");
  run_.Start({
   .prepare =
    [this] {
   std::scoped_lock lock(mutex_);
   const auto next = contracts::next_compute_generation(state_.offers.revision);
   if (!next || !contracts::next_compute_generation(*next)) throw contracts::FailedError("provider query revision exhausted");
   state_.activity = TrainingActivity::ProviderQuery;
   state_.offers.revision = *next;
   state_.offers.outcome = contracts::ProviderQueryOutcome::Idle;
   state_.offers.cancellation_requested = false;
   state_.offers.detail.clear();
   AdvanceObservation();
  },
   .work = [this, preferences](const std::stop_token stop) -> direct::LocalRun::Notification {
   contracts::ProviderQueryResult result;
   bool failed = false;
   try {
    result = contracts::normalize_provider_query_result(runtime().Query(preferences, stop));
    failed = result.outcome == contracts::ProviderQueryOutcome::Failed || result.outcome == contracts::ProviderQueryOutcome::Rejected;
   } catch (const std::exception& error) {
    failed = true;
    result = {.outcome = contracts::ProviderQueryOutcome::Failed, .detail = contracts::bounded_provider_detail(error.what())};
   } catch (...) {
    failed = true;
    result = {.outcome = contracts::ProviderQueryOutcome::Failed, .detail = "provider query failed"};
   }
   if (failed) runtime_.reset();
   {
    std::scoped_lock lock(mutex_);
    AdvanceRevision(state_.offers.revision, "provider query revision exhausted");
    if (stop.stop_requested()) {
     result.outcome = contracts::ProviderQueryOutcome::Cancelled;
     result.detail = "provider query cancelled";
     result.offers.clear();
     failed = false;
    }
    state_.offers.outcome = result.outcome;
    state_.offers.cancellation_requested = false;
    state_.offers.detail = contracts::bounded_provider_detail(result.detail);
    state_.offers.offers = result.outcome == contracts::ProviderQueryOutcome::Succeeded ? std::move(result.offers) : std::vector<contracts::ProviderOffer>{};
    // CLEANUP-IGNORE: Query settlement clears selection; local-compute settlement owns terminal
    // progress instead.
    state_.offers.selected.reset();
    state_.activity = TrainingActivity::Idle;
    AdvanceObservation();
   }
   auto settled = snapshot();
   return notification(event_type{TrainingChanged{std::move(settled)}});
  },
   .failure = [this](std::exception_ptr) { return FailQuery(); },
  });
  return snapshot();
 }
 [[nodiscard]] TrainingSnapshot Mutate(Pending pending, const bool reconcile) {
  auto failure_pending = pending;
  run_.Start({
   .prepare =
    [this] {
   std::scoped_lock lock(mutex_);
   const auto next = contracts::next_compute_generation(state_.remote.revision);
   if (!next || !contracts::next_compute_generation(*next)) throw contracts::FailedError("remote operation revision exhausted");
   state_.activity = TrainingActivity::Remote;
   state_.remote.revision = *next;
   state_.remote.outcome = contracts::RemoteOperationOutcome::Idle;
   state_.remote.detail.clear();
   AdvanceObservation();
  },
   .work = [this, pending = std::move(pending), reconcile](const std::stop_token stop) mutable -> direct::LocalRun::Notification {
   contracts::ProviderEffectResult result;
   bool worker_failed = false;
   try {
    result = reconcile ? runtime().Reconcile({.mutation = pending.mutation,
                                              .instance_id = pending.mutation == contracts::ProviderMutation::Create ? 0 : pending.instance,
                                              .launch_token = pending.mutation == contracts::ProviderMutation::Create ? pending.launch_token : std::string{}},
                          stop)
                       : runtime().Mutate(pending.mutation, pending.preferences, pending.offer, pending.instance, pending.launch_token, stop);
    if (!result.valid()) throw std::runtime_error("provider runtime returned an invalid effect");
   } catch (const std::exception& error) {
    worker_failed = true;
    result = contracts::provider_effect_not_applied(error.what());
   } catch (...) {
    worker_failed = true;
    result = contracts::provider_effect_not_applied("provider operation failed");
   }
   if (worker_failed) runtime_.reset();
   {
    std::scoped_lock lock(mutex_);
    SettleRemote(pending, result, reconcile);
    AdvanceRevision(state_.remote.revision, "remote operation revision exhausted");
    state_.activity = TrainingActivity::Idle;
    AdvanceObservation();
   }
   auto settled = snapshot();
   return notification(event_type{TrainingChanged{std::move(settled)}});
  },
   .failure = [this, pending = std::move(failure_pending)](std::exception_ptr) mutable -> direct::LocalRun::Notification { return FailRemote(std::move(pending)); },
  });
  return snapshot();
 }
 [[nodiscard]] direct::LocalRun::Notification SettleLocal(contracts::ComputeTerminal terminal) {
  const bool failed = terminal.outcome == contracts::ComputeOperationOutcome::Failed;
  if (failed) runtime_.reset();
  {
   std::scoped_lock lock(mutex_);
   terminal.generation = state_.local.generation_frontier;
   state_.local.active = false;
   state_.activity = TrainingActivity::Idle;
   state_.local.terminal = std::move(terminal);
   AdvanceObservation();
  }
  settings_.UnlockTrainingConfiguration();
  auto settled = snapshot();
  diagnostics_.Emit([&] {
   return services::RuntimeDiagnosticFact{
    .owner = contracts::DiagnosticOwner::Training,
    .event = failed ? "training.operation.failed" : "training.operation.settled",
    .participant = "train",
    .sequence = settled.local.terminal.generation,
    .value = settled.revision,
    .detail = static_cast<std::uint64_t>(settled.local.terminal.outcome),
    .context = {.document_resource = settled.local.output.directory},
    .message = training_diagnostic_text(settled.local.terminal.detail)
   };
  });
  if (failed) mmltk::common::logging::report_fatal("local training", settled.local.terminal.detail);
  return notification(event_type{TrainingChanged{std::move(settled)}});
 }
 [[nodiscard]] direct::LocalRun::Notification FailLocal(std::exception_ptr failure) { return SettleLocal(contracts::compute_failure_terminal(failure, "local training worker failed")); }
 [[nodiscard]] direct::LocalRun::Notification FailQuery() {
  runtime_.reset();
  {
   std::scoped_lock lock(mutex_);
   state_.activity = TrainingActivity::Idle;
   AdvanceRevision(state_.offers.revision, "provider query revision exhausted");
   state_.offers.outcome = contracts::ProviderQueryOutcome::Failed;
   state_.offers.cancellation_requested = false;
   state_.offers.offers.clear();
   state_.offers.selected.reset();
   state_.offers.detail = "provider query worker failed";
   AdvanceObservation();
  }
  return notification(event_type{TrainingChanged{snapshot()}});
 }
 [[nodiscard]] direct::LocalRun::Notification FailRemote(Pending pending) {
  runtime_.reset();
  {
   std::scoped_lock lock(mutex_);
   pending_ = std::move(pending);
   state_.activity = TrainingActivity::Idle;
   AdvanceRevision(state_.remote.revision, "remote operation revision exhausted");
   state_.remote.phase = contracts::RemoteSessionPhase::Unknown;
   state_.remote.outcome = contracts::RemoteOperationOutcome::Inconclusive;
   state_.remote.reconciliation_pending = true;
   state_.remote.detail = "provider operation worker failed";
   AdvanceObservation();
  }
  return notification(event_type{TrainingChanged{snapshot()}});
 }
 void SettleRemote(const Pending& operation, const contracts::ProviderEffectResult& result, bool reconcile) {
  using Disposition = contracts::ProviderReconciliationDisposition;
  if (result.disposition == Disposition::Applied) {
   if (operation.mutation == contracts::ProviderMutation::Create && result.instance_id <= 0) {
    pending_ = operation;
    state_.remote.phase = contracts::RemoteSessionPhase::Unknown;
    state_.remote.outcome = contracts::RemoteOperationOutcome::Inconclusive;
    state_.remote.detail = "provider create applied without an instance identity";
   } else {
    pending_.reset();
    state_.remote.instance_id = operation.mutation == contracts::ProviderMutation::Create ? result.instance_id : operation.instance;
    state_.remote.phase = operation.mutation == contracts::ProviderMutation::Stop ? contracts::RemoteSessionPhase::Stopped : contracts::RemoteSessionPhase::Running;
    state_.remote.outcome = contracts::RemoteOperationOutcome::Applied;
    state_.remote.detail.clear();
   }
  } else if (result.disposition == Disposition::Inconclusive) {
   pending_ = operation;
   state_.remote.phase = contracts::RemoteSessionPhase::Unknown;
   state_.remote.outcome = contracts::RemoteOperationOutcome::Inconclusive;
   state_.remote.detail =
    contracts::bounded_provider_detail(result.detail.empty() ? (reconcile ? "provider reconciliation is inconclusive" : "provider mutation reconciliation is inconclusive") : result.detail);
  } else {
   pending_.reset();
   state_.remote.outcome = result.cancelled ? contracts::RemoteOperationOutcome::Cancelled : contracts::RemoteOperationOutcome::Failed;
   state_.remote.detail = contracts::bounded_provider_detail(result.detail.empty() ? "provider mutation was not applied" : result.detail);
   if (operation.mutation == contracts::ProviderMutation::Create) {
    state_.remote.phase = contracts::RemoteSessionPhase::Absent;
    state_.remote.instance_id = 0;
   } else {
    state_.remote.phase = operation.mutation == contracts::ProviderMutation::Start ? contracts::RemoteSessionPhase::Stopped : contracts::RemoteSessionPhase::Running;
   }
  }
  state_.remote.reconciliation_pending = pending_.has_value();
 }
 static void AdvanceRevision(std::uint64_t& revision, const char* detail) {
  const auto next = contracts::next_compute_generation(revision);
  if (!next) throw contracts::FailedError(detail);
  revision = *next;
 }
 void AdvanceObservation() { AdvanceRevision(state_.revision, "training observation revision exhausted"); }

private:
 SettingsSystem& settings_;
 DatasetSystem& dataset_;
 ModelSystem& model_;
 RuntimeFactory factory_;
 SystemEventSink<event_type> events_;
 services::RuntimeDiagnosticTarget diagnostics_;
 mutable std::mutex mutex_;
 TrainingSnapshot state_{};
 std::unique_ptr<TrainingRuntime> runtime_;
 std::optional<Pending> pending_;
 std::condition_variable inspection_ready_;
 std::optional<mmltk::backend::models::rfdetr::TrainingCheckpointInspection> inspection_pending_;
 std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> inspection_admission_;
 std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> prepared_admission_;
 std::stop_source inspection_stop_;
 bool inspection_shutdown_ = false;
 std::jthread inspection_worker_;
 // CLEANUP-IGNORE: Training owns one LocalRun behind its sealed facade; compute systems have separate cores.
 direct::LocalRun run_;
};
TrainingSystem::TrainingSystem(SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model, std::optional<mmltk::common::system::ExecutionPolicyRequest> policy, RuntimeFactory factory,
 SystemEventSink<event_type> events, services::RuntimeDiagnosticTarget diagnostics)
    : impl_(std::make_unique<Impl>(settings, dataset, model, std::move(policy), std::move(factory), std::move(events), std::move(diagnostics))) {}
TrainingSystem::~TrainingSystem() = default;
mmltk::backend::models::rfdetr::TrainingOpenedRun TrainingSystem::OpenRun(mmltk::backend::models::rfdetr::TrainingDirectoryQuery query) {
 std::lock_guard store_lock(impl_->run_store_mutex_);
 return impl_->run_store_.Open(query.directory);
}
mmltk::backend::models::rfdetr::TrainingHistoryPage TrainingSystem::History(mmltk::backend::models::rfdetr::TrainingHistoryQuery query) {
 std::lock_guard lock(impl_->run_store_mutex_);
 return impl_->run_store_.Read(query);
}
mmltk::backend::models::rfdetr::TrainingCheckpointInspection TrainingSystem::InspectCheckpoint(mmltk::backend::models::rfdetr::TrainingCheckpointQuery query) {
 if (query.path.empty()) throw contracts::InvalidIntentError("checkpoint path is empty");
 return impl_->Inspect(std::move(query.path));
}
mmltk::backend::models::rfdetr::TrainingCheckpointInspection TrainingSystem::CancelCheckpointInspection() { return impl_->Inspect({}); }
mmltk::backend::models::rfdetr::TrainingCheckpointCapability TrainingSystem::PrepareResume(mmltk::backend::models::rfdetr::TrainingCheckpointQuery query) {
 if (snapshot().activity != TrainingActivity::Idle) throw contracts::BusyError("training is active");
 const auto admission = impl_->PreparedCheckpoint(query.path);
 const auto& checkpoint = admission->checkpoint();
 if (!checkpoint.resumable || !checkpoint.configuration) throw contracts::InvalidIntentError("selected artifact is not a full resumable checkpoint");
 impl_->settings_.RestoreTrainingCheckpoint(*checkpoint.configuration, checkpoint.path);
 {
  std::scoped_lock lock(impl_->mutex_);
  if (admission != impl_->inspection_admission_) throw contracts::InvalidIntentError("checkpoint inspection selection changed");
  impl_->prepared_admission_ = admission;
 }
 return mmltk::frameworks::reflection::project_record<mmltk::backend::models::rfdetr::TrainingCheckpointCapability>(checkpoint);
}
TrainingSnapshot TrainingSystem::Resume(mmltk::backend::models::rfdetr::TrainingCheckpointQuery query) {
 const auto admission = impl_->PreparedCheckpoint(query.path);
 const auto& checkpoint = admission->checkpoint();
 if (!checkpoint.resumable) throw contracts::InvalidIntentError("selected artifact is not resumable");
 return impl_->Start(admission);
}
TrainingSnapshot TrainingSystem::Start(contracts::WorkflowIntent<contracts::FeatureId::Train>) { return impl_->Start(); }
TrainingSnapshot TrainingSystem::Stop(contracts::WorkflowIntent<contracts::FeatureId::Train>) noexcept {
 TrainingSnapshot result;
 std::stop_source stop{std::nostopstate};
 {
  std::scoped_lock lock(impl_->mutex_);
  if (impl_->state_.activity == TrainingActivity::Local && impl_->state_.local.terminal.outcome != contracts::ComputeOperationOutcome::CancellationRequested) {
   stop = impl_->run_.CurrentStopSource();
   impl_->state_.local.terminal = contracts::make_compute_terminal(contracts::ComputeOperationOutcome::CancellationRequested, impl_->state_.local.generation_frontier);
   impl_->AdvanceObservation();
  }
  result = impl_->state_;
 }
 static_cast<void>(stop.request_stop());
 return result;
}
void TrainingSystem::Shutdown() noexcept {
 static_cast<void>(Stop({}));
 impl_->StopInspection();
 impl_->run_.StopAndJoin();
}
TrainingSnapshot TrainingSystem::Query(contracts::ProviderQueryIntent) { return impl_->Query(); }
TrainingSnapshot TrainingSystem::Select(const contracts::ProviderOfferIdentity identity) {
 if (impl_->run_.active()) throw contracts::BusyError("training operation is active");
 std::scoped_lock lock(impl_->mutex_);
 if (impl_->state_.activity != TrainingActivity::Idle) throw contracts::BusyError("training operation is active");
 if (!identity.valid() || std::ranges::find(impl_->state_.offers.offers, identity.offer_id, &contracts::ProviderOffer::offer_id) == impl_->state_.offers.offers.end())
  throw contracts::InvalidIntentError("selected provider offer is stale or unknown");
 Impl::AdvanceRevision(impl_->state_.offers.revision, "provider selection revision exhausted");
 impl_->state_.offers.selected = identity;
 impl_->state_.offers.detail.clear();
 impl_->AdvanceObservation();
 return impl_->state_;
}
TrainingSnapshot TrainingSystem::Clear(contracts::ProviderClearIntent) {
 std::stop_source stop{std::nostopstate};
 TrainingSnapshot result;
 {
  std::scoped_lock lock(impl_->mutex_);
  if (impl_->state_.activity == TrainingActivity::ProviderQuery) {
   if (impl_->state_.offers.cancellation_requested) throw contracts::BusyError("provider query cancellation is already requested");
   Impl::AdvanceRevision(impl_->state_.offers.revision, "provider clear revision exhausted");
   stop = impl_->run_.CurrentStopSource();
   impl_->state_.offers.cancellation_requested = true;
   impl_->state_.offers.detail = "provider query cancellation requested";
   impl_->state_.offers.offers.clear();
   impl_->state_.offers.selected.reset();
   impl_->AdvanceObservation();
  } else if (impl_->state_.activity != TrainingActivity::Idle || impl_->run_.CurrentStopSource().stop_possible()) {
   throw contracts::BusyError("training operation is active");
  } else {
   Impl::AdvanceRevision(impl_->state_.offers.revision, "provider clear revision exhausted");
   const auto revision = impl_->state_.offers.revision;
   impl_->state_.offers = {};
   impl_->state_.offers.revision = revision;
   impl_->AdvanceObservation();
  }
  result = impl_->state_;
 }
 static_cast<void>(stop.request_stop());
 return result;
}
TrainingSnapshot TrainingSystem::StartRemote(contracts::ProviderStartIntent) {
 // CLEANUP-IGNORE: Idle snapshot admission precedes opposite remote start and stop operations with different state requirements.
 const auto current = impl_->snapshot();
 if (current.activity != TrainingActivity::Idle) throw contracts::BusyError("training operation is active");
 if (current.remote.phase == contracts::RemoteSessionPhase::Running) throw contracts::InvalidIntentError("remote training is already running");
 if (current.remote.reconciliation_pending) throw contracts::InvalidIntentError("remote training requires reconciliation");
 if (current.remote.phase == contracts::RemoteSessionPhase::Stopped) {
  if (current.remote.instance_id <= 0) throw contracts::InvalidIntentError("remote training session is unavailable");
  return impl_->Mutate({.mutation = contracts::ProviderMutation::Start, .instance = current.remote.instance_id, .launch_token = {}}, false);
 }
 if (!current.offers.selected) throw contracts::InvalidIntentError("no provider offer is selected");
 const auto preferences = impl_->settings_.provider_preferences();
 if (!preferences.valid()) throw contracts::UnavailableError("provider preferences are unavailable");
 return impl_->Mutate({.mutation = contracts::ProviderMutation::Create,
                       .offer = *current.offers.selected,
                       .preferences = preferences,
                       .launch_token = "mmltk-vast-" + std::to_string(current.offers.revision) + "-" + std::to_string(current.offers.selected->offer_id)},
  false);
}
TrainingSnapshot TrainingSystem::StopRemote(contracts::ProviderStopIntent) {
 // CLEANUP-IGNORE: Idle snapshot admission precedes opposite remote start and stop operations with different state requirements.
 const auto snapshot = impl_->snapshot();
 if (snapshot.activity != TrainingActivity::Idle) throw contracts::BusyError("training operation is active");
 const auto& current = snapshot.remote;
 if (current.instance_id <= 0) throw contracts::InvalidIntentError("remote training session is unavailable");
 if (current.reconciliation_pending) throw contracts::InvalidIntentError("remote training requires reconciliation");
 if (current.phase != contracts::RemoteSessionPhase::Running) throw contracts::InvalidIntentError("remote training is not running");
 return impl_->Mutate({.mutation = contracts::ProviderMutation::Stop, .instance = current.instance_id, .launch_token = {}}, false);
}
TrainingSnapshot TrainingSystem::RetryReconciliation() {
 if (impl_->run_.active()) throw contracts::BusyError("training operation is active");
 std::optional<Impl::Pending> pending;
 {
  std::scoped_lock lock(impl_->mutex_);
  pending = impl_->pending_;
 }
 if (!pending) throw contracts::InvalidIntentError("no provider reconciliation is pending");
 return impl_->Mutate(std::move(*pending), true);
}
TrainingSnapshot TrainingSystem::snapshot() const { return impl_->snapshot(); }
}  // namespace mmltk::controller
