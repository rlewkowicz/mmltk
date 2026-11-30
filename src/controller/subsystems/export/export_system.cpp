#include "export_system.h"
#include "src/controller/services/training/run_output.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/core/artifact_publication.h"
#include "src/controller/services/artifact_store.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/common/io/file_digest.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include <algorithm>
#include <atomic>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <utility>
#include "src/controller/services/settings/settings_system.h"
#include "src/controller/subsystems/system/model_system.h"
#include "src/controller/subsystems/system/detail/cuda_runtime_resources.h"
#include "src/controller/subsystems/system/compute_intent_materializer.h"
#include "src/controller/runtime/local_run.h"
#include "src/controller/contracts/application_boundary.h"
#include "src/common/system/execution_policy.h"
#include "src/frameworks/gpu/image/image_failure.h"
import mmltk.backend.models.rfdetr.model_export;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
// CLEANUP-IGNORE: Distinct CUDA adapter Pimpl declarations delegate their resource lifetime to CudaSessionRuntimeState.
namespace mmltk::controller {
namespace {
namespace rf = backend::models::rfdetr;
namespace io = common::io;
using backend::ml::runtime::BorrowedCommandStream;
void check_preparation(std::stop_token stop) {
 if (stop.stop_requested()) throw rf::ArtifactPublicationCancelled{};
}
using ArtifactProof = std::shared_ptr<const rf::ClassArtifactAdmission>;
void require_artifact(const ArtifactProof& proof, const std::filesystem::path& input, const std::filesystem::path& descriptor, std::stop_token stop) {
 if (!proof || !proof->Matches(input, descriptor)) throw std::runtime_error("Selected model artifact differs from its admission");
 proof->RequireUnchanged(stop);
}
template <class Request, class Build>
ArtifactProof cached_engine(const Request& request, const ArtifactProof& proof, std::stop_token stop, Build&& build) {
 constexpr bool onnx = std::same_as<Request, rf::ExportOnnxRequest>;
 const auto& source = onnx ? request.weights_path : request.onnx_path;
 require_artifact(proof, source, request.class_layout_path, stop);
 std::string identity = "rfdetr-export-v1/" + io::sha256_hex(proof->file()->sha256) + "/" + request.preset_name + "/" + std::to_string(request.resolution);
 for (const auto* digest : {&proof->companion_digest(), &proof->descriptor_digest()}) {
  identity += '/';
  if (*digest) identity += io::sha256_hex(**digest);
 }
 if constexpr (onnx)
  identity += "/onnx/" + std::to_string(request.opset_version) + (request.simplify ? "/simplified" : "/original");
 else
  identity += "/trt/" + backend::ml::runtime::tensorrt_engine_compatibility(request.device_id, request.allow_fp16);
 auto bundle = services::ArtifactStore{}.prepared_engine(identity, onnx ? rf::InferenceArtifactKind::Onnx : rf::InferenceArtifactKind::TensorRt, stop, [&](const auto& destination) {
  auto staged = request;
  staged.output_path = destination;
  build(staged);
  proof->RequireUnchanged(stop);
 });
 auto output = std::make_shared<const rf::ClassArtifactAdmission>(std::move(bundle.file), bundle.path, bundle.companion, stop);
 proof->RequireUnchanged(stop);
 return output;
}
template <class Prepare>
ArtifactProof publish_export(
 const std::filesystem::path& destination, const std::filesystem::path& explicit_descriptor, std::stop_token stop, const ComputeArtifactSink& published, Prepare&& prepare) {
 ArtifactProof cached;
 try {
  rf::ClassArtifactPublication output(destination, explicit_descriptor);
  cached = prepare();
  output.PublishCopy(*cached, stop);
 } catch (const services::ArtifactPreparationCancelled&) {
  if (!stop.stop_requested()) throw;
  return {};
 } catch (const rf::ArtifactPublicationCancelled&) {
  if (!stop.stop_requested()) throw;
  return {};
 }
 if (published) published(destination);
 return cached;
}
void close_onnx_preparation(rf::ExportOnnxSession& session) {
 if (const auto status = session.Close(); status != rf::kModelExportSuccess) throw backend::ml::runtime::CudaOperationError{status, "retire ONNX preparation"};
}
ArtifactProof prepare_onnx(const rf::ExportOnnxRequest& request, const ArtifactProof& proof, rf::ExportOnnxSession& session, BorrowedCommandStream stream, std::stop_token stop) {
 return cached_engine(request, proof, stop, [&](const auto& staged) {
  session.Run(staged, stream, stop, {}, proof);
  // A stopped ONNX producer may already have attempted physical retirement.
  if (stop.stop_requested()) close_onnx_preparation(session);
 });
}
ArtifactProof prepare_tensorrt(const rf::BuildEngineRequest& request, const ArtifactProof& proof, BorrowedCommandStream stream, std::stop_token stop) {
 return cached_engine(request, proof, stop, [&](const auto& staged) { rf::build_tensorrt_engine(staged, stream, proof, stop); });
}
}  // namespace
AdmittedModelArtifact ExportSystem::Prepare(
 AdmittedModelArtifact selected, rf::InferenceArtifactKind engine, int device, BorrowedCommandStream stream, std::stop_token stop, const ComputeProgressSink& progress) {
 check_preparation(stop);
 auto& artifacts = selected.request;
 const auto input = rf::resolve_inference_artifact(artifacts, "auto");
 require_artifact(selected.proof, input.path, artifacts.class_layout_path, stop);
 if (selected.source_proof) selected.source_proof->RequireUnchanged(stop);
 if (input.kind == engine) return selected;
 if (engine == rf::InferenceArtifactKind::Weights || input.kind == rf::InferenceArtifactKind::TensorRt) throw std::invalid_argument("The selected artifact cannot run on this engine");
 if (!selected.source_proof) selected.source_proof = selected.proof;
 if (input.kind == rf::InferenceArtifactKind::Weights) {
  if (progress) progress({.sequence = 1, .status = "Preparing ONNX"});
  rf::ExportOnnxRequest request;
  static_cast<rf::ModelArtifactRequest&>(request) = artifacts;
  request.device_id = device;
  rf::ExportOnnxSession session;
  try {
   selected.proof = prepare_onnx(request, selected.proof, session, stream, stop);
  } catch (...) {
   close_onnx_preparation(session);
   throw;
  }
  close_onnx_preparation(session);
  artifacts.onnx_path = selected.proof->artifact_path();
  artifacts.weights_path.clear();
  artifacts.class_layout_path.clear();
 }
 if (engine == rf::InferenceArtifactKind::TensorRt) {
  if (progress) progress({.sequence = 2, .status = "Preparing TensorRT"});
  rf::BuildEngineRequest request;
  static_cast<rf::ModelArtifactRequest&>(request) = artifacts;
  request.device_id = device;
  selected.proof = prepare_tensorrt(request, selected.proof, stream, stop);
  artifacts.tensorrt_path = selected.proof->artifact_path();
  artifacts.onnx_path.clear();
  artifacts.class_layout_path.clear();
 }
 selected.source_proof->RequireUnchanged(stop);
 return selected;
}
class CudaExportRuntime::Impl final : public detail::CudaSessionRuntimeState<mmltk::backend::models::rfdetr::ExportOnnxSession> {
public:
 using CudaSessionRuntimeState::CudaSessionRuntimeState;
};
CudaExportRuntime::CudaExportRuntime(DirectComputeConfiguration configuration, services::RuntimeDiagnosticTarget diagnostics)
    : diagnostics_(std::move(diagnostics)), impl_(std::make_unique<Impl>(configuration)) {}
CudaExportRuntime::~CudaExportRuntime() = default;
void CudaExportRuntime::Close() { impl_->resources.Retire(); }
bool CudaExportRuntime::HasUnsafeCustody() const noexcept { return impl_->resources.HasUnsafeCustody(); }
contracts::ComputeTerminal CudaExportRuntime::Run(
 ExportRunRequest operation, std::stop_token stop, const ComputeProgressSink& progress, const ComputeArtifactSink& published, std::uint64_t generation) {
 return impl_->resources.Run([this, generation, stop, &progress, &published, operation = std::move(operation)](const mmltk::backend::ml::runtime::BorrowedCommandStream stream) mutable {
  if (operation.onnx.device_id != impl_->resources.device()) throw std::invalid_argument("export device disagrees with admitted execution");
  diagnostics_.Emit([&] {
   return services::RuntimeDiagnosticFact{
    .owner = contracts::DiagnosticOwner::Export, .event = "workflow.gpu_execution", .participant = "export", .sequence = generation, .value = 0U, .detail = 1U, .device = impl_->resources.device()
   };
  });
  ArtifactProof onnx;
  return execute_export_run(operation, stop, progress, published, [&](const auto& request, const auto& committed) {
   onnx = publish_export(request.output_path, operation.onnx.class_layout_path, stop, committed, [&] {
    if (!operation.proof) operation.proof = std::make_shared<const rf::ClassArtifactAdmission>(request.weights_path, request.class_layout_path, nullptr, stop, true);
    return prepare_onnx(request, operation.proof, impl_->session, stream, stop);
   });
  }, [&](auto request, const auto& committed) {
   request.onnx_path = onnx->artifact_path();
   publish_export(request.output_path, operation.onnx.class_layout_path, stop, committed, [&] { return prepare_tensorrt(request, onnx, stream, stop); });
  });
 }, stop);
}
class ExportSystem::Impl final {
public:
 Impl(SettingsSystem& settings, DatasetSystem&, ModelSystem& model, ExportRuntimeFactory factory, SystemEventSink<ExportSystem::event_type> events, DirectComputeResolver resolver)
     : settings_(settings), model_(model), factory_(std::move(factory)), events_(std::move(events)), resolver_(std::move(resolver)) {
  if (!factory_ || !resolver_) throw contracts::UnavailableError("compute runtime factory or placement resolver is unavailable");
  // CLEANUP-IGNORE: Export and validation have distinct admission and worker preparation after this common settings guard.
 }
 ~Impl() { Shutdown(); }
 [[nodiscard]] contracts::ComputeUiState Start() {
  if (run_.active()) throw contracts::BusyError("compute operation is active");
  if (retirement_failed_) throw contracts::UnavailableError("compute session retirement failed");
  const auto settings = settings_.materialization_facts();
  if (!settings.loaded) throw contracts::UnavailableError("settings are unavailable");
  ArtifactProof proof;
  const auto selection = model_.selection(&proof);
  auto prepared = subsystems::system::ComputeIntentMaterializer::Export(settings.settings, {}, selection);
  if (!prepared) throw contracts::InvalidIntentError(prepared.error().detail);
  prepared->proof = std::move(proof);
  const auto configuration = resolver_(prepared->onnx.device_id, -1);
  // CLEANUP-IGNORE: LocalRun owns execution; this prefix supplies Export-specific state admission before its distinct worker body.
  run_.Start({
   .policy = configuration.worker_policy(),
   .prepare =
    [this] {
   std::scoped_lock lock(mutex_);
   const auto next = contracts::next_compute_generation(state_.generation_frontier);
   if (!next) throw contracts::FailedError("compute operation generation exhausted");
   contracts::begin_compute(state_, *next, {});
  },
   .work = [this, prepared = std::move(prepared), output = settings.settings.workflows.export_state.output, configuration](const std::stop_token stop) mutable -> direct::LocalRun::Notification {
   auto terminal = run_checked_compute([&](const ComputeProgressSink& progress) {
    if (stop.stop_requested()) return contracts::make_compute_terminal(contracts::ComputeOperationOutcome::Cancelled);
    const auto directory = services::reserve_run_output(contracts::workflow_output_root(output, contracts::FeatureId::Export), !output.automatic);
    prepared->output_directory = directory;
    {
     std::scoped_lock lock(mutex_);
     state_.output.directory = directory.string();
    }
    direct::PublishLazyNoexcept(events_, [&] { return ComputeSystemEvent{ComputeChanged{snapshot()}}; });
    if (runtime_ && runtime_configuration_ != configuration) {
     RetireRuntime();
     if (retirement_failed_) throw contracts::UnavailableError("compute CUDA retirement is unproved");
    }
    if (!runtime_) {
     runtime_ = construct_compute_runtime(factory_, configuration, retirement_failed_);
     runtime_configuration_ = configuration;
    }
    if (!runtime_) throw std::runtime_error("compute runtime is unavailable");
    // CLEANUP-IGNORE: Export owns retirement and publication; LocalRun and run_checked_compute already share execution.
    const auto generation = [this] {
     std::scoped_lock lock(mutex_);
     return state_.generation_frontier;
    }();
    return runtime_->Run(std::move(*prepared), stop, progress, [this](const auto& path) { Artifact(path); }, generation);
   }, [this](const contracts::ComputeProgress& progress) { Progress(progress); });
   if (terminal.outcome == contracts::ComputeOperationOutcome::Failed || (runtime_ && runtime_->HasUnsafeCustody())) RetireRuntime();
   return Complete(std::move(terminal));
  },
   .failure = [this](const std::exception_ptr failure) -> direct::LocalRun::Notification {
   RetireRuntime();
   return Complete(contracts::compute_failure_terminal(failure, "compute worker failed"));
  },
  });
  return snapshot();
 }
 // CLEANUP-IGNORE: Independent systems lock their own state and forward cancellation/join to LocalRun and the shared compute transitions.
 [[nodiscard]] contracts::ComputeUiState Stop() noexcept {
  // CLEANUP-IGNORE: Independent compute systems lock their own state after stopping their own LocalRun; cancellation is already owned by the shared compute transition.
  static_cast<void>(run_.Stop());
  std::scoped_lock lock(mutex_);
  contracts::cancel_compute(state_);
  return state_;
 }
 void RetireRuntime() noexcept {
  if (!retirement_failed_ && !retire_compute_runtime(runtime_)) retirement_failed_ = true;
 }
 void Shutdown() noexcept {
  static_cast<void>(Stop());
  run_.StopAndJoin();
  RetireRuntime();
 }
 [[nodiscard]] contracts::ComputeUiState snapshot() const {
  std::scoped_lock lock(mutex_);
  return state_;
 }

private:
 void Artifact(const std::filesystem::path& path) {
  {
   std::scoped_lock lock(mutex_);
   if (state_.output.artifacts.size() == contracts::kWorkflowArtifactCapacity) throw std::runtime_error("export artifact publication capacity exhausted");
   state_.output.artifacts.push_back(path);
  }
  direct::PublishLazyNoexcept(events_, [&] { return ComputeSystemEvent{ComputeChanged{snapshot()}}; });
 }
 [[nodiscard]] direct::LocalRun::Notification Complete(contracts::ComputeTerminal terminal) {
  contracts::ComputeUiState settled;
  {
   std::scoped_lock lock(mutex_);
   terminal.generation = state_.generation_frontier;
   contracts::complete_compute(state_, std::move(terminal));
   settled = state_;
  }
  return [this, settled = std::move(settled)]() mutable noexcept { direct::PublishLazyNoexcept(events_, [&] { return ComputeSystemEvent{ComputeChanged{std::move(settled)}}; }); };
 }
 void Progress(const contracts::ComputeProgress& progress) noexcept {
  // CLEANUP-IGNORE: Each independent system advances its locked state through the common compute transition before publishing its distinct typed progress event.
  contracts::ComputeUiState snapshot;
  {
   std::scoped_lock lock(mutex_);
   if (!contracts::advance_compute(state_, progress)) return;
   snapshot = state_;
  }
  direct::PublishLazyNoexcept(events_, [&] { return ComputeSystemEvent{ComputeProgressEvent{std::move(snapshot)}}; });
 }
 SettingsSystem& settings_;
 ModelSystem& model_;
 ExportRuntimeFactory factory_;
 SystemEventSink<ExportSystem::event_type> events_;
 mutable std::mutex mutex_;
 contracts::ComputeUiState state_{};
 std::unique_ptr<ExportRuntime> runtime_;
 DirectComputeResolver resolver_;
 std::optional<DirectComputeConfiguration> runtime_configuration_;
 std::atomic_bool retirement_failed_ = false;
 direct::LocalRun run_;
};
ExportSystem::ExportSystem(SettingsSystem& settings, DatasetSystem& dataset, ModelSystem& model, ExportRuntimeFactory factory, SystemEventSink<event_type> events, DirectComputeResolver resolver)
    : impl_(std::make_unique<Impl>(settings, dataset, model, std::move(factory), std::move(events), std::move(resolver))) {}
ExportSystem::~ExportSystem() = default;
contracts::ComputeUiState ExportSystem::Start(contracts::ExportWorkflowIntent) { return impl_->Start(); }
contracts::ComputeUiState ExportSystem::Stop() noexcept { return impl_->Stop(); }
void ExportSystem::Shutdown() noexcept { impl_->Shutdown(); }
contracts::ComputeUiState ExportSystem::snapshot() const { return impl_->snapshot(); }
}  // namespace mmltk::controller
