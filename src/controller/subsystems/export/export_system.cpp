#include "export_system.h"
#include "export_run.h"
#include "controller/services/training/run_output.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "controller/services/artifact_store.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "common/io/file_digest.h"
#include "backend/ml/runtime/backend_factory.h"
#include <algorithm>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <utility>
#include "controller/services/settings/settings_system.h"
#include "controller/subsystems/system/model_system.h"
#include "controller/subsystems/system/detail/cuda_runtime_resources.h"
#include "controller/subsystems/system/compute_intent_materializer.h"
#include "controller/runtime/local_run.h"
#include "controller/contracts/application_boundary.h"
import mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.models.rfdetr.inference.runtime_backend;

// CLEANUP-IGNORE: Distinct CUDA adapter Pimpl declarations delegate their resource lifetime to CudaSessionRuntimeState.
namespace mmltk::controller {
namespace {
/// Names the RF-DETR deployment and publication contracts used for export.
namespace rf = backend::models::rfdetr;
/// Supplies file digest utilities for reproducible preparation keys.
namespace io = common::io;
/// Borrows the requesting worker's command stream for model preparation.
using backend::ml::runtime::BorrowedCommandStream;

/// Interrupts preparation with an artifact publication cancellation when stop is requested.
void check_preparation(std::stop_token stop) {
  if (stop.stop_requested())
    throw rf::ArtifactPublicationCancelled{};
}

/// Retains the immutable file and class metadata verified for a prepared artifact.
using ArtifactProof = std::shared_ptr<const rf::ClassArtifactAdmission>;

/// Requires the chosen input and class layout to match unchanged admitted sources.
void bind_admission(rf::ArtifactEvidence& evidence, const std::filesystem::path& input,
                    const std::filesystem::path& layout, std::stop_token stop) {
  if (!evidence.BindSelection(input, layout, stop))
    throw std::runtime_error("Selected model artifact differs from its admission");
  evidence.RequireNamedSourcesUnchanged(stop);
}

/// Keeps original source evidence alive alongside the traced graph admission.
rf::ArtifactEvidence traced_evidence(ArtifactProof traced, rf::ArtifactEvidence upstream) {
  rf::ArtifactEvidence evidence{std::move(traced)};
  evidence.RetainSource(std::move(upstream));
  return evidence;
}

/// Verifies sources around cache lookup or production and admits the resulting artifact bundle.
template <class Produce, class Verify>
ArtifactProof cached_artifact(std::string key, rf::InferenceArtifactKind kind, std::stop_token stop,
                              Produce produce, Verify verify) {
  verify();
  auto bundle = services::ArtifactStore{}.prepared_engine(key, kind, stop, produce, verify);
  auto proof = std::make_shared<const rf::ClassArtifactAdmission>(
      std::move(bundle.file), bundle.path, bundle.companion, stop);
  verify();
  return proof;
}

/// Reports CUDA retirement failure when closing a tracing session.
void close_onnx_preparation(rf::ExportOnnxSession& session) {
  if (const auto status = session.Close(); status != rf::kModelExportSuccess)
    throw backend::ml::runtime::CudaOperationError(status, "retire ONNX preparation");
}

/// Reuses the admitted graph or traces weights into a cached float32 baseline.
ArtifactProof baseline(const rf::ExportOnnxRequest& request, const rf::ArtifactEvidence& evidence,
                       rf::ExportOnnxSession& session, BorrowedCommandStream stream,
                       std::stop_token stop) {
  const auto& proof = evidence.proof;
  evidence.RequireNamedSourcesUnchanged(stop);
  if (request.weights_path.empty())
    return proof;
  rf::validate_export_onnx_source(request);
  const auto& build = request.deployment;
  // Traces with explicit Resize sizes now omit the optional ROI/scales inputs.
  std::string key = "rfdetr-trace-v3/" + io::sha256_hex(proof->file()->sha256) + "/" +
                    request.preset_name + "/" + std::to_string(request.resolution) + "/" +
                    std::to_string(build.batch_size) + "/" + std::to_string(request.opset_version) +
                    (request.simplify ? "/simplified" : "/original");
  for (const auto* field : {&proof->companion_digest(), &proof->descriptor_digest()})
    key += "/" + (*field ? io::sha256_hex(**field) : "");
  return cached_artifact(
      std::move(key), rf::InferenceArtifactKind::Onnx, stop,
      [&](const auto& path) {
        auto trace = request;
        trace.output_path = path;
        trace.deployment = {.precision = rf::DeploymentPrecision::Float32,
                            .batch_size = build.batch_size};
        session.Run(trace, stream, stop, {}, proof);
        if (stop.stop_requested())
          close_onnx_preparation(session);
      },
      [&] { evidence.RequireNamedSourcesUnchanged(stop); });
}

/// Prepares a deployment graph cached by input, device compatibility and simplification choice.
ArtifactProof prepare_graph(rf::DeploymentGraph& graph, const ArtifactProof& original, int device,
                            BorrowedCommandStream stream, std::stop_token stop,
                            bool simplify = false) {
  std::string key = "rfdetr-graph-v2/" + graph.identity(stop) + "/" +
                    io::sha256_hex(original->file()->sha256) + "/" +
                    backend::ml::runtime::tensorrt_engine_compatibility(device) +
                    (simplify ? "/simplified" : "/original");
  for (const auto* descriptor : {&original->companion_digest(), &original->descriptor_digest()})
    key += "/" + (*descriptor ? io::sha256_hex(**descriptor) : "");
  return cached_artifact(
      std::move(key), rf::InferenceArtifactKind::Onnx, stop,
      [&](const auto& path) { graph.Publish(path, device, stream, stop); },
      [&] { graph.RequireUnchanged(stop); });
}

/// Checks resolution and compiles or reuses a compatible engine while revalidating timing and graph
/// inputs.
ArtifactProof prepare_engine(rf::DeploymentGraph& graph, int device, BorrowedCommandStream stream,
                             int resolution,
                             const backend::ml::runtime::TensorRtTimingCache& timing,
                             std::stop_token stop, const std::function<void()>& verify) {
  graph.RequireEngineResolution(resolution);
  std::string key = "rfdetr-engine-v2/trt-declared-tf32-off-detailed/" + graph.identity(stop) +
                    "/" + backend::ml::runtime::tensorrt_engine_compatibility(device);
  if (!timing.paths().empty())
    key += "/timing/" + timing.paths().front().string();
  return cached_artifact(
      std::move(key), rf::InferenceArtifactKind::TensorRt, stop,
      [&](const auto& path) {
        auto lane = graph.Compile(path, device, stream, resolution, timing, stop, {}, {}, verify);
        const auto status = lane->Close();
        if (status != backend::ml::runtime::kRuntimeSuccess)
          throw backend::ml::runtime::CudaOperationError(status, "retire prepared engine");
      },
      [&] {
        timing.RequireUnchanged();
        verify();
        graph.RequireUnchanged(stop);
      });
}
}  // namespace

AdmittedModelArtifact ExportSystem::Prepare(AdmittedModelArtifact selected,
                                            rf::InferenceArtifactKind engine, int device,
                                            BorrowedCommandStream stream, std::stop_token stop,
                                            const ComputeProgressSink& progress,
                                            std::optional<rf::DeploymentBuild> deployment) {
  check_preparation(stop);
  auto& artifacts = selected.request;
  const auto input = rf::resolve_inference_artifact(artifacts, {});
  bind_admission(selected.installed, input.path, artifacts.class_layout_path, stop);
  if (input.kind == engine && !deployment) {
    if (engine == rf::InferenceArtifactKind::Onnx) {
      if (!selected.installed.InspectedOnnxDeployment()) {
        auto inspected = rf::inspect_onnx_artifact(selected.installed.proof, stop);
        selected.installed.RetainSource(std::move(inspected.evidence));
      }
      selected.deployment = *selected.installed.InspectedOnnxDeployment();
    } else
      selected.deployment = selected.installed.proof->deployment(selected.deployment);
    return selected;
  }
  if (input.kind == rf::InferenceArtifactKind::TensorRt && deployment)
    throw std::invalid_argument("a serialized TensorRT engine cannot be reconverted");
  if (engine == rf::InferenceArtifactKind::Weights ||
      input.kind == rf::InferenceArtifactKind::TensorRt)
    throw std::invalid_argument("The selected artifact cannot run on this engine");
  rf::ArtifactEvidence graph_input = selected.installed;
  if (!selected.original)
    selected.original = selected.installed.proof;
  auto build = deployment;
  if (input.kind == rf::InferenceArtifactKind::Weights) {
    if (progress)
      progress({.sequence = 1, .status = "Preparing ONNX"});
    rf::ExportOnnxRequest request;
    static_cast<rf::ModelArtifactRequest&>(request) = artifacts;
    request.device_id = device;
    request.deployment = build.value_or(rf::DeploymentBuild{});
    build = request.deployment.precision == rf::DeploymentPrecision::Float32
                ? std::nullopt
                : std::optional{request.deployment};
    rf::ExportOnnxSession session;
    ArtifactProof traced;
    try {
      traced = baseline(request, selected.installed, session, stream, stop);
    } catch (const services::ArtifactPreparationCancelled&) {
      close_onnx_preparation(session);
      throw;
    } catch (...) {
      rf::retire_failed_artifact(std::current_exception(),
                                 [&] { close_onnx_preparation(session); });
    }
    close_onnx_preparation(session);
    graph_input = traced_evidence(std::move(traced), std::move(graph_input));
  }
  const auto graph_path = graph_input.proof->artifact_path();
  std::optional<rf::DeploymentGraph> source(
      std::in_place, graph_path, std::move(graph_input), build, stop,
      rf::DeploymentGraphOptions{.calibration_device = device, .calibration_stream = stream});
  const auto install_cached = [&](ArtifactProof cached) {
    selected.installed = traced_evidence(std::move(cached), source->SourceEvidence());
  };
  selected.installed = source->SourceEvidence();
  if (build) {
    install_cached(prepare_graph(*source, selected.original, device, stream, stop));
    source.reset();
  }
  artifacts.weights_path.clear();
  artifacts.class_layout_path.clear();
  artifacts.onnx_path = selected.installed.proof->artifact_path();
  if (engine == rf::InferenceArtifactKind::TensorRt) {
    if (progress)
      progress({.sequence = 2, .status = "Preparing TensorRT"});
    if (build)
      source.emplace(artifacts.onnx_path, selected.installed, std::nullopt, stop,
                     rf::DeploymentGraphOptions{.optimum = build->batch_size,
                                                .maximum = build->maximum_batch_size});
    install_cached(prepare_engine(*source, device, stream, artifacts.resolution, {}, stop, [] {}));
    artifacts.tensorrt_path = selected.installed.proof->artifact_path();
    artifacts.onnx_path.clear();
  }
  if (engine == rf::InferenceArtifactKind::TensorRt)
    selected.deployment = selected.installed.proof->deployment();
  else {
    auto inspected = rf::inspect_onnx_artifact(selected.installed.proof, stop);
    selected.deployment = std::move(inspected.model.deployment);
    selected.installed.RetainSource(std::move(inspected.evidence));
  }
  selected.installed.RequireNamedSourcesUnchanged(stop);
  return selected;
}

/// Pairs the ONNX export session with its device-bound command resources.
class CudaExportRuntime::Impl final
    : public detail::CudaSessionRuntimeState<mmltk::backend::models::rfdetr::ExportOnnxSession> {
public:
  /// Initializes shared CUDA session storage from the resolved placement.
  using CudaSessionRuntimeState::CudaSessionRuntimeState;
};

CudaExportRuntime::CudaExportRuntime(DirectComputeConfiguration configuration,
                                     services::RuntimeDiagnosticTarget diagnostics)
    : diagnostics_(std::move(diagnostics)), impl_(std::make_unique<Impl>(configuration)) {
}

CudaExportRuntime::~CudaExportRuntime() = default;

void CudaExportRuntime::Close() {
  impl_->resources.Retire();
}

bool CudaExportRuntime::HasUnsafeCustody() const noexcept {
  return impl_->resources.HasUnsafeCustody();
}

contracts::ComputeTerminal CudaExportRuntime::Run(ExportRunRequest operation, std::stop_token stop,
                                                  const ComputeProgressSink& progress,
                                                  const ComputeArtifactSink& published,
                                                  std::uint64_t generation) {
  return impl_->resources.Run(
      [this, generation, stop, &progress, &published, operation = std::move(operation)](
          const mmltk::backend::ml::runtime::BorrowedCommandStream stream) mutable {
        if (operation.onnx.device_id != impl_->resources.device())
          throw std::invalid_argument("export device disagrees with admitted execution");
        diagnostics_.EmitGpuExecution(contracts::DiagnosticOwner::Export, "export", generation,
                                      impl_->resources.device());
        const auto& request = operation.onnx;
        const auto input = request.weights_path.empty() ? request.onnx_path : request.weights_path;
        const bool simplify_graph = request.weights_path.empty() && request.simplify;
        const auto outputs = operation.public_destinations();
        try {
          std::optional<rf::DeploymentGraph> source;
          ArtifactProof onnx, baseline_graph;
          backend::ml::runtime::TensorRtTimingCache timing;
          std::optional<rf::ArtifactDestination> graph_output, engine_output;
          rf::ArtifactEvidence graph_evidence;
          const auto verify = [&] {
            graph_evidence.RequireNamedSourcesUnchanged(stop);
          };
          return execute_export_run(
              operation, stop, progress, published,
              [&](const auto& graph_request, const auto& committed) {
                auto cached = !request.weights_path.empty() && request.deployment.precision ==
                                                                   rf::DeploymentPrecision::Float32
                                  ? baseline_graph
                                  : prepare_graph(*source, operation.evidence.proof,
                                                  request.device_id, stream, stop, simplify_graph);
                source.reset();
                rf::ClassArtifactPublication output(graph_request.output_path,
                                                    request.class_layout_path,
                                                    std::move(graph_output), stop);
                output.PublishCopy(*cached, verify);
                // The engine stage verifies this generation against the named ONNX publication.
                onnx = std::move(cached);
                committed(graph_request.output_path);
              },
              [&](const auto& engine, const auto& committed) {
                const rf::ClassArtifactAdmission named(engine.onnx_path, {}, nullptr, stop);
                if (named.file()->sha256 != onnx->file()->sha256 ||
                    named.companion_digest() != onnx->companion_digest())
                  throw std::runtime_error(
                      "published ONNX graph differs from its verified cache generation");
                rf::DeploymentGraph prepared(onnx->artifact_path(), {onnx}, std::nullopt, stop,
                                             {.optimum = request.deployment.batch_size,
                                              .maximum = request.deployment.maximum_batch_size});
                const auto verify_named = [&] {
                  verify();
                  named.RequireNamedSourcesUnchanged(stop);
                };
                auto cached = prepare_engine(prepared, engine.device_id, stream, engine.resolution,
                                             timing, stop, verify_named);
                rf::ClassArtifactPublication output(engine.output_path, request.class_layout_path,
                                                    std::move(engine_output), stop);
                output.PublishCopy(*cached, [&] {
                  timing.RequireUnchanged();
                  verify_named();
                  prepared.RequireUnchanged(stop);
                });
                committed(engine.output_path);
              },
              [&] {
                timing = backend::ml::runtime::TensorRtTimingCache(operation.timing_cache);
                if (operation.export_onnx)
                  graph_output = rf::ArtifactDestination::Observe(outputs[0], stop);
                if (operation.build_tensorrt)
                  engine_output = rf::ArtifactDestination::Observe(outputs[1], stop);
                if (!operation.evidence.proof) {
                  operation.evidence.proof = std::make_shared<const rf::ClassArtifactAdmission>(
                      input, request.class_layout_path, nullptr, stop, true);
                  operation.evidence.RequireNamedSourcesUnchanged(stop);
                } else {
                  bind_admission(operation.evidence, input, request.class_layout_path, stop);
                }
                const auto paths =
                    rf::class_artifact_paths(operation.evidence.proof->artifact_path(),
                                             operation.evidence.proof->descriptor_path());
                rf::require_distinct_artifact_paths(paths, outputs, timing.paths());
                baseline_graph =
                    baseline(request, operation.evidence, impl_->session, stream, stop);
                auto baseline_input = traced_evidence(baseline_graph, operation.evidence);
                source.emplace(baseline_graph->artifact_path(), std::move(baseline_input),
                               request.deployment, stop,
                               rf::DeploymentGraphOptions{.simplify = simplify_graph,
                                                          .calibration_device = request.device_id,
                                                          .calibration_stream = stream});
                graph_evidence = source->SourceEvidence();
                source->RequireDestinations(outputs, timing, paths);
              });
        } catch (const services::ArtifactPreparationCancelled&) {
          if (!stop.stop_requested())
            throw;
        } catch (const rf::ArtifactPublicationCancelled&) {
          if (!stop.stop_requested())
            throw;
        }
        return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
      },
      stop);
}

/// Coordinates interactive export admission, worker execution and publication of run state.
class ExportSystem::Impl final {
public:
  /// Borrows settings and model owners and installs callbacks for runtime acquisition and events.
  Impl(SettingsSystem& settings, ModelSystem& model, ExportRuntimeFactory factory,
       SystemEventSink<ExportSystem::event_type> events, DirectComputeResolver resolver)
      : settings_(settings),
        model_(model),
        events_(std::move(events)),
        resolver_(std::move(resolver)),
        runtime_(std::move(factory), resolver_) {}

  /// Shuts down outstanding export work before releasing controller state.
  ~Impl() { Shutdown(); }

  /// Rejects conflicting runs, freezes the selected model and settings and schedules export on the
  /// resolved worker.
  [[nodiscard]] contracts::ComputeUiState Start() {
    require_compute_idle(run_);
    if (runtime_.unavailable())
      throw contracts::UnavailableError("compute session retirement failed");
    auto settings = settings_.capture_workflow();
    auto admission = model_.admission();
    auto prepared = subsystems::system::ComputeIntentMaterializer::Export(settings.settings,
                                                                          admission.selection);
    if (!prepared)
      throw contracts::InvalidIntentError(prepared.error().detail);
    prepared->evidence = std::move(admission.evidence);
    const auto configuration = resolver_(prepared->onnx.device_id, -1);
    // CLEANUP-IGNORE: LocalRun owns execution; this prefix supplies Export-specific state admission before its distinct worker body.
    run_.Start({
      .policy = configuration.worker_policy(),
      .prepare =
          [this] {
            std::scoped_lock lock(mutex_);
            const auto next = contracts::next_compute_operation(state_);
            contracts::begin_compute(state_, next, {});
          },
      .work = [this, prepared = std::move(prepared),
               output = std::move(settings.settings.workflows.export_state.output), configuration](
                  const std::stop_token stop) mutable -> direct::LocalRun::Notification {
        auto terminal = run_checked_compute(
            [&](const ComputeProgressSink& progress) {
              if (stop.stop_requested())
                return contracts::make_compute_terminal(
                    contracts::ComputeOperationOutcome::Cancelled);
              const auto directory =
                  services::reserve_run_output(output, contracts::FeatureId::Export);
              prepared->output_directory = directory;
              {
                std::scoped_lock lock(mutex_);
                state_.output.directory = directory.string();
              }
              direct::PublishLazyNoexcept(
                  events_, [&] { return ComputeSystemEvent{ComputeChanged{snapshot()}}; });
              auto& runtime = runtime_.Acquire(configuration);
              // CLEANUP-IGNORE: Export owns retirement and publication; LocalRun and run_checked_compute already share execution.
              const auto generation = [this] {
                std::scoped_lock lock(mutex_);
                return state_.generation_frontier;
              }();
              return runtime.Run(
                  std::move(*prepared), stop, progress,
                  [this](const auto& path) { Artifact(path); }, generation);
            },
            [this](const contracts::ComputeProgress& progress) noexcept {
              detail::publish_compute_progress<ComputeProgressEvent>(mutex_, state_, progress,
                                                                     events_);
            });
        runtime_.Settle(terminal);
        return Complete(std::move(terminal));
      },
      .failure = [this](const std::exception_ptr failure) -> direct::LocalRun::Notification {
        runtime_.Retire();
        return Complete(contracts::compute_failure_terminal(failure, "compute worker failed"));
      },
    });
    return snapshot();
  }

  /// Requests cancellation and returns the resulting export state without waiting for retirement.
  [[nodiscard]] contracts::ComputeUiState Stop() noexcept {
    return stop_compute(run_, mutex_, state_);
  }

  /// Drains the local export worker and retires the configured runtime.
  void Shutdown() noexcept { runtime_.Shutdown(run_, mutex_, state_); }

  /// Copies current export status while excluding worker updates.
  [[nodiscard]] contracts::ComputeUiState snapshot() const {
    std::scoped_lock lock(mutex_);
    return state_;
  }

private:
  /// Appends a committed output path within capacity and publishes the changed snapshot.
  void Artifact(const std::filesystem::path& path) {
    {
      std::scoped_lock lock(mutex_);
      state_.output.append_artifact(path, "export artifact publication capacity exhausted");
    }
    direct::PublishLazyNoexcept(events_,
                                [&] { return ComputeSystemEvent{ComputeChanged{snapshot()}}; });
  }

  /// Stores the terminal result and defers notification until worker completion.
  [[nodiscard]] direct::LocalRun::Notification Complete(contracts::ComputeTerminal terminal) {
    contracts::ComputeUiState settled;
    {
      std::scoped_lock lock(mutex_);
      contracts::complete_compute(state_, std::move(terminal));
      settled = state_;
    }
    return direct::DeferredEvent(events_, ComputeChanged{std::move(settled)});
  }

  /// Provides the settings snapshot used at export admission.
  SettingsSystem& settings_;
  /// Supplies model selection together with its retained source evidence.
  ModelSystem& model_;
  /// Receives progress and critical export state changes.
  SystemEventSink<ExportSystem::event_type> events_;
  /// Serializes publication and inspection of export status.
  mutable std::mutex mutex_;
  /// Stores the current operation, progress, outputs and terminal result.
  contracts::ComputeUiState state_{};
  /// Resolves the selected export GPU and worker placement.
  DirectComputeResolver resolver_;
  /// Owns the configured export session and tracks failed retirement.
  detail::UniqueComputeRuntime<ExportRuntime> runtime_;
  /// Controls asynchronous export work and cooperative cancellation.
  direct::LocalRun run_;
};

ExportSystem::ExportSystem(SettingsSystem& settings, ModelSystem& model,
                           ExportRuntimeFactory factory, SystemEventSink<event_type> events,
                           DirectComputeResolver resolver)
    : impl_(std::make_unique<Impl>(settings, model, std::move(factory), std::move(events),
                                   std::move(resolver))) {
}

ExportSystem::~ExportSystem() = default;

contracts::ComputeUiState ExportSystem::Start(contracts::ExportWorkflowIntent) {
  return impl_->Start();
}

contracts::ComputeUiState ExportSystem::Stop() noexcept {
  return impl_->Stop();
}

void ExportSystem::Shutdown() noexcept {
  impl_->Shutdown();
}

contracts::ComputeUiState ExportSystem::snapshot() const {
  return impl_->snapshot();
}
}  // namespace mmltk::controller
