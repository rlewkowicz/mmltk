#include "common/types/generation.h"
#include "training_system.h"
#include <algorithm>
#include "common/types/utf8.h"
#include "frameworks/reflection/record_projection.h"
#include <condition_variable>
#include <exception>
#include <future>
#include <format>
#include <thread>
#include <ranges>
#include <stdexcept>
#include <utility>
#include "common/concurrency/event_cancellation.h"
#include "controller/services/training/train_process_client.h"
#include "controller/services/training/train_run_store.h"
#include "backend/models/rfdetr/training/checkpoint.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/class_layout.h"
#include "controller/subsystems/system/compute_intent_materializer.h"
#include "controller/subsystems/system/compute_runtime.h"
import mmltk.common.logging.mmltk_logging;

namespace mmltk::controller {
namespace {
/// Borrows a valid UTF-8 prefix limited to 1024 diagnostic bytes.
[[nodiscard]] std::string_view training_diagnostic_text(const std::string_view text) noexcept {
  std::size_t size = 0;
  while (size < text.size()) {
    const auto length = mmltk::common::types::utf8_prefix_length(text.substr(size));
    if (length == 0 || size + length > 1024U)
      break;
    size += length;
  }
  return text.substr(0, size);
}

/// Recognizes completed training with both selected and deployment sources available.
[[nodiscard]] bool completed_selection(const auto& observation) noexcept {
  return observation.sources.selected && observation.sources.deployment && observation.metrics &&
         observation.metrics->progress.phase == backend::models::rfdetr::TrainingPhase::Completed;
}

/// Couples a validated provider client to operation-scoped cancellation.
struct ProviderAccess final {
  /// Issues requests through the admitted remote provider.
  services::VastClient client;
  /// Bridges the worker stop token to the provider's interruption event.
  common::concurrency::ScopedEventCancellation<services::VastCancellationSource> cancellation;

  /// Rejects unavailable provider access and arms cancellation for this operation.
  ProviderAccess(const services::VastProviderClient& provider, std::stop_token stop)
      : client(provider.valid()
                   ? provider
                   : throw contracts::UnavailableError("provider access is unavailable")),
        cancellation(stop) {}
};

/// Preserves the observed instance or fallback identifier unless reconciliation proves no effect.
[[nodiscard]] contracts::ProviderEffectResult reconcile_result(
    const services::VastReconciliation& result, int fallback) {
  const int instance = result.instance ? result.instance->instance_id : fallback;
  return {
    .disposition = result.disposition,
    .instance_id = result.disposition == contracts::ProviderReconciliationDisposition::NotApplied
                       ? 0
                       : instance};
}

/// Distinguishes failures before any attempt from uncertain remote effects after submission.
[[nodiscard]] contracts::ProviderEffectResult provider_failure(std::exception_ptr failure,
                                                               bool attempted,
                                                               std::string_view fallback) {
  const auto effect =
      attempted ? contracts::provider_effect_inconclusive : contracts::provider_effect_not_applied;
  try {
    std::rethrow_exception(failure);
  } catch (const services::VastBridgeError& error) {
    return effect(error.what(), error.kind() == services::VastBridgeFailureKind::Cancelled);
  } catch (const std::exception& error) {
    return effect(error.what(), false);
  } catch (...) {
    return effect(fallback, false);
  }
}
}  // namespace

mmltk::backend::models::rfdetr::TrainingCheckpointAdmission TrainingRuntime::InspectCheckpoint(
    const std::filesystem::path& path, std::stop_token stop) {
  return mmltk::backend::models::rfdetr::inspect_training_checkpoint(path, stop);
}

void TrainingRuntime::ReportFailure(const std::string_view detail,
                                    const std::optional<int> status) const noexcept {
  if (report_failures_)
    mmltk::common::logging::report_fatal("local training", detail, status);
}

NativeTrainingRuntime::NativeTrainingRuntime(NativeTrainingConfiguration configuration)
    : config_(std::move(configuration)) {
}

contracts::ComputeTerminal NativeTrainingRuntime::Train(
    mmltk::backend::models::rfdetr::TrainRequest request, const std::stop_token stop,
    const std::function<void(const services::TrainProcessProgress&)>& progress,
    std::uint64_t generation) {
  const auto emit_terminal = [&](const services::TrainProcessExit* terminal,
                                 const std::string_view failure) {
    std::string diagnostic_message;
    config_.diagnostics.Emit([&] {
      diagnostic_message = "batch_size=" + std::to_string(request.batch_size) +
                           " lanes=" + std::to_string(request.lanes);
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
        .message = training_diagnostic_text(diagnostic_message)};
    });
  };
  try {
    if (config_.training_executable.empty())
      throw contracts::UnavailableError("local training executable is unavailable");
    auto process = services::TrainProcessClient::launch(
        request, config_.training_executable, {},
        {.diagnostics = config_.diagnostics, .source_memory = config_.source_memory});
    if (config_.diagnostics.valid()) {
      const auto ranks = mmltk::backend::models::rfdetr::training_devices(request);
      for (std::size_t rank = 0; rank < ranks.size(); ++rank)
        config_.diagnostics.EmitGpuExecution(contracts::DiagnosticOwner::Training, "train",
                                             generation, ranks[rank], rank, ranks.size());
    }
    mmltk::common::concurrency::ScopedEventCancellation<services::TrainProcessStopSource>
        cancellation{stop};
    const auto result = process.Run(cancellation.ConsumeToken(),
                                    services::TrainProcessProgressObserver::Borrow(progress));
    const auto& final = result.terminal.final_progress;
    const bool trained = final && completed_selection(*final);
    const auto outcome =
        (trained && result.terminal.outcome == services::TrainProcessExitOutcome::Cancelled) ||
                result.terminal.outcome == services::TrainProcessExitOutcome::Succeeded
            ? contracts::ComputeOperationOutcome::Succeeded
        : result.terminal.outcome == services::TrainProcessExitOutcome::Cancelled
            ? contracts::ComputeOperationOutcome::Cancelled
            : contracts::ComputeOperationOutcome::Failed;
    auto terminal = contracts::make_compute_terminal(
        outcome, 0,
        result.terminal.final_progress ? result.terminal.final_progress->progress.completed : 0, {},
        outcome == contracts::ComputeOperationOutcome::Failed
            ? std::string_view{result.terminal.error}
            : std::string_view{});
    emit_terminal(&result.terminal, result.terminal.error);
    if (outcome == contracts::ComputeOperationOutcome::Failed)
      ReportFailure(result.terminal.error, result.terminal.exit_code);
    return terminal;
  } catch (const std::exception& error) {
    emit_terminal(nullptr, error.what());
    ReportFailure(error.what());
    throw;
  }
}

contracts::ProviderQueryResult NativeTrainingRuntime::Query(
    const contracts::ProviderPreferences& preferences, const std::stop_token stop) {
  const ProviderAccess access(config_.provider, stop);
  const auto offers = access.client.query(preferences, access.cancellation.token());
  return services::materialize_provider_query_result(offers);
}

contracts::ProviderEffectResult NativeTrainingRuntime::Mutate(
    const contracts::ProviderMutation mutation, const contracts::ProviderPreferences& preferences,
    const contracts::ProviderOfferIdentity offer, const int instance,
    const std::string_view launch_token, const std::stop_token stop) {
  const ProviderAccess access(config_.provider, stop);
  services::VastEffectAttempt attempt;
  try {
    if (mutation == contracts::ProviderMutation::Create) {
      const auto created = access.client.create(offer.offer_id, preferences, launch_token, attempt,
                                                access.cancellation.token());
      if (!created.success || created.instance_id <= 0)
        return contracts::provider_effect_not_applied(
            "provider did not allocate the selected offer");
      return {.disposition = contracts::ProviderReconciliationDisposition::Applied,
              .instance_id = created.instance_id};
    }
    access.client.mutate(mutation, instance, attempt, access.cancellation.token());
    return reconcile_result(
        access.client.reconcile({.mutation = mutation, .instance_id = instance, .launch_token = {}},
                                access.cancellation.token()),
        instance);
  } catch (...) {
    return provider_failure(std::current_exception(), attempt.started(),
                            "provider mutation failed");
  }
}

contracts::ProviderEffectResult NativeTrainingRuntime::Reconcile(
    const services::VastReconciliationRequest& request, const std::stop_token stop) {
  const ProviderAccess access(config_.provider, stop);
  try {
    return reconcile_result(access.client.reconcile(request, access.cancellation.token()),
                            request.instance_id);
  } catch (...) {
    return provider_failure(std::current_exception(), true, "provider reconciliation failed");
  }
}

/// Coordinates local training, independent checkpoint inspection and serialized provider activity.
class TrainingSystem::Impl final {
private:
  friend class TrainingSystem;

public:
  /// Freezes provider inputs for an admitted mutation or reconciliation.
  struct Pending final {
    /// Identifies the intended operation and launch token or existing instance.
    services::VastReconciliationRequest request;
    /// Captures the selected offer when creating a new instance.
    contracts::ProviderOfferIdentity offer{};
    /// Retains provider preferences used for the admitted request.
    contracts::ProviderPreferences preferences{};
  };

  /// Validates runtime creation policy and waits for successful inspection worker placement.
  Impl(SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model,
       std::optional<mmltk::common::system::ExecutionPolicyRequest> policy, RuntimeFactory factory,
       SystemEventSink<event_type> events, services::RuntimeDiagnosticTarget diagnostics)
      : settings_(settings),
        dataset_(dataset),
        model_(model),
        factory_(std::move(factory)),
        events_(std::move(events)),
        diagnostics_(std::move(diagnostics)) {
    if (!factory_)
      throw contracts::UnavailableError("training runtime factory is unavailable");
    std::promise<void> initialized;
    auto ready = initialized.get_future();
    inspection_worker_ = std::jthread(
        [this, policy = std::move(policy), initialized = std::move(initialized)]() mutable {
          std::optional<mmltk::common::system::ScopedExecutionPolicy> placement;
          try {
            if (policy)
              placement.emplace(*policy);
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

  /// Cancels and joins the inspection worker before its inputs disappear.
  ~Impl() { StopInspection(); }

  /// Discards both inspected and resume-prepared checkpoint evidence under lock.
  void InvalidateInspectionLocked() noexcept {
    inspection_admission_.reset();
    prepared_admission_.reset();
  }

  /// Rejects an admission superseded during checkpoint verification.
  void RequireInspectionLocked(
      const std::shared_ptr<const backend::models::rfdetr::TrainingCheckpointAdmission>& admission)
      const {
    if (admission != inspection_admission_)
      throw contracts::InvalidIntentError("checkpoint inspection selection changed");
  }

  /// Cancels current and queued inspections and joins the archive worker.
  void StopInspection() noexcept {
    std::stop_source stop{std::nostopstate};
    {
      std::scoped_lock lock(mutex_);
      inspection_shutdown_ = true;
      inspection_pending_.reset();
      InvalidateInspectionLocked();
      stop = inspection_stop_;
    }
    stop.request_stop();
    inspection_ready_.notify_one();
    if (inspection_worker_.joinable())
      inspection_worker_.join();
  }

  /// Replaces pending inspection with a new generation, treating an empty path as cancellation.
  mmltk::backend::models::rfdetr::TrainingCheckpointInspection Inspect(std::filesystem::path path) {
    /// Names the initial running or cancelled inspection state.
    using Status = mmltk::backend::models::rfdetr::TrainingInspectionStatus;
    std::stop_source previous{std::nostopstate};
    mmltk::backend::models::rfdetr::TrainingCheckpointInspection result;
    {
      std::scoped_lock lock(mutex_);
      if (inspection_shutdown_)
        throw contracts::UnavailableError("checkpoint inspection is shutting down");
      const auto generation = common::types::next_generation(state_.inspection.generation);
      if (!generation)
        throw contracts::FailedError("checkpoint inspection generation exhausted");
      previous = inspection_stop_;
      inspection_stop_ = path.empty() ? std::stop_source{std::nostopstate} : std::stop_source{};
      state_.inspection = {.generation = *generation,
                           .path = std::move(path),
                           .status = Status::Running,
                           .checkpoint = {},
                           .error = {}};
      InvalidateInspectionLocked();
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

  /// Processes the latest requested checkpoint and publishes only still-current results.
  void InspectLoop() noexcept {
    /// Distinguishes completed, cancelled and failed checkpoint inspection outcomes.
    using Status = mmltk::backend::models::rfdetr::TrainingInspectionStatus;
    std::unique_ptr<TrainingRuntime> inspector;
    for (;;) {
      mmltk::backend::models::rfdetr::TrainingCheckpointInspection current;
      std::stop_token stop;
      {
        std::unique_lock lock(mutex_);
        inspection_ready_.wait(
            lock, [&] { return inspection_shutdown_ || inspection_pending_.has_value(); });
        if (inspection_shutdown_)
          return;
        current = std::move(*inspection_pending_);
        inspection_pending_.reset();
        stop = inspection_stop_.get_token();
      }
      std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> admission;
      try {
        if (!inspector)
          inspector = factory_();
        if (!inspector)
          throw std::runtime_error("checkpoint inspection runtime unavailable");
        admission =
            std::make_shared<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission>(
                inspector->InspectCheckpoint(current.path, stop));
        admission->RequireUnchanged(stop);
        current.checkpoint = mmltk::frameworks::reflection::project_record<
            mmltk::backend::models::rfdetr::TrainingCheckpointCapability>(admission->checkpoint());
        current.status = Status::Ready;
      } catch (const std::exception& error) {
        current.status = Status::Failed;
        current.error = std::string_view{error.what()}.substr(0, 1024);
      } catch (...) {
        current.status = Status::Failed;
        current.error = "checkpoint inspection failed";
      }
      if (stop.stop_requested())
        current.status = Status::Cancelled;
      if (current.status != Status::Ready) {
        current.checkpoint.reset();
        admission.reset();
      }
      {
        std::scoped_lock lock(mutex_);
        if (inspection_shutdown_ || state_.inspection.generation != current.generation)
          continue;
        state_.inspection = current;
        inspection_admission_ = std::move(admission);
        AdvanceObservation();
      }
      direct::PublishLazyNoexcept(
          events_, [&] { return event_type{TrainingInspectionChanged{std::move(current)}}; });
    }
  }

  /// Revalidates unchanged checkpoint files and returns their admission and original selection
  /// path.
  auto PreparedCheckpoint(const std::filesystem::path& path) const {
    std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> admission;
    {
      std::scoped_lock lock(mutex_);
      const auto& inspection = state_.inspection;
      if (inspection.status != mmltk::backend::models::rfdetr::TrainingInspectionStatus::Ready ||
          !inspection_admission_ ||
          (path != inspection.path && path != inspection_admission_->checkpoint().path))
        throw contracts::InvalidIntentError(
            "inspect the selected checkpoint before preparing resume");
      admission = inspection_admission_;
    }
    admission->RequireUnchanged();
    {
      std::scoped_lock lock(mutex_);
      RequireInspectionLocked(admission);
      return std::pair{std::move(admission), state_.inspection.path};
    }
  }

  /// Creates the shared operation runtime on demand with controller-owned failure reporting.
  TrainingRuntime& runtime() {
    if (!runtime_) {
      runtime_ = factory_();
      if (runtime_)
        runtime_->report_failures_ = false;
    }
    if (!runtime_)
      throw std::runtime_error("training runtime is unavailable");
    return *runtime_;
  }

  /// Copies training and provider state under one lock.
  [[nodiscard]] TrainingSnapshot snapshot() const {
    std::scoped_lock lock(mutex_);
    return state_;
  }

  /// Opens recorded sessions and supplies paged training history.
  services::TrainRunStore run_store_;
  /// Serializes run opening and history reads independently of active operation status.
  std::mutex run_store_mutex_;

  /// Locks the captured training configuration through settlement and consumes any resume
  /// preparation. Resume uses inspected session evidence in place of model selection.
  [[nodiscard]] TrainingSnapshot Start(
      std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission> admission =
          {}) {
    const auto resume = admission ? admission->checkpoint().path : std::filesystem::path{};
    auto facts = settings_.capture_workflow();
    if (resume.empty())
      facts.settings.workflows.train.request.resume_path.clear();
    else if (facts.settings.workflows.train.request.resume_path != resume)
      throw contracts::InvalidIntentError(
          "Resume settings no longer match the selected checkpoint");
    contracts::ModelSelection selection;
    if (admission) {
      // Session inspection already admitted every model; its manifest is not a weights archive.
      auto input = subsystems::system::ComputeIntentMaterializer::ModelInputFor(
          facts.settings, contracts::FeatureId::Train);
      if (!input)
        throw contracts::InvalidIntentError(input.error().detail);
      if (input->key.from_scratch)
        throw contracts::InvalidIntentError("Resume requires the restored session selection");
      selection = {.key = std::move(input->key),
                   .inspection_device = input->inspection_device,
                   .artifact = resume.string(),
                   .encoder_pretraining = admission->checkpoint().encoder_pretraining};
      if (admission->checkpoint().class_layout)
        selection.class_layout = mmltk::backend::models::rfdetr::ResolvedClassLayout(
                                     *admission->checkpoint().class_layout)
                                     .summary();
    } else {
      selection = model_.selection();
    }
    run_.Start({
      .prepare =
          [this, admission, revision = facts.revision] {
            settings_.LockTrainingConfiguration(revision);
            try {
              std::scoped_lock lock(mutex_);
              if (admission &&
                  (admission != inspection_admission_ || admission != prepared_admission_))
                throw contracts::InvalidIntentError(
                    "prepare the selected checkpoint before Resume");
              prepared_admission_.reset();
              const auto next = contracts::next_compute_operation(
                  state_.local, "training operation generation exhausted");
              contracts::begin_compute(state_.local, next, "Inspecting selected training inputs");
              state_.activity = TrainingActivity::Local;
              state_.metrics.reset();
              state_.sources = {};
              state_.persistence = {};
              AdvanceObservation();
            } catch (...) {
              settings_.UnlockTrainingConfiguration();
              throw;
            }
          },
      .work = [this, settings = std::move(facts.settings), revision = facts.revision,
               selection = std::move(selection), admission = std::move(admission)](
                  const std::stop_token stop) mutable -> direct::LocalRun::Notification {
        contracts::ComputeTerminal terminal;
        bool failed = false;
        direct::ProgressValidation validation;
        try {
          const auto& selected = settings.workflows.train.request;
          const auto generation = [this] {
            std::scoped_lock lock(mutex_);
            return state_.local.generation_frontier;
          }();
          std::string diagnostic_message;
          diagnostics_.Emit([&] {
            diagnostic_message = std::format(
                "requested_preset={} requested_resolution={} prepared_preset={} "
                "prepared_resolution={} validation={} test={}",
                selected.preset_name, selected.resolution, selection.key.preset,
                selection.key.resolution, selected.val_compiled_path.native(),
                selected.test_compiled_path.native());
            return services::RuntimeDiagnosticFact{
              .owner = contracts::DiagnosticOwner::Training,
              .event = "training.inputs",
              .participant = "train",
              .sequence = generation,
              .value = revision,
              .detail = selection.key.resolution,
              .context = {.document_resource = selected.train_compiled_path.native()},
              .message = training_diagnostic_text(diagnostic_message)};
          });
          contracts::ArtifactInspection inspection;
          if (!stop.stop_requested()) {
            inspection = dataset_.Inspect({selected.train_compiled_path, selected.val_compiled_path,
                                           selected.test_compiled_path},
                                          selection.key.preset, selection.key.resolution, stop);
          }
          if (stop.stop_requested()) {
            terminal =
                contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
          } else {
            auto request = subsystems::system::ComputeIntentMaterializer::LocalTrain(
                settings, inspection, selection);
            if (!request)
              throw contracts::InvalidIntentError(request.error().detail);
            std::optional<mmltk::backend::models::rfdetr::TrainingCheckpoint> continuation;
            if (!request->resume_path.empty()) {
              if (!admission || admission->checkpoint().path != request->resume_path)
                throw contracts::InvalidIntentError(
                    "Resume does not match its admitted checkpoint");
              admission->RequireUnchanged(stop);
              continuation = admission->checkpoint();
              if (!continuation->resumable)
                throw contracts::InvalidIntentError("selected artifact is not resumable");
            }
            if (stop.stop_requested())
              throw mmltk::backend::models::rfdetr::ArtifactPublicationCancelled{};
            request->output_dir = services::TrainRunStore::ResolveOutput(
                request->output_dir, continuation, settings.workflows.train.output.automatic,
                settings.workflows.train.learning_profile);
            {
              std::scoped_lock lock(mutex_);
              state_.local.output.directory = request->output_dir.string();
              AdvanceObservation();
            }
            direct::PublishLazyNoexcept(events_,
                                        [&] { return event_type{TrainingChanged{snapshot()}}; });
            if (admission)
              admission->RequireUnchanged(stop);
            terminal = runtime().Train(
                std::move(*request), stop,
                [this, revision, &validation](const services::TrainProcessProgress& update) {
                  const auto& progress = update.progress;
                  if (!validation.Accept(progress))
                    return;
                  TrainingProgress observation;
                  {
                    std::scoped_lock lock(mutex_);
                    if (update.metrics || update.failure.empty()) {
                      if (!contracts::advance_compute(state_.local, progress))
                        return;
                      state_.sources = update.sources;
                      state_.persistence = update.persistence;
                    } else {
                      const auto& previous = state_.local.progress;
                      if (!contracts::advance_compute(
                              state_.local, {progress.sequence, previous.completed, previous.total,
                                             progress.status}))
                        return;
                    }
                    if (update.metrics)
                      state_.metrics = update.metrics;
                    if (state_.sources.execution) {
                      auto& execution = *state_.sources.execution;
                      stamp_execution(execution.training, revision,
                                      state_.local.generation_frontier);
                      stamp_execution(execution.validation, revision,
                                      state_.local.generation_frontier);
                    }
                    if (!update.failure.empty())
                      state_.local.terminal = contracts::make_compute_terminal(
                          contracts::ComputeOperationOutcome::Failed,
                          state_.local.generation_frontier, state_.local.progress.completed, {},
                          update.failure);
                    AdvanceObservation();
                    observation = frameworks::reflection::project_record<TrainingProgress>(state_);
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
                        .message = progress.status};
                    });
                  direct::PublishLazyNoexcept(events_,
                                              [&] { return event_type{std::move(observation)}; });
                },
                generation);
          }
          if (validation.invalid() || !terminal.valid_worker_terminal())
            throw std::runtime_error("local training runtime returned an invalid result");
          failed = terminal.outcome == contracts::ComputeOperationOutcome::Failed;
        } catch (const mmltk::backend::models::rfdetr::ArtifactPublicationCancelled&) {
          terminal =
              contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
        } catch (...) {
          failed = true;
          terminal = contracts::compute_failure_terminal(std::current_exception(),
                                                         "local training failed");
        }
        if (stop.stop_requested() && !failed) {
          std::scoped_lock lock(mutex_);
          if (!completed_selection(state_))
            terminal =
                contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
        }
        return SettleLocal(std::move(terminal));
      },
      .failure = [this](std::exception_ptr failure) { return FailLocal(failure); },
    });
    return snapshot();
  }

  /// Starts a cancellable lookup with current provider preferences, returning the admitted state
  /// even when the service replies immediately.
  [[nodiscard]] TrainingSnapshot Query() {
    const auto preferences = settings_.provider_preferences();
    if (!preferences.valid())
      throw contracts::UnavailableError("provider preferences are unavailable");
    // Start joins the previous observer before prepare. Keep the admission
    // locked from prepare through the return copy, even for an immediate reply.
    std::unique_lock admission(mutex_, std::defer_lock);
    run_.Start({
      .prepare =
          [this, &admission] {
            admission.lock();
            BeginProviderLocked(TrainingActivity::ProviderQuery, state_.offers.revision,
                                "provider query revision exhausted");
            state_.offers.outcome = contracts::ProviderQueryOutcome::Idle;
            state_.offers.cancellation_requested = false;
            state_.offers.detail.clear();
            AdvanceObservation();
          },
      .work = [this, preferences](const std::stop_token stop) -> direct::LocalRun::Notification {
        contracts::ProviderQueryResult result;
        try {
          result = runtime().Query(preferences, stop);
        } catch (const std::exception& error) {
          result = {.outcome = contracts::ProviderQueryOutcome::Failed,
                    .detail = contracts::bounded_provider_detail(error.what())};
        } catch (...) {
          result = {.outcome = contracts::ProviderQueryOutcome::Failed,
                    .detail = "provider query failed"};
        }
        return SettleQuery(std::move(result), stop);
      },
      .failure =
          [this](std::exception_ptr) {
            return SettleQuery({.outcome = contracts::ProviderQueryOutcome::Failed,
                                .detail = "provider query worker failed"},
                               {});
          },
    });
    return state_;
  }

  /// Executes an admitted provider action or checks a previously uncertain effect.
  [[nodiscard]] TrainingSnapshot Mutate(Pending pending, const bool reconcile) {
    auto failure_request = pending.request;
    run_.Start({
      .prepare =
          [this] {
            std::scoped_lock lock(mutex_);
            BeginProviderLocked(TrainingActivity::Remote, state_.remote.revision,
                                "remote operation revision exhausted");
            state_.remote.outcome = contracts::RemoteOperationOutcome::Idle;
            state_.remote.detail.clear();
            AdvanceObservation();
          },
      .work = [this, pending = std::move(pending),
               reconcile](const std::stop_token stop) mutable -> direct::LocalRun::Notification {
        contracts::ProviderEffectResult result;
        bool worker_failed = false;
        try {
          const auto& request = pending.request;
          result = reconcile
                       ? runtime().Reconcile(request, stop)
                       : runtime().Mutate(request.mutation, pending.preferences, pending.offer,
                                          request.instance_id, request.launch_token, stop);
          if (!result.valid())
            throw std::runtime_error("provider runtime returned an invalid effect");
        } catch (const std::exception& error) {
          worker_failed = true;
          result = contracts::provider_effect_not_applied(error.what());
        } catch (...) {
          worker_failed = true;
          result = contracts::provider_effect_not_applied("provider operation failed");
        }
        if (worker_failed)
          runtime_.reset();
        return SettleRemote(std::move(pending.request), std::move(result), reconcile);
      },
      .failure =
          [this, request = std::move(failure_request), reconcile](std::exception_ptr) mutable {
            runtime_.reset();
            return SettleRemote(
                std::move(request),
                contracts::provider_effect_inconclusive("provider operation worker failed"),
                reconcile);
          },
    });
    return snapshot();
  }

  /// Unlocks settings after progress ends, records persistence failures and invalidates checkpoint
  /// evidence on publication, including in-place resume.
  [[nodiscard]] direct::LocalRun::Notification SettleLocal(contracts::ComputeTerminal terminal) {
    const bool failed = terminal.outcome == contracts::ComputeOperationOutcome::Failed;
    if (failed)
      runtime_.reset();
    // The run owns output and metrics until settlement. All progress callbacks
    // have retired, so no filesystem or settings work needs the observation lock.
    std::filesystem::path published;
    std::string persistence_error;
    try {
      if (state_.metrics)
        published = backend::models::rfdetr::published_training_session(
            state_.local.output.directory, *state_.metrics);
    } catch (const std::exception& error) {
      persistence_error = error.what();
    }
    try {
      settings_.UnlockTrainingConfiguration(published);
    } catch (const std::exception& error) {
      persistence_error = error.what();
    }
    if (!persistence_error.empty())
      mmltk::common::logging::report_fatal("training settings", persistence_error);
    {
      std::scoped_lock lock(mutex_);
      if (!published.empty() && inspection_admission_) {
        // An in-place Resume replaces session.json even though its path is stable.
        InvalidateInspectionLocked();
        AdvanceRevision(state_.inspection.generation, "checkpoint inspection generation exhausted");
        state_.inspection = {
          .generation = state_.inspection.generation, .path = {}, .checkpoint = {}, .error = {}};
      }
      if (!persistence_error.empty()) {
        state_.persistence.degraded = true;
        if (!state_.persistence.error.empty())
          state_.persistence.error += " ";
        state_.persistence.error +=
            "Could not remember the latest training session: " + persistence_error;
        state_.persistence.error.resize(training_diagnostic_text(state_.persistence.error).size());
      }
      contracts::complete_compute(state_.local, std::move(terminal));
      state_.activity = TrainingActivity::Idle;
      AdvanceObservation();
    }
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
        .message = training_diagnostic_text(settled.local.terminal.detail)};
    });
    if (failed)
      mmltk::common::logging::report_fatal("local training", settled.local.terminal.detail);
    return direct::DeferredEvent(events_, event_type{TrainingChanged{std::move(settled)}});
  }

  /// Converts an unexpected worker exception into ordinary local failure settlement.
  [[nodiscard]] direct::LocalRun::Notification FailLocal(std::exception_ptr failure) {
    return SettleLocal(
        contracts::compute_failure_terminal(failure, "local training worker failed"));
  }

  /// Claims provider activity and reserves one later revision for settlement.
  void BeginProviderLocked(TrainingActivity activity, std::uint64_t& revision,
                           const char* exhausted) {
    AdvanceRevision(revision, exhausted, 1U);
    state_.activity = activity;
  }

  /// Returns provider activity to idle and advances the public observation.
  void ReleaseProviderLocked() {
    state_.activity = TrainingActivity::Idle;
    AdvanceObservation();
  }

  /// Normalizes provider results and clears stale selection, honoring cancellation before
  /// publication.
  [[nodiscard]] direct::LocalRun::Notification SettleQuery(contracts::ProviderQueryResult result,
                                                           std::stop_token stop) {
    /// Names query outcomes used to classify failed services and cancelled results.
    using Outcome = contracts::ProviderQueryOutcome;
    result = contracts::normalize_provider_query_result(std::move(result));
    if (result.outcome == Outcome::Failed || result.outcome == Outcome::Rejected)
      runtime_.reset();
    {
      std::scoped_lock lock(mutex_);
      auto& offers = state_.offers;
      AdvanceRevision(offers.revision, "provider query revision exhausted");
      if (stop.stop_requested())
        result = {.outcome = Outcome::Cancelled, .detail = "provider query cancelled"};
      offers.outcome = result.outcome;
      offers.cancellation_requested = false;
      offers.detail = std::move(result.detail);
      // Normalization admits offers only for a successful response.
      offers.offers = std::move(result.offers);
      offers.selected.reset();
      ReleaseProviderLocked();
    }
    return direct::DeferredEvent(events_, TrainingChanged{snapshot()});
  }

  /// Updates the remote instance and retains the exact operation when its effect remains uncertain.
  [[nodiscard]] direct::LocalRun::Notification SettleRemote(
      services::VastReconciliationRequest operation, contracts::ProviderEffectResult result,
      bool reconcile) {
    /// Distinguishes applied, unapplied and unresolved provider effects.
    using Disposition = contracts::ProviderReconciliationDisposition;
    /// Identifies the action whose expected remote state is being resolved.
    using Mutation = contracts::ProviderMutation;
    /// Describes the user-visible result of the remote operation.
    using Outcome = contracts::RemoteOperationOutcome;
    /// Names the resulting running, stopped, absent or unknown instance state.
    using Phase = contracts::RemoteSessionPhase;
    const bool create = operation.mutation == Mutation::Create;
    if (result.disposition == Disposition::Applied && create && result.instance_id <= 0)
      result = contracts::provider_effect_inconclusive(
          "provider create applied without an instance identity");
    {
      std::scoped_lock lock(mutex_);
      auto& remote = state_.remote;
      if (result.disposition == Disposition::Inconclusive) {
        pending_ = std::move(operation);
        remote.phase = Phase::Unknown;
        remote.outcome = Outcome::Inconclusive;
        remote.detail = result.detail.empty()
                            ? (reconcile ? "provider reconciliation is inconclusive"
                                         : "provider mutation reconciliation is inconclusive")
                            : std::move(result.detail);
      } else {
        pending_.reset();
        const bool applied = result.disposition == Disposition::Applied;
        const auto requested = contracts::requested_provider_phase(operation.mutation);
        if (applied) {
          remote.instance_id = create ? result.instance_id : operation.instance_id;
          remote.phase = requested;
          remote.outcome = Outcome::Applied;
          remote.detail.clear();
        } else {
          remote.outcome = result.cancelled ? Outcome::Cancelled : Outcome::Failed;
          remote.detail = result.detail.empty() ? "provider mutation was not applied"
                                                : std::move(result.detail);
          remote.phase = create ? Phase::Absent
                                : (requested == Phase::Running ? Phase::Stopped : Phase::Running);
          if (create)
            remote.instance_id = 0;
        }
      }
      remote.reconciliation_pending = pending_.has_value();
      AdvanceRevision(remote.revision, "remote operation revision exhausted");
      ReleaseProviderLocked();
    }
    return direct::DeferredEvent(events_, TrainingChanged{snapshot()});
  }

  /// Validates session phase, selected offer and pending reconciliation before preparing a remote
  /// action.
  [[nodiscard]] Pending RemoteAdmission(contracts::ProviderMutation mutation) const {
    /// Selects instance creation, restart or stop according to current ownership.
    using Mutation = contracts::ProviderMutation;
    /// Checks current instance lifecycle before accepting a provider request.
    using Phase = contracts::RemoteSessionPhase;
    std::scoped_lock lock(mutex_);
    if (state_.activity != TrainingActivity::Idle)
      throw contracts::BusyError("training operation is active");
    const auto& remote = state_.remote;
    const bool stop = mutation == Mutation::Stop;
    if (!stop && remote.phase == Phase::Running)
      throw contracts::InvalidIntentError("remote training is already running");
    const auto require_instance = [&] {
      if (remote.instance_id <= 0)
        throw contracts::InvalidIntentError("remote training session is unavailable");
    };
    if (stop)
      require_instance();
    if (remote.reconciliation_pending)
      throw contracts::InvalidIntentError("remote training requires reconciliation");
    if (stop && remote.phase != Phase::Running)
      throw contracts::InvalidIntentError("remote training is not running");
    if (stop || remote.phase == Phase::Stopped) {
      if (!stop)
        require_instance();
      return {
        .request = {.mutation = mutation, .instance_id = remote.instance_id, .launch_token = {}}};
    }
    const auto& offers = state_.offers;
    if (!offers.selected)
      throw contracts::InvalidIntentError("no provider offer is selected");
    return {.request = {.mutation = Mutation::Create,
                        .launch_token = "mmltk-vast-" + std::to_string(offers.revision) + "-" +
                                        std::to_string(offers.selected->offer_id)},
            .offer = *offers.selected};
  }

  /// Advances a generation with requested headroom or reports exhaustion.
  static void AdvanceRevision(std::uint64_t& revision, const char* detail,
                              std::uint64_t reserve_after = 0U) {
    const auto next = common::types::next_generation(revision, reserve_after);
    if (!next)
      throw contracts::FailedError(detail);
    revision = *next;
  }

  /// Orders externally visible training changes and rejects revision wraparound.
  void AdvanceObservation() {
    AdvanceRevision(state_.revision, "training observation revision exhausted");
  }

private:
  /// Provides current workflows and protects local configuration during a run.
  SettingsSystem& settings_;
  /// Supplies inspected training and validation artifact facts.
  DatasetSystem& dataset_;
  /// Provides the admitted model used to materialize local training.
  ModelSystem& model_;
  /// Creates independent inspection and operation runtime instances.
  RuntimeFactory factory_;
  /// Receives progress, settled operations and checkpoint inspection changes.
  SystemEventSink<event_type> events_;
  /// Records optional observations of local training execution and termination.
  services::RuntimeDiagnosticTarget diagnostics_;
  /// Serializes training admission, provider state and checkpoint publication.
  mutable std::mutex mutex_;
  /// Retains public operation, metrics, artifact sources, inspection and provider state.
  TrainingSnapshot state_{};
  /// Caches the active training or provider service across compatible operations.
  std::unique_ptr<TrainingRuntime> runtime_;
  /// Preserves an inconclusive provider action for read-only reconciliation.
  std::optional<services::VastReconciliationRequest> pending_;
  /// Wakes the archive worker for a new selection or shutdown.
  std::condition_variable inspection_ready_;
  /// Holds the newest inspection awaiting archive processing.
  std::optional<mmltk::backend::models::rfdetr::TrainingCheckpointInspection> inspection_pending_;
  /// Pins the verified checkpoint associated with the current inspection.
  std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission>
      inspection_admission_;
  /// Identifies the inspected checkpoint whose settings were restored for resume.
  std::shared_ptr<const mmltk::backend::models::rfdetr::TrainingCheckpointAdmission>
      prepared_admission_;
  /// Cancels superseded archive work independently of the training worker.
  std::stop_source inspection_stop_;
  /// Closes inspection admission and terminates the worker loop.
  bool inspection_shutdown_ = false;
  /// Owns asynchronous checkpoint reading under the selected CPU policy.
  std::jthread inspection_worker_;
  // CLEANUP-IGNORE: Training owns one LocalRun behind its sealed facade; compute systems have separate cores.
  /// Serializes local training and provider operations behind one cancellation boundary.
  direct::LocalRun run_;
};

TrainingSystem::TrainingSystem(SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model,
                               std::optional<mmltk::common::system::ExecutionPolicyRequest> policy,
                               RuntimeFactory factory, SystemEventSink<event_type> events,
                               services::RuntimeDiagnosticTarget diagnostics)
    : impl_(std::make_unique<Impl>(settings, dataset, model, std::move(policy), std::move(factory),
                                   std::move(events), std::move(diagnostics))) {
}

TrainingSystem::~TrainingSystem() = default;

mmltk::backend::models::rfdetr::TrainingOpenedRun TrainingSystem::OpenRun(
    mmltk::backend::models::rfdetr::TrainingDirectoryQuery query) {
  std::lock_guard store_lock(impl_->run_store_mutex_);
  return impl_->run_store_.Open(query.directory);
}

mmltk::backend::models::rfdetr::TrainingHistoryPage TrainingSystem::History(
    mmltk::backend::models::rfdetr::TrainingHistoryQuery query) {
  std::lock_guard lock(impl_->run_store_mutex_);
  return impl_->run_store_.Read(query);
}

mmltk::backend::models::rfdetr::TrainingCheckpointInspection TrainingSystem::InspectCheckpoint(
    mmltk::backend::models::rfdetr::TrainingCheckpointQuery query) {
  if (query.path.empty())
    throw contracts::InvalidIntentError("checkpoint path is empty");
  return impl_->Inspect(std::move(query.path));
}

mmltk::backend::models::rfdetr::TrainingCheckpointInspection
TrainingSystem::CancelCheckpointInspection() {
  return impl_->Inspect({});
}

mmltk::backend::models::rfdetr::TrainingCheckpointCapability TrainingSystem::PrepareResume(
    mmltk::backend::models::rfdetr::TrainingCheckpointQuery query) {
  if (snapshot().activity != TrainingActivity::Idle)
    throw contracts::BusyError("training is active");
  const auto [admission, selected_artifact] = impl_->PreparedCheckpoint(query.path);
  const auto& checkpoint = admission->checkpoint();
  if (!checkpoint.resumable || !checkpoint.configuration)
    throw contracts::InvalidIntentError("selected artifact is not a full resumable checkpoint");
  impl_->settings_.RestoreTrainingCheckpoint(*checkpoint.configuration, checkpoint.path,
                                             selected_artifact);
  {
    std::scoped_lock lock(impl_->mutex_);
    impl_->RequireInspectionLocked(admission);
    impl_->prepared_admission_ = admission;
  }
  auto restored = mmltk::frameworks::reflection::project_record<
      mmltk::backend::models::rfdetr::TrainingCheckpointCapability>(checkpoint);
  // Restoration selected the session itself, even when its source was a weights file.
  restored.transferable = false;
  return restored;
}

TrainingSnapshot TrainingSystem::Resume(
    mmltk::backend::models::rfdetr::TrainingCheckpointQuery query) {
  const auto admission = impl_->PreparedCheckpoint(query.path).first;
  const auto& checkpoint = admission->checkpoint();
  if (!checkpoint.resumable)
    throw contracts::InvalidIntentError("selected artifact is not resumable");
  return impl_->Start(admission);
}

TrainingSnapshot TrainingSystem::Start(contracts::WorkflowIntent<contracts::FeatureId::Train>) {
  return impl_->Start();
}

TrainingSnapshot TrainingSystem::Stop(
    contracts::WorkflowIntent<contracts::FeatureId::Train>) noexcept {
  return impl_->run_.Cancel(
      impl_->mutex_,
      [this](bool) {
        if (impl_->state_.activity != TrainingActivity::Local ||
            impl_->state_.local.terminal.outcome ==
                contracts::ComputeOperationOutcome::CancellationRequested)
          return false;
        contracts::cancel_compute(impl_->state_.local);
        impl_->AdvanceObservation();
        return true;
      },
      [this] { return impl_->state_; });
}

void TrainingSystem::Shutdown() noexcept {
  static_cast<void>(Stop({}));
  impl_->StopInspection();
  impl_->run_.StopAndJoin();
}

TrainingSnapshot TrainingSystem::Query(contracts::ProviderQueryIntent) {
  return impl_->Query();
}

TrainingSnapshot TrainingSystem::Select(const contracts::ProviderOfferIdentity identity) {
  if (impl_->run_.active())
    throw contracts::BusyError("training operation is active");
  std::scoped_lock lock(impl_->mutex_);
  if (impl_->state_.activity != TrainingActivity::Idle)
    throw contracts::BusyError("training operation is active");
  if (!identity.valid() ||
      std::ranges::find(impl_->state_.offers.offers, identity.offer_id,
                        &contracts::ProviderOffer::offer_id) == impl_->state_.offers.offers.end())
    throw contracts::InvalidIntentError("selected provider offer is stale or unknown");
  Impl::AdvanceRevision(impl_->state_.offers.revision, "provider selection revision exhausted");
  impl_->state_.offers.selected = identity;
  impl_->state_.offers.detail.clear();
  impl_->AdvanceObservation();
  return impl_->state_;
}

TrainingSnapshot TrainingSystem::Clear(contracts::ProviderClearIntent) {
  return impl_->run_.Cancel(
      impl_->mutex_,
      [this](bool active) {
        if (impl_->state_.activity == TrainingActivity::ProviderQuery) {
          if (impl_->state_.offers.cancellation_requested)
            throw contracts::BusyError("provider query cancellation is already requested");
          Impl::AdvanceRevision(impl_->state_.offers.revision, "provider clear revision exhausted");
          impl_->state_.offers.cancellation_requested = true;
          impl_->state_.offers.detail = "provider query cancellation requested";
          impl_->state_.offers.offers.clear();
          impl_->state_.offers.selected.reset();
          impl_->AdvanceObservation();
          return true;
        }
        if (impl_->state_.activity != TrainingActivity::Idle || active)
          throw contracts::BusyError("training operation is active");
        Impl::AdvanceRevision(impl_->state_.offers.revision, "provider clear revision exhausted");
        const auto revision = impl_->state_.offers.revision;
        impl_->state_.offers = {};
        impl_->state_.offers.revision = revision;
        impl_->AdvanceObservation();
        return false;
      },
      [this] { return impl_->state_; });
}

TrainingSnapshot TrainingSystem::StartRemote(contracts::ProviderStartIntent) {
  auto pending = impl_->RemoteAdmission(contracts::ProviderMutation::Start);
  if (pending.request.mutation == contracts::ProviderMutation::Create) {
    pending.preferences = impl_->settings_.provider_preferences();
    if (!pending.preferences.valid())
      throw contracts::UnavailableError("provider preferences are unavailable");
  }
  return impl_->Mutate(std::move(pending), false);
}

TrainingSnapshot TrainingSystem::StopRemote(contracts::ProviderStopIntent) {
  return impl_->Mutate(impl_->RemoteAdmission(contracts::ProviderMutation::Stop), false);
}

TrainingSnapshot TrainingSystem::RetryReconciliation() {
  if (impl_->run_.active())
    throw contracts::BusyError("training operation is active");
  std::optional<services::VastReconciliationRequest> pending;
  {
    std::scoped_lock lock(impl_->mutex_);
    pending = impl_->pending_;
  }
  if (!pending)
    throw contracts::InvalidIntentError("no provider reconciliation is pending");
  return impl_->Mutate({.request = std::move(*pending)}, true);
}

TrainingSnapshot TrainingSystem::snapshot() const {
  return impl_->snapshot();
}
}  // namespace mmltk::controller
