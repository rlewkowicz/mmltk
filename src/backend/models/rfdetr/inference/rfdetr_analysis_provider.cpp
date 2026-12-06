// CLEANUP-IGNORE: This module implementation owns its concrete CUDA and provider dependencies.
module;
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
#include <c10/util/Exception.h>
#include <cuda_runtime.h>
#include <torch/torch.h>
#include <chrono>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include "src/backend/imaging/raster/image_operations.h"
#include "src/backend/models/rfdetr/core/gpu_batch_preprocessor.h"
#include "src/backend/models/rfdetr/core/class_artifact.h"
#include "src/backend/models/rfdetr/core/postprocess.h"
#include "native_inference_lane.h"
#include "src/backend/models/rfdetr/contract/artifacts.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include "src/backend/ml/runtime/backend_factory.h"
#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/cuda_device_scope.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
module mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;
namespace mmltk::backend::models::rfdetr {
namespace runtime = mmltk::backend::ml::runtime;
class RfdetrAnalysisProvider final : public runtime::AnalysisProvider {
public:
 explicit RfdetrAnalysisProvider(const RfdetrRuntimeBackendOptions& options, float confidence_threshold);
 ~RfdetrAnalysisProvider() override;
 void Initialize(const RfdetrRuntimeBackendOptions&);
 [[nodiscard]] runtime::AnalysisCatalog catalog() const noexcept override;
 [[nodiscard]] runtime::AnalysisOutputCapacity capacity(runtime::AnalysisRegion) const noexcept override;

protected:
 [[nodiscard]] ProviderWorkResult DoAnalyze(const runtime::AnalysisRequest& request) noexcept override;
 [[nodiscard]] runtime::RuntimeStatus ObserveCompletion(const runtime::AnalysisCompletion& completion) noexcept override;
 runtime::RuntimeStatus RetireIssuedWork(const ProviderWorkResult&) noexcept override;
 runtime::RuntimeStatus DoShutdown() noexcept override;

private:
 struct Impl;
 frameworks::gpu::TerminalCudaRetirementOwner retirement_{1};
 frameworks::gpu::TerminalCudaRetirementLease custody_ = frameworks::gpu::ReserveTerminalCudaLease(retirement_);
 std::shared_ptr<Impl> impl_;
};
namespace {
runtime::RuntimeStatus analysis_physical_failure(const std::exception_ptr& error) noexcept {
 runtime::RuntimeStatus status = runtime::kRuntimeSuccess;
 try {
  std::rethrow_exception(error);
 } catch (const frameworks::gpu::CudaError& failure) { status = failure.status(); } catch (const runtime::CudaOperationError& failure) {
  status = failure.status();
 } catch (const c10::AcceleratorError& failure) { status = failure.get_error_code(); } catch (const frameworks::gpu::CudaContextFailure&) {
  status = cudaErrorUnknown;
 } catch (...) {}
 return status == cudaErrorMemoryAllocation ? runtime::kRuntimeSuccess : status;
}
[[nodiscard]] std::uint64_t steady_now_ns() noexcept {
 return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}
}  // namespace
struct RfdetrAnalysisProvider::Impl final {
 explicit Impl(const RfdetrRuntimeBackendOptions& options, float threshold)
     : confidence_threshold(threshold), device(options.device), stream(reinterpret_cast<cudaStream_t>(options.command_stream.native_handle)) {
  if (!(threshold >= 0.0F && threshold <= 1.0F) || !options.command_stream || device < 0) throw std::invalid_argument("RF-DETR analysis lane options are invalid");
 }
 void Initialize(const RfdetrRuntimeBackendOptions& options) {
  const auto artifact = resolve_inference_artifact(options.artifacts, options.backend);
  if (artifact.kind == InferenceArtifactKind::Weights) {
   native = std::make_unique<NativeInferenceLane>(device, options.command_stream, options.retirement, options.registered_host_operations, options.admission);
   c10::cuda::CUDAGuard guard{static_cast<c10::DeviceIndex>(device)};
   c10::cuda::CUDAStreamGuard stream_guard{cuda_stream()};
   native->Initialize(artifact.path, options.artifacts,
    {.maximum_detections = options.maximum_detections,
     .batch_size = 1,
     .compilation_mode = CompilationMode::kSelective,
     .precision = options.allow_fp16 ? ComputePrecision::Float16 : ComputePrecision::Float32},
    options.stop);
   resolution = static_cast<std::uint32_t>(native->artifacts().config.resolution);
   half = native->input_type() == at::kHalf;
   limits = native->analysis_capacity();
   mmltk::frameworks::gpu::ensure_cuda_ok(cudaEventCreateWithFlags(&ready, cudaEventDisableTiming), "create native RF-DETR completion");
  } else {
   backend = make_rfdetr_runtime_backend(options);
   resolution = backend->static_resolution();
   limits = backend->analysis_capacity();
   half = backend->input_element_type() == runtime::RuntimeElementType::Float16;
   if (!resolution || (!half && backend->input_element_type() != runtime::RuntimeElementType::Float32)) throw std::invalid_argument("RF-DETR analysis requires a static float runtime lane");
  }
  const auto& layout = native ? native->class_layout() : backend->class_layout();
  const auto& admission = native ? native->class_artifact() : backend->class_artifact();
  meaning = {layout->catalog(), layout->domain(), static_cast<std::uint32_t>(layout->output_width())};
  if (admission)
   meaning.artifact =
    std::make_shared<const runtime::AnalysisArtifact>(runtime::AnalysisArtifact{admission->artifact_path(), admission->file(), admission->companion_digest(), admission->descriptor_digest()});
 }
 runtime::RuntimeStatus Close() noexcept {
  if (const auto status = cudaStreamSynchronize(stream); status != cudaSuccess) return status;
  if (native) {
   if (const auto status = native->Close(); status != runtime::kRuntimeSuccess) return status;
  }
  if (backend) {
   if (const auto status = backend->Close(); status != runtime::kRuntimeSuccess) return status;
  }
  if (ready) {
   if (const auto status = cudaEventDestroy(ready); status != cudaSuccess) return status;
  }
  ready = {};
  native.reset();
  active_submission.reset();
  ClearCounts();
  preprocessor.reset();
  input_float.reset();
  backend.reset();
  return runtime::kRuntimeSuccess;
 }
 void ensure_regions(std::size_t count) {
  if (input_float.defined() && static_cast<std::size_t>(input_float.size(0)) >= count) return;
  const auto options = torch::TensorOptions().dtype(at::kFloat).device(torch::kCUDA, device);
  auto input = torch::empty({static_cast<std::int64_t>(count), 3, resolution, resolution}, options);
  auto preprocessing = std::make_unique<GpuBatchPreprocessor>(count, resolution, resolution, device, half ? at::kHalf : at::kFloat);
  input_float = std::move(input);
  preprocessor = std::move(preprocessing);
 }
 [[nodiscard]] c10::cuda::CUDAStream cuda_stream() const noexcept { return c10::cuda::getStreamFromExternal(stream, c10::DeviceIndex(device)); }
 std::shared_ptr<RfdetrRuntimeBackend> backend;
 std::unique_ptr<NativeInferenceLane> native;
 cudaEvent_t ready{};
 runtime::AnalysisCatalog meaning;
 runtime::AnalysisOutputCapacity limits;
 bool half{};
 torch::Tensor input_float;
 std::unique_ptr<GpuBatchPreprocessor> preprocessor;
 std::optional<runtime::RuntimeSubmission> active_submission;
 std::span<runtime::AnalysisAnnotationStorage> active_annotations;
 void ClearCounts() noexcept {
  for (auto& annotation : active_annotations) {
   annotation.count.Reset();
   annotation.proposals_available = false;
   annotation.masks_available = false;
   annotation.keypoints_available = false;
  }
  active_annotations = {};
 }
 float confidence_threshold = 0.0F;
 std::uint32_t resolution = 0U;
 std::int32_t device = -1;
 cudaStream_t stream = nullptr;
};
RfdetrAnalysisProvider::RfdetrAnalysisProvider(const RfdetrRuntimeBackendOptions& options, float confidence_threshold) : impl_(std::make_shared<Impl>(options, confidence_threshold)) {}
void RfdetrAnalysisProvider::Initialize(const RfdetrRuntimeBackendOptions& options) {
 try {
  impl_->Initialize(options);
 } catch (...) {
  const auto failure = std::current_exception();
  if (const auto status = analysis_physical_failure(failure); status != runtime::kRuntimeSuccess) {
   FailInitialization(status);
  } else if (Shutdown()) {
   std::rethrow_exception(failure);
  }
 }
}
RfdetrAnalysisProvider::~RfdetrAnalysisProvider() {
 if (!Shutdown()) {
  const auto failure = physical_status();
  std::move(custody_).Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)), failure == runtime::kRuntimeSuccess ? cudaErrorUnknown : static_cast<cudaError_t>(failure));
 }
}
runtime::AnalysisCatalog RfdetrAnalysisProvider::catalog() const noexcept { return impl_->meaning; }
runtime::AnalysisOutputCapacity RfdetrAnalysisProvider::capacity(runtime::AnalysisRegion) const noexcept { return impl_->limits; }
std::shared_ptr<runtime::AnalysisProvider> MakeRfdetrAnalysisProvider(const RfdetrRuntimeBackendOptions& options, float confidence_threshold) {
 auto provider = std::make_shared<RfdetrAnalysisProvider>(options, confidence_threshold);
 provider->Initialize(options);
 return provider;
}
RfdetrAnalysisProvider::ProviderWorkResult RfdetrAnalysisProvider::DoAnalyze(const runtime::AnalysisRequest& request) noexcept {
 try {
  if (request.source.device != impl_->device || request.source.channels != 3U || request.regions.size() > runtime::kMaximumAnalysisRegions || impl_->active_submission.has_value()) {
   return {.identity = request.identity, .terminal = runtime::AnalysisTerminal::InvalidInput};
  }
  for (const auto& annotation : request.annotations)
   if (annotation.keypoint_capacity != capacity(annotation.source_region).joints) return {.identity = request.identity, .terminal = runtime::AnalysisTerminal::InvalidInput};
  c10::cuda::CUDAGuard device_guard{c10::DeviceIndex(impl_->device)};
  c10::cuda::CUDAStreamGuard stream_guard{impl_->cuda_stream()};
  mmltk::frameworks::gpu::ensure_cuda_ok(cudaStreamWaitEvent(impl_->stream, reinterpret_cast<cudaEvent_t>(request.source_ready.event), 0U), "RF-DETR analysis source readiness");
  impl_->active_annotations = request.annotations;
  const std::size_t count = request.regions.size();
  impl_->ensure_regions(count);
  auto input_float = impl_->input_float.narrow(0, 0, static_cast<std::int64_t>(count));
  for (std::size_t index = 0U; index < count; ++index) {
   const runtime::AnalysisRegion& region = request.regions[index];
   const auto* source = reinterpret_cast<const std::uint8_t*>(request.source.pixels.address) + static_cast<std::size_t>(region.y) * request.source.pitch_bytes +
                        static_cast<std::size_t>(region.x) * request.source.channels;
   mmltk::frameworks::gpu::ensure_cuda_ok(static_cast<cudaError_t>(mmltk::backend::imaging::raster::launch_bgr_split_to_planar_float(source, request.source.pitch_bytes, region.width, region.height,
                                           input_float[index].data_ptr<float>(), impl_->resolution, impl_->resolution, reinterpret_cast<std::uintptr_t>(impl_->stream))),
    "RF-DETR analysis preprocessing");
  }
  auto input = impl_->preprocessor->run({.num_images = count, .device_images = input_float.data_ptr<float>()});
  auto event = reinterpret_cast<std::uintptr_t>(impl_->ready);
  if (impl_->native) {
   impl_->native->Run(input, request.annotations, {}, impl_->native->artifacts().config.has_masks(), impl_->confidence_threshold);
   mmltk::frameworks::gpu::ensure_cuda_ok(cudaEventRecord(impl_->ready, impl_->stream), "record native RF-DETR completion");
  } else {
   runtime::RuntimeShape shape{.rank = 4U};
   for (std::size_t axis = 0U; axis < 4U; ++axis) { shape.extents[axis] = input.size(static_cast<std::int64_t>(axis)); }
   const auto element_type = input.scalar_type() == at::kHalf ? runtime::RuntimeElementType::Float16 : runtime::RuntimeElementType::Float32;
   const runtime::RuntimeTensorBuffer buffer{.device_data = input.data_ptr(), .capacity_bytes = input.nbytes(), .shape = shape, .element_type = element_type};
   impl_->active_submission.emplace(impl_->backend->Run(buffer, request.annotations, {}, impl_->backend->has_masks(), impl_->confidence_threshold));
   event = impl_->active_submission->completion_event();
  }
  impl_->preprocessor->record_consumer(impl_->stream);
  return {
   .identity = request.identity,
   .terminal = runtime::AnalysisTerminal::Completed,
   .completed_ns = steady_now_ns(),
   .output_count = request.annotations.size(),
   .completion = {.device = impl_->device, .event = event, .producer_stream = reinterpret_cast<std::uintptr_t>(impl_->stream)}
  };
 } catch (...) { return {.identity = request.identity, .terminal = runtime::AnalysisTerminal::ExecutionFailure, .physical_status = analysis_physical_failure(std::current_exception())}; }
}
runtime::RuntimeStatus RfdetrAnalysisProvider::ObserveCompletion(const runtime::AnalysisCompletion& completion) noexcept {
 if (completion.device != impl_->device || completion.producer_stream != reinterpret_cast<std::uintptr_t>(impl_->stream)) return cudaErrorInvalidResourceHandle;
 try {
  if (impl_->native) {
   if (completion.event != reinterpret_cast<std::uintptr_t>(impl_->ready)) return cudaErrorInvalidResourceHandle;
   if (const auto status = cudaEventSynchronize(impl_->ready); status != cudaSuccess) return status;
  } else {
   if (!impl_->active_submission || completion.event != impl_->active_submission->completion_event()) return cudaErrorInvalidResourceHandle;
   impl_->backend->ReleaseAfterCompletion(std::move(*impl_->active_submission));
   impl_->active_submission.reset();
  }
  impl_->active_annotations = {};
  return runtime::kRuntimeSuccess;
 } catch (const runtime::CudaOperationError& failure) { return failure.status(); } catch (...) {
  return cudaErrorUnknown;
 }
}
runtime::RuntimeStatus RfdetrAnalysisProvider::RetireIssuedWork(const ProviderWorkResult&) noexcept {
 if (const auto status = cudaStreamSynchronize(impl_->stream); status != cudaSuccess) return status;
 if (impl_->active_submission) {
  try {
   impl_->backend->ReleaseAfterCompletion(std::move(*impl_->active_submission));
  } catch (const runtime::CudaOperationError& failure) { return failure.status(); } catch (...) {
   return cudaErrorUnknown;
  }
  impl_->active_submission.reset();
 }
 impl_->ClearCounts();
 return runtime::kRuntimeSuccess;
}
runtime::RuntimeStatus RfdetrAnalysisProvider::DoShutdown() noexcept {
 // Restore the caller's device even when a partial native initialization has
 // already unwound its LibTorch stream guard.
 cudaError_t reported = cudaSuccess;
 frameworks::gpu::CudaDeviceScope device(frameworks::gpu::CudaDeviceOwner{impl_->device, &reported, [](void* context, cudaError_t status) noexcept {
  auto& first = *static_cast<cudaError_t*>(context);
  if (first == cudaSuccess) first = status;
 }});
 const auto operation = device ? static_cast<cudaError_t>(impl_->Close()) : device.status();
 const auto status = device.FinalizeStatus(operation);
 return status == cudaSuccess ? reported : status;
}
}  // namespace mmltk::backend::models::rfdetr
