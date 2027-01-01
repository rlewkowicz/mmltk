#include "common/types/generation.h"
#include "model_system.h"
#include <filesystem>
#include <stdexcept>
#include <system_error>
#include <utility>
#include "controller/contracts/compute.h"
#include "frameworks/reflection/record_projection.h"
#include "common/concurrency/event_cancellation.h"
#include "backend/models/rfdetr/core/model_state.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/model_info.h"
#include "backend/models/rfdetr/contract/preset_catalog.h"
import mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
#include "compute_intent_materializer.h"
#include "export_request.h"

namespace mmltk::controller {
void ModelArtifactAdmission::Accept(contracts::ModelSelectionKey key,
                                    std::optional<std::int32_t> inspection_device) {
  selection.key = std::move(key);
  selection.inspection_device = inspection_device;
  if (!selection.valid())
    throw std::runtime_error("model runtime returned an invalid selection");
}

ModelArtifactAdmission ArtifactModelRuntime::Acquire(
    const contracts::ModelSelectionKey& key, const std::filesystem::path& custom,
    const int inspection_device, const std::stop_token stop,
    const std::function<void(const contracts::ModelProgress&)>& progress) {
  if (!key.valid())
    throw std::invalid_argument("model selection key is invalid");
  /// Groups model inspection and artifact admission operations for RF-DETR.
  namespace rfdetr = mmltk::backend::models::rfdetr;
  const auto* preset = key.from_scratch ? rfdetr::find_preset_catalog_entry(key.preset) : nullptr;
  if (key.from_scratch && !preset)
    throw std::invalid_argument("unknown RF-DETR preset");
  std::filesystem::path artifact;
  if (key.source == contracts::ModelSelectionSource::Custom) {
    if (stop.stop_requested())
      throw std::runtime_error("model selection cancelled");
    progress({.stage = contracts::ModelProgressStage::Verifying,
              .activity = "Verifying selected model artifact"});
    std::error_code error;
    if (custom.empty() || !std::filesystem::is_regular_file(custom, error) || error)
      throw std::runtime_error("selected model artifact is unavailable: " + custom.string() +
                               (error ? " (" + error.message() + ")" : ""));
    if (stop.stop_requested())
      throw std::runtime_error("model selection cancelled");
    artifact = custom;
  } else {
    mmltk::common::concurrency::ScopedEventCancellation<services::ArtifactCancellationSource>
        cancellation{stop};
    const auto observer = services::ArtifactWeightProgressObserver::Borrow(progress);
    artifact = key.from_scratch
                   ? store_.canonical_encoder_weight_path(preset->backbone.kind,
                                                          cancellation.token(), observer)
                   : store_.canonical_weight_path(key.preset, cancellation.token(), observer);
  }
  if (stop.stop_requested())
    throw std::runtime_error("model selection cancelled");
  ModelArtifactAdmission admission;
  auto& selection = admission.selection;
  selection.artifact = artifact.string();
  if (key.from_scratch) {
    auto config = rfdetr::native_config_from_preset(*preset);
    config.resolution = static_cast<int>(key.resolution);
    // Dataset admission establishes output meaning and query sizing at launch.
    config.num_classes = 0;
    config.keypoints_per_class.clear();
    selection.task = preset->task;
    selection.training_config = std::move(config);
    selection.training_capabilities = preset->training_capabilities;
    selection.encoder_pretraining = rfdetr::encoder_pretraining_provenance(
        *rfdetr::find_encoder_pretraining_asset(preset->backbone.kind));
    return admission;
  }
  auto& evidence = admission.evidence;
  auto& proof = evidence.proof;
  rfdetr::ModelClassLayout layout;
  if (key.input == contracts::ModelArtifactInputKind::Weights) {
    auto resolved = rfdetr::resolve_model_state(artifact, key.preset, key.resolution,
                                                key.class_layout_path, {}, stop);
    proof = std::move(resolved.model_state.class_artifact);
    selection.encoder_pretraining = std::move(resolved.artifacts.encoder_pretraining);
    layout = std::move(resolved.artifacts.class_layout);
    selection.training_config = std::move(resolved.artifacts.config);
    selection.task = selection.training_config->task;
  } else {
    proof = std::make_shared<const rfdetr::ClassArtifactAdmission>(artifact, key.class_layout_path,
                                                                   nullptr, stop);
    rfdetr::ModelInfo info;
    if (key.input == contracts::ModelArtifactInputKind::Onnx) {
      auto inspected = rfdetr::inspect_onnx_artifact(proof, stop);
      info = std::move(inspected.model);
      evidence = std::move(inspected.evidence);
    } else {
      rfdetr::ModelArtifactRequest request;
      request.tensorrt_path = artifact;
      request.class_layout_path = key.class_layout_path;
      info = rfdetr::inspect_tensorrt_model(request, inspection_device, stop, proof);
      if (!info.class_layout)
        throw std::runtime_error("TensorRT class inspection is unavailable");
    }
    layout = *info.class_layout;
    selection.deployment = std::move(info.deployment);
    selection.task = info.output_contract ? info.output_contract->task
                     : info.has_masks     ? rfdetr::ModelTask::Segmentation
                                          : rfdetr::ModelTask::Detection;
  }
  if (stop.stop_requested())
    throw std::runtime_error("model selection cancelled");
  evidence.RequireUnchanged(stop);
  if (selection.training_config)
    selection.training_capabilities =
        rfdetr::model_training_capabilities(selection.task, selection.training_config->dec_layers);
  selection.class_layout = rfdetr::ResolvedClassLayout(std::move(layout)).summary();
  return admission;
}

ModelSystem::ModelSystem(SettingsSystem& settings, RuntimeFactory factory,
                         SystemEventSink<event_type> events)
    : settings_(settings), factory_(std::move(factory)), events_(std::move(events)) {
  if (!factory_)
    throw contracts::UnavailableError("model runtime factory is unavailable");
}

ModelSystem::~ModelSystem() = default;

direct::LocalRun::Notification ModelSystem::Settle(contracts::ModelSelectionResult terminal,
                                                   ModelArtifactAdmission admission) {
  contracts::ModelUiState settled;
  {
    std::scoped_lock lock(mutex_);
    state_.active = false;
    state_.progress = {};
    state_.terminal = std::move(terminal);
    evidence_ = std::move(admission.evidence);
    state_.selection = std::move(admission.selection);
    settled = state_;
  }
  if (settled.terminal.outcome == contracts::ModelSelectionOutcome::Rejected)
    runtime_.reset();
  return direct::DeferredEvent(events_, ModelChanged{std::move(settled)});
}

contracts::ModelUiState ModelSystem::Select(const contracts::ModelSelectionRequest request) {
  if (!request.valid())
    throw contracts::InvalidIntentError("model workflow is invalid");
  {
    std::scoped_lock lock(mutex_);
    if (state_.active)
      throw contracts::BusyError("model selection is active");
  }
  const auto settings = settings_.capture_workflow();
  if (settings.revision == 0U)
    throw contracts::UnavailableError("settings are unavailable");
  if (request.workflow == contracts::FeatureId::Export) {
    if (const auto error = export_format_refusal(settings.settings.workflows.export_state))
      throw contracts::InvalidIntentError(error);
  }
  auto input = subsystems::system::ComputeIntentMaterializer::ModelInputFor(settings.settings,
                                                                            request.workflow);
  if (!input)
    throw contracts::InvalidIntentError(input.error().detail);
  run_.Start({
    .prepare =
        [this] {
          std::scoped_lock lock(mutex_);
          if (state_.active)
            throw contracts::BusyError("model selection is active");
          const auto next = common::types::next_generation(state_.generation);
          if (!next)
            throw contracts::FailedError("model selection generation exhausted");
          state_.generation = *next;
          state_.active = true;
          state_.progress = {};
          state_.terminal = {};
        },
    .work = [this, input = std::move(*input)](
                const std::stop_token stop) mutable -> direct::LocalRun::Notification {
      contracts::ModelSelectionResult terminal;
      direct::ProgressValidation validation;
      auto admission = [&]() -> ModelArtifactAdmission {
        const auto reject = [&](const std::exception* error) {
          if (stop.stop_requested()) {
            terminal.outcome = contracts::ModelSelectionOutcome::Cancelled;
            return;
          }
          terminal = {.outcome = contracts::ModelSelectionOutcome::Rejected,
                      .detail = error ? contracts::bounded_model_detail(error->what())
                                      : "model selection failed"};
        };
        try {
          if (!runtime_)
            runtime_ = factory_();
          if (!runtime_)
            throw std::runtime_error("model runtime is unavailable");
          auto artifact =
              runtime_->Acquire(input.key, input.artifact, input.inspection_device.value_or(0),
                                stop, [this, &validation](const contracts::ModelProgress& value) {
                                  if (validation.Accept(value))
                                    progress(value);
                                });
          if (validation.invalid())
            throw std::runtime_error("model runtime returned invalid progress");
          if (stop.stop_requested()) {
            terminal.outcome = contracts::ModelSelectionOutcome::Cancelled;
          } else {
            artifact.Accept(std::move(input.key), input.inspection_device);
            terminal.outcome = contracts::ModelSelectionOutcome::Accepted;
            return artifact;
          }
        } catch (const std::exception& error) {
          reject(&error);
        } catch (...) {
          reject(nullptr);
        }
        return {};
      }();
      return Settle(std::move(terminal), std::move(admission));
    },
    .failure = [this](std::exception_ptr) -> direct::LocalRun::Notification {
      runtime_.reset();
      return Settle(
          {.outcome = contracts::ModelSelectionOutcome::Rejected, .detail = "model worker failed"},
          {});
    },
  });
  return snapshot();
}

contracts::ModelUiState ModelSystem::Stop() noexcept {
  return run_.Cancel(
      mutex_,
      [this](bool) {
        if (state_.active)
          state_.terminal = {.outcome = contracts::ModelSelectionOutcome::CancellationRequested,
                             .detail = "cancellation requested"};
        return true;
      },
      [this] { return state_; }, &contracts::ModelUiState::generation);
}

void ModelSystem::Shutdown() noexcept {
  static_cast<void>(Stop());
  run_.StopAndJoin();
}

contracts::ModelUiState ModelSystem::snapshot() const {
  std::scoped_lock lock(mutex_);
  return state_;
}

contracts::ModelSelection ModelSystem::selection() const {
  std::scoped_lock lock(mutex_);
  return state_.selection;
}

ModelArtifactAdmission ModelSystem::admission() const {
  std::scoped_lock lock(mutex_);
  return {.selection = state_.selection, .evidence = evidence_};
}

ModelArtifactAdmission ModelSystem::Acquire(
    const contracts::ModelSettingsProjection& input, int device, std::stop_token stop,
    const std::function<void(const contracts::ModelProgress&)>& progress) const {
  if (!input.compatible || !input.key.valid())
    throw std::invalid_argument("Model selection is incomplete");
  auto runtime = factory_();
  if (!runtime)
    throw std::runtime_error("Model acquisition is unavailable");
  auto admission = runtime->Acquire(input.key, input.artifact, device, stop, progress);
  admission.Accept(input.key, input.inspection_device ? std::optional{device} : std::nullopt);
  return admission;
}

void ModelSystem::progress(const contracts::ModelProgress& value) noexcept {
  ModelProgressChanged event;
  {
    std::scoped_lock lock(mutex_);
    if (!state_.active)
      return;
    state_.progress = value;
    event = frameworks::reflection::project_record<ModelProgressChanged>(state_);
  }
  direct::PublishLazyNoexcept(events_, [&] { return event_type{std::move(event)}; });
}
}  // namespace mmltk::controller
