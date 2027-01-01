#include "validation_system.h"
#include "controller/services/training/run_output.h"
#include "validation_runtime.h"
#include "detail/validation_samples.h"
#include "detail/validation_sample_output.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "controller/presentation/runtime/workspace_input.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include <algorithm>
#include <exception>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <utility>
#include "controller/services/settings/settings_system.h"
#include "controller/subsystems/system/dataset_system.h"
#include "controller/subsystems/system/model_system.h"
#include "controller/subsystems/system/detail/cuda_runtime_resources.h"
#include "controller/subsystems/system/compute_intent_materializer.h"
#include "controller/runtime/local_run.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "common/system/execution_policy.h"
#include "frameworks/gpu/image/image_failure.h"

namespace mmltk::controller {
/// Specializes shared CUDA resource management for the validation session.
class CudaValidationRuntime::Impl final
    : public detail::CudaSessionRuntimeState<mmltk::backend::models::rfdetr::ValidationSession> {
public:
  /// Constructs device-bound validation resources from the supplied configuration.
  using CudaSessionRuntimeState::CudaSessionRuntimeState;
};

CudaValidationRuntime::CudaValidationRuntime(DirectComputeConfiguration c,
                                             services::RuntimeDiagnosticTarget diagnostics)
    : diagnostics_(std::move(diagnostics)), impl_(std::make_unique<Impl>(c)) {
}

CudaValidationRuntime::~CudaValidationRuntime() = default;

void CudaValidationRuntime::Close() {
  impl_->resources.Retire();
}

bool CudaValidationRuntime::HasUnsafeCustody() const noexcept {
  return impl_->resources.HasUnsafeCustody();
}

ValidationRuntimeResult CudaValidationRuntime::Run(
    mmltk::backend::models::rfdetr::ValidateRequest operation, std::stop_token stop,
    const ComputeProgressSink& progress,
    const mmltk::backend::models::rfdetr::ValidationDelivery& delivery, std::uint64_t generation) {
  ValidationRuntimeResult result;
  try {
    result.terminal = impl_->resources.Run(
        [this, generation, &result, &progress, &delivery, stop, operation = std::move(operation)](
            const mmltk::backend::ml::runtime::BorrowedCommandStream stream) mutable {
          if (operation.device_id != impl_->resources.device() ||
              operation.compile_cuda_device_id != operation.device_id)
            throw std::invalid_argument("validation device disagrees with admitted execution");
          diagnostics_.EmitGpuExecution(contracts::DiagnosticOwner::Validation, "validate",
                                        generation, impl_->resources.device());
          operation =
              mmltk::backend::models::rfdetr::finalize_validate_request(std::move(operation));
          std::uint64_t sequence = 0U;
          auto callbacks = delivery;
          callbacks.stop = stop;
          callbacks.progress = [&](std::size_t completed, std::size_t total) {
            if (progress)
              progress({++sequence, completed, total, "Validating"});
          };
          auto evaluated = impl_->session.Run(operation, stream, callbacks);
          if (evaluated.backends.size() > 1U)
            throw std::logic_error("GUI validation requires one selected backend");
          std::exception_ptr report_failure;
          if (!evaluated.cancelled && operation.write_report_json &&
              !operation.report_json_path.empty()) {
            try {
              mmltk::backend::models::rfdetr::write_validation_report(operation, evaluated);
              result.report = operation.report_json_path;
            } catch (...) {
              report_failure = std::current_exception();
            }
          }
          if (!evaluated.backends.empty())
            result.evaluation = std::move(evaluated.backends.begin()->second);
          if (report_failure)
            std::rethrow_exception(report_failure);
          return contracts::make_compute_terminal(
              evaluated.cancelled ? contracts::ComputeOperationOutcome::Cancelled
                                  : contracts::ComputeOperationOutcome::Succeeded,
              0U, evaluated.processed_images);
        },
        stop);
  } catch (...) {
    result.terminal =
        contracts::compute_failure_terminal(std::current_exception(), "validation runtime failed");
  }
  return result;
}

/// Coordinates workflow admission, sample delivery, metric publication and cancellation.
class ValidationSystem::Impl final {
public:
  /// Connects workflow services, preview rendering and required sample output to runtime admission.
  Impl(SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model,
       ValidationRuntimeFactory factory, SystemEventSink<ValidationSystem::event_type> events,
       DirectComputeResolver resolver, VisualDeviceSettings visual,
       mmltk::backend::imaging::raster::RenderedImageWriter::PngEncoder encoder,
       std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement)
      : settings_(settings),
        dataset_(dataset),
        model_(model),
        events_(std::move(events)),
        resolver_(std::move(resolver)),
        previews_(visual.valid()),
        samples_(visual, [this] { Changed(); }),
        sample_output_(
            {}, visual,
            [this](const auto& path) {
              {
                std::scoped_lock lock(mutex_);
                state_.output.samples_directory = path.parent_path().string();
                ++state_.output.completed_samples;
                state_.output.recent_sample = path.string();
              }
              Changed();
            },
            std::move(encoder), std::move(retirement)),
        runtime_(std::move(factory), resolver_,
                 [this]() noexcept { return sample_output_.HasUnsafeCustody(); }) {
    samples_.SetDisplay(settings_.validation_display_settings());
  }

  /// Shares required output captures with optional preview. Ordinary display errors are isolated
  /// while CUDA operation errors propagate.
  mmltk::backend::models::rfdetr::ValidationDelivery Delivery(
      std::uint64_t generation, const std::filesystem::path& directory,
      contracts::ValidationRunPreview preview, DirectComputeConfiguration configuration) {
    mmltk::backend::models::rfdetr::ValidationDelivery delivery;
    delivery.retirement = sample_output_.RetirementAuthority();
    delivery.admitted = [this, generation](const auto& admitted) {
      {
        std::scoped_lock lock(mutex_);
        if (!admit_execution_facts(state_, generation, execution_, admitted,
                                   "validation capacity changed during an admitted operation"))
          return;
      }
      Changed();
    };
    delivery.samples_selected = [this, generation, directory, preview, configuration](auto indices,
                                                                                      auto) {
      sample_output_.Begin(directory, preview, indices, configuration);
      if (previews_) {
        try {
          sample_output_.UseCaptureContext(samples_.CaptureContext());
          samples_.Begin(generation, indices);
        } catch (const mmltk::backend::ml::runtime::CudaOperationError&) {
          throw;
        } catch (...) { /* Interactive sample admission remains optional. */
        }
      }
    };
    delivery.sample = [this, generation](auto sample) {
      auto raw = sample_output_.Capture(sample);
      if (previews_ && raw) {
        try {
          samples_.Adopt(generation, sample, std::move(raw));
        } catch (const mmltk::backend::ml::runtime::CudaOperationError&) {
          throw;
        } catch (...) { /* Required output and metrics do not depend on display adoption. */
        }
      }
    };
    return delivery;
  }

  /// Stops validation execution and rendering before releasing their owners.
  ~Impl() { Shutdown(); }

  /// Schedules validation with pinned model evidence and records evaluations before finishing
  /// required sample writes. A save failure preserves the processed count.
  [[nodiscard]] contracts::ComputeUiState Start(contracts::ValidationRunPreview preview) {
    require_compute_idle(run_);
    if (frameworks::reflection::validate_reflected_fields(preview.display))
      throw contracts::InvalidIntentError(
          "validation preview confidence must be between zero and one");
    if (runtime_.unavailable())
      throw contracts::UnavailableError("compute or sample output retirement failed");
    auto settings = settings_.capture_workflow();
    auto admission = model_.admission();
    const auto& request = settings.settings.workflows.validate.request;
    const auto configuration = resolver_(request.device_id, request.numa_node);
    const auto facts =
        mmltk::backend::models::rfdetr::derive_execution_facts(request, settings.revision);
    run_.Start({
      .policy = configuration.worker_policy(),
      .prepare =
          [this, facts] {
            std::scoped_lock lock(mutex_);
            const auto next = contracts::next_compute_operation(state_);
            contracts::begin_compute(state_, next, "Inspecting selected inputs");
            execution_ = facts;
            execution_.operation_generation = next;
          },
      .work =
          [this, settings = std::move(settings.settings), admission = std::move(admission), preview,
           configuration](const std::stop_token stop) mutable -> direct::LocalRun::Notification {
        const auto generation = operation().generation_frontier;
        auto terminal = run_checked_compute(
            [&](const ComputeProgressSink& progress) {
              if (stop.stop_requested())
                return contracts::make_compute_terminal(
                    contracts::ComputeOperationOutcome::Cancelled);
              const auto& selection = admission.selection;
              const auto inspection =
                  dataset_.Inspect({contracts::resolve_validation_source(settings), {}, {}},
                                   selection.key.preset, selection.key.resolution, stop);
              if (stop.stop_requested())
                return contracts::make_compute_terminal(
                    contracts::ComputeOperationOutcome::Cancelled);
              auto prepared = subsystems::system::ComputeIntentMaterializer::Validation(
                  settings, inspection, selection);
              if (!prepared)
                throw contracts::InvalidIntentError(prepared.error().detail);
              if (stop.stop_requested())
                return contracts::make_compute_terminal(
                    contracts::ComputeOperationOutcome::Cancelled);
              const auto& output = settings.workflows.validate.output;
              const auto directory =
                  services::reserve_run_output(output, contracts::FeatureId::Validate);
              services::relocate_run_report(directory, prepared->report_json_path);
              {
                std::scoped_lock lock(mutex_);
                state_.output.directory = directory.string();
              }
              Changed();
              auto& runtime =
                  runtime_.Acquire(configuration, "validation output CUDA custody is unproved");
              auto delivery = Delivery(generation, directory, preview, configuration);
              delivery.selection = std::move(admission.evidence);
              auto result = [&] {
                try {
                  return runtime.Run(std::move(*prepared), stop, progress, delivery, generation);
                } catch (...) {
                  const auto failure = std::current_exception();
                  // Publish any completed selected image before this run becomes terminal.
                  // A secondary save failure must not replace the runtime's original error.
                  try {
                    sample_output_.Finish(false);
                  } catch (...) {
                  }
                  std::rethrow_exception(failure);
                }
              }();
              {
                std::scoped_lock lock(mutex_);
                if (!result.report.empty())
                  state_.output.artifacts.push_back(std::move(result.report));
                evaluation_ = std::move(result.evaluation);
                evaluation_generation_ = state_.generation_frontier;
              }
              try {
                sample_output_.Finish(result.terminal.outcome ==
                                      contracts::ComputeOperationOutcome::Succeeded);
              } catch (...) {
                auto failure = contracts::compute_failure_terminal(
                    std::current_exception(), "validation sample output failed");
                failure.completed = result.terminal.completed;
                return failure;
              }
              return std::move(result.terminal);
            },
            [this](const contracts::ComputeProgress& progress) noexcept {
              detail::publish_compute_progress<ValidationProgress>(mutex_, state_, progress,
                                                                   events_);
            });
        runtime_.Settle(terminal);
        return Complete(generation, std::move(terminal));
      },
      .failure = [this](const std::exception_ptr failure) -> direct::LocalRun::Notification {
        runtime_.Retire();
        return Complete(operation().generation_frontier,
                        contracts::compute_failure_terminal(failure, "compute worker failed"));
      },
    });
    return operation();
  }

  /// Requests generation-aware cancellation and returns the combined sample and operation state.
  [[nodiscard]] ValidationSnapshot Stop() noexcept {
    return run_.Cancel(
        mutex_,
        [this](bool) {
          contracts::cancel_compute(state_);
          return true;
        },
        [this] { return SnapshotLocked(samples_.snapshot()); },
        [](const ValidationSnapshot& snapshot) { return snapshot.operation.generation_frontier; });
  }

  /// Joins the compute worker before shutting down interactive samples.
  void Shutdown() noexcept {
    runtime_.Shutdown(run_, mutex_, state_);
    samples_.Shutdown();
  }

  /// Returns a synchronized copy of the current compute operation.
  [[nodiscard]] contracts::ComputeUiState operation() const {
    std::scoped_lock lock(mutex_);
    return state_;
  }

  /// Settles sample publication and defers notification only for the current operation generation.
  [[nodiscard]] direct::LocalRun::Notification Complete(std::uint64_t generation,
                                                        contracts::ComputeTerminal terminal) {
    samples_.Settle(generation, terminal.outcome == contracts::ComputeOperationOutcome::Succeeded);
    {
      std::scoped_lock lock(mutex_);
      if (generation != state_.generation_frontier)
        return {};
      contracts::complete_compute(state_, std::move(terminal));
    }
    return [this]() mutable noexcept {
      Changed();
    };
  }

  /// Borrows evaluation details only when their generation matches the active state frontier.
  [[nodiscard]] const backend::models::rfdetr::ValidationBackendResult* CurrentEvaluationLocked()
      const noexcept {
    return evaluation_ && evaluation_generation_ == state_.generation_frontier ? &*evaluation_
                                                                               : nullptr;
  }

  /// Combines sample observations with synchronized execution and evaluation results.
  ValidationSnapshot snapshot() const {
    auto result = samples_.snapshot();
    std::scoped_lock lock(mutex_);
    return SnapshotLocked(std::move(result));
  }

  /// Merges current metrics, deployment facts and detail counts into supplied sample state.
  ValidationSnapshot SnapshotLocked(ValidationSnapshot result) const {
    result.operation = state_;
    result.execution = execution_;
    if (const auto* evaluation = CurrentEvaluationLocked()) {
      result.metrics = evaluation->summary;
      result.deployment = evaluation->model_info.deployment;
      result.detail_rows = static_cast<std::uint32_t>(evaluation->details.size());
    }
    return result;
  }

  /// Publishes a critical validation change without propagating observer failures.
  void Changed() noexcept {
    direct::PublishLazyNoexcept(
        events_, [&] { return ValidationSystem::event_type{ValidationChanged{snapshot()}}; });
  }

  /// Supplies workflow settings and live display preferences.
  SettingsSystem& settings_;
  /// Inspects the selected validation split before execution.
  DatasetSystem& dataset_;
  /// Supplies model selection and retained admission evidence.
  ModelSystem& model_;
  /// Receives validation control transitions and replaceable progress.
  SystemEventSink<ValidationSystem::event_type> events_;
  /// Protects operation state and generation-bound metric access.
  mutable std::mutex mutex_;
  /// Stores active compute status, output facts and terminal results.
  contracts::ComputeUiState state_{};
  /// Binds effective backend capacity to the validation settings revision.
  mmltk::backend::models::rfdetr::ExecutionFacts execution_{};
  /// Resolves device placement for each validation admission.
  DirectComputeResolver resolver_;
  /// Owns cancellable validation worker execution.
  direct::LocalRun run_;
  /// Retains backend metrics, category catalog and paged detail rows.
  std::optional<mmltk::backend::models::rfdetr::ValidationBackendResult> evaluation_;
  /// Prevents previous metrics from appearing under a later operation.
  std::uint64_t evaluation_generation_ = 0U;
  /// Tracks workspace interactions for the current validation peer.
  WorkspaceInput input_;
  /// Enables optional visualization when a usable display device was configured.
  bool previews_ = false;
  /// Owns grid and detail presentation of delivered samples.
  detail::ValidationSamples samples_;
  /// Publishes required sample files and tracks output custody separately from preview success.
  detail::ValidationSampleOutput sample_output_;
  /// Reuses configured execution only while session and sample resources remain safe.
  detail::UniqueComputeRuntime<ValidationRuntime> runtime_;
};

ValidationSystem::ValidationSystem(
    SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model,
    ValidationRuntimeFactory factory, SystemEventSink<event_type> events,
    DirectComputeResolver resolver, VisualDeviceSettings visual,
    mmltk::backend::imaging::raster::RenderedImageWriter::PngEncoder encoder,
    std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement)
    : impl_(std::make_unique<Impl>(settings, dataset, model, std::move(factory), std::move(events),
                                   std::move(resolver), visual, std::move(encoder),
                                   std::move(retirement))) {
}

ValidationSystem::~ValidationSystem() = default;

ValidationSnapshot ValidationSystem::Start(contracts::ValidateWorkflowIntent intent) {
  static_cast<void>(impl_->Start(intent.preview));
  return snapshot();
}

ValidationSnapshot ValidationSystem::Stop() noexcept {
  return impl_->Stop();
}

ValidationSnapshot ValidationSystem::SelectSample(ValidationSampleIdentity identity) {
  impl_->samples_.Select(identity);
  return snapshot();
}

ValidationSnapshot ValidationSystem::CloseDetail() {
  impl_->samples_.CloseDetail();
  return snapshot();
}

void ValidationSystem::DisplaySettingsChanged() noexcept {
  try {
    impl_->samples_.SetDisplay(impl_->settings_.validation_display_settings());
  } catch (const std::exception& error) {
    std::fprintf(stderr, "Validation display settings failed: %s\n", error.what());
  } catch (...) {
    std::fputs("Validation display settings failed: unknown error\n", stderr);
  }
}

ValidationSnapshot ValidationSystem::SetOverlays(ValidationOverlays overlays) {
  impl_->samples_.SetOverlays(overlays);
  return snapshot();
}

mmltk::backend::models::rfdetr::EvaluationDetailPage ValidationSystem::Details(
    mmltk::backend::models::rfdetr::EvaluationDetailQuery query) const {
  /// Provides evaluation page limits, detail rows and category names.
  namespace rfdetr = mmltk::backend::models::rfdetr;
  if (query.count == 0U || query.count > rfdetr::kEvaluationDetailPageSize)
    throw contracts::InvalidIntentError("validation detail page is too large");
  std::scoped_lock lock(impl_->mutex_);
  const auto* evaluation = impl_->CurrentEvaluationLocked();
  if (!evaluation || query.generation != impl_->state_.generation_frontier)
    throw contracts::InvalidIntentError("validation metric query is stale");
  const auto& rows = evaluation->details;
  if (query.offset > rows.size())
    throw contracts::InvalidIntentError("validation metric offset is invalid");
  rfdetr::EvaluationDetailPage result{
    query.generation, static_cast<std::uint32_t>(rows.size()), query.offset, {}};
  const auto count = std::min<std::size_t>(query.count, rows.size() - query.offset);
  result.rows.assign(rows.begin() + query.offset, rows.begin() + query.offset + count);
  for (auto& row : result.rows) {
    if (row.category) {
      const auto& catalog = evaluation->class_catalog;
      if (!catalog || *row.category >= catalog->size())
        throw std::logic_error("validation detail catalog is unavailable");
      row.category_name = mmltk::backend::data::catalog::ClassName{catalog->names()[*row.category]};
    }
  }
  return result;
}

void ValidationSystem::Shutdown() noexcept {
  impl_->Shutdown();
}

ValidationSnapshot ValidationSystem::snapshot() const {
  return impl_->snapshot();
}

std::optional<ValidationImageMetadata> ValidationSystem::ImageSnapshot(
    const VisualFrame& frame) const {
  return impl_->samples_.ImageSnapshot(frame);
}

VisualSourceObservation ValidationSystem::ObserveSource() const {
  return impl_->samples_.ObserveSource();
}

VisualDocumentRead ValidationSystem::BorrowDocument(const VisualFrame& frame) const {
  return impl_->samples_.BorrowDocument(frame);
}

mmltk::frameworks::gpu::BorrowedImageProductReadView ValidationSystem::BorrowFrame() const {
  return impl_->samples_.BorrowFrame();
}

detail::VisualRuntimeOwner& ValidationSystem::WorkspaceOwner() const noexcept {
  return impl_->samples_.WorkspaceOwner();
}
template class VisualWorkspaceProducer<ValidationSystem>;

void ValidationSystem::Input(WorkspaceMouse mouse) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.Accept(std::move(mouse), visual_source::kind);
}

void ValidationSystem::SetInputPeer(std::uint64_t epoch) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.SetPeer(epoch);
}
}  // namespace mmltk::controller
