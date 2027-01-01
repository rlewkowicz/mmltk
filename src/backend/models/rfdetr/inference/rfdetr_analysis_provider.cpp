// CLEANUP-IGNORE: This module implementation owns its concrete CUDA and provider dependencies.
module;
#include <c10/cuda/CUDAGuard.h>
#include <c10/cuda/CUDAStream.h>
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
#include "backend/imaging/raster/image_operations.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "backend/models/rfdetr/core/gpu_batch_preprocessor.h"
#include "backend/models/rfdetr/core/artifact_publication.h"
#include "backend/models/rfdetr/core/class_artifact.h"
#include "backend/models/rfdetr/core/postprocess.h"
#include "analysis/analysis_input.h"
#include "runtime/native_inference_lane.h"
#include "prediction/prediction_count.h"
#include "runtime/runtime_input.h"
#include "backend/models/rfdetr/contract/artifacts.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/ml/runtime/analysis_activity.h"
#include "backend/ml/runtime/analysis_capture.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/detector_execution.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "frameworks/gpu/cuda/cuda_device_scope.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
module mmltk.backend.models.rfdetr.inference.analysis_provider;
import mmltk.backend.models.rfdetr.inference.runtime_backend;

namespace mmltk::backend::models::rfdetr {
/// Analysis provider, result storage and execution interfaces used by RF-DETR.
namespace runtime = mmltk::backend::ml::runtime;

/// Adapts native and deployed RF-DETR lanes to asynchronous region analysis.
class RfdetrAnalysisProvider final : public runtime::AnalysisProvider {
public:
  /// Requires a valid stream, a nonnegative CUDA ordinal and a confidence threshold in the
  /// inclusive range from zero to one.
  explicit RfdetrAnalysisProvider(const RfdetrRuntimeBackendOptions& options,
                                  float confidence_threshold);
  /// Shuts down provider work before releasing its resource owners.
  ~RfdetrAnalysisProvider() override;
  /// Loads the selected provider or initializes a lane from an existing provider.
  void Initialize(const RfdetrRuntimeBackendOptions&,
                  const RfdetrAnalysisProvider* parent = nullptr);
  /// Returns a provider on another stream only for a primed single-image profile.
  [[nodiscard]] std::shared_ptr<runtime::AnalysisProvider> MakeLane(runtime::BorrowedCommandStream,
                                                                    std::stop_token) const override;
  /// Revalidates the installed execution sources with cancellation support.
  void VerifyAdmission(std::stop_token) const override;
  /// Indicates successful preparation for the supported fixed execution profile.
  [[nodiscard]] bool primed() const noexcept override;
  /// Borrows a single-image input with normalization parameters, returning empty for a null stream,
  /// active runtime submission or incompatible workspace.
  [[nodiscard]] runtime::AnalysisInput AcquireInput(std::uintptr_t) override;
  /// Requests reusable runtime analysis capture and reports refusal for unsupported native or
  /// unprimed execution.
  [[nodiscard]] runtime::CapturedAnalysis Capture(const runtime::AnalysisInput&,
                                                  runtime::AnalysisAnnotationStorage) override;
  /// Returns the class interpretation attached to analysis results.
  [[nodiscard]] runtime::AnalysisCatalog catalog() const noexcept override;
  /// Returns the same admitted model limits for every source region.
  [[nodiscard]] runtime::AnalysisOutputCapacity capacity(
      runtime::AnalysisRegion) const noexcept override;

protected:
  /// Prepares requested regions, submits inference and reports completion or failure without
  /// throwing.
  [[nodiscard]] ProviderWorkResult DoAnalyze(
      const runtime::AnalysisRequest& request) noexcept override;
  /// Checks the completion device, stream and backend receipt before releasing pending work.
  [[nodiscard]] runtime::RuntimeStatus ObserveCompletion(
      const runtime::AnalysisCompletion& completion) noexcept override;
  /// Synchronizes the execution stream before releasing a pending submission after interrupted
  /// work.
  runtime::RuntimeStatus RetireIssuedWork(const ProviderWorkResult&) noexcept override;
  /// Closes the provider on its selected device and reports settlement or device restoration
  /// failure.
  runtime::RuntimeStatus DoShutdown() noexcept override;

private:
  struct Impl;
  /// Reserved lifetime transfer for provider state that cannot retire safely.
  frameworks::gpu::ReservedCudaRetirement retirement_;
  /// Shared implementation retaining execution resources across pending analysis.
  std::shared_ptr<Impl> impl_;
};

namespace {
/// Reads monotonic nanoseconds for detector timing.
[[nodiscard]] std::uint64_t steady_now_ns() noexcept {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}
}  // namespace

/// Holds one provider's execution path, input workspace and pending result lifetimes.
struct RfdetrAnalysisProvider::Impl final {
  /// Detector execution timing recorded for analysis work.
  runtime::DetectorExecution detector{};

  /// Checks device, stream and confidence range before recording the execution options.
  explicit Impl(const RfdetrRuntimeLaneOptions& options, float threshold)
      : confidence_threshold(threshold),
        device(options.device),
        stream(reinterpret_cast<cudaStream_t>(options.command_stream.native_handle)),
        retained_count_slots(options.retained_count_slots) {
    if (!(threshold >= 0.0F && threshold <= 1.0F) || !options.command_stream || device < 0)
      throw std::invalid_argument("RF-DETR analysis lane options are invalid");
  }

  /// Resolves native or runtime execution, prepares output limits and primes supported static
  /// profiles.
  void Initialize(const RfdetrRuntimeBackendOptions& request, const Impl* parent) {
    const auto& options = request.lane;
    if (parent) {
      backend = parent->backend->MakeLane(
          options.command_stream, PredictionCountStorage::MakeRetirement(retained_count_slots),
          options.stop);
    } else {
      auto artifact = request.Resolve();
      if (artifact.kind == InferenceArtifactKind::Weights) {
        native_selection = std::move(artifact.selection);
        native_selection.BindSuppliedSelection(
            artifact.path, request.artifacts.class_layout_path, options.stop,
            "checkpoint admission does not match selected artifact");
        native = std::make_unique<NativeInferenceLane>(
            device, options.command_stream, options.retirement, options.registered_host_operations,
            native_selection.proof);
        c10::cuda::CUDAGuard guard{static_cast<c10::DeviceIndex>(device)};
        c10::cuda::CUDAStreamGuard stream_guard{cuda_stream()};
        native->Initialize(artifact.path, request.artifacts,
                           {.maximum_detections = options.maximum_detections,
                            .batch_size = 1,
                            .compilation_mode = CompilationMode::kSelective,
                            .precision = options.native_precision,
                            .selection_method = options.selection_method},
                           options.stop);
        native_selection.proof = native->class_artifact();
        resolution = static_cast<std::uint32_t>(native->artifacts().config.resolution);
        input_format = analysis_input_format(native->input_type());
        limits = native->analysis_capacity();
        mmltk::frameworks::gpu::ensure_cuda_ok(
            cudaEventCreateWithFlags(&ready, cudaEventDisableTiming),
            "create native RF-DETR completion");
      } else {
        backend = install_rfdetr_runtime_backend(artifact, request.artifacts, options);
      }
    }
    if (backend) {
      resolution = backend->static_resolution();
      limits = backend->analysis_capacity();
      const auto type = backend->input_element_type();
      if (!resolution || (type != runtime::RuntimeElementType::Float16 &&
                          type != runtime::RuntimeElementType::Float32))
        throw std::invalid_argument("RF-DETR analysis requires a static float runtime lane");
      input_format = analysis_input_format(torch_type(type));
    }
    c10::cuda::CUDAStreamGuard input_guard{cuda_stream()};
    const auto batch = priming_batch();
    ensure_regions(batch ? batch : 1);
    if (batch) {
      if (options.stop.stop_requested())
        throw ArtifactPublicationCancelled{};
      auto input = preprocessor->acquire_output(batch, stream);
      mmltk::frameworks::gpu::ensure_cuda_ok(
          cudaMemsetAsync(input.data_ptr(), 0, input.nbytes(), stream),
          "initialize private RF-DETR warm input");
      active_submission.emplace(backend->Prime(input_buffer(input)));
      preprocessor->record_consumer(stream);
      backend->ReleaseAfterCompletion(active_submission);
      primed = true;
    }
    if (parent) {
      meaning = parent->meaning;
    } else {
      const auto& layout = native ? native->class_layout() : backend->class_layout();
      const auto& admission = native ? native->class_artifact() : backend->class_artifact();
      meaning = {layout->catalog(), layout->domain(),
                 static_cast<std::uint32_t>(layout->output_width())};
      if (admission)
        meaning.artifact =
            std::make_shared<const runtime::AnalysisArtifact>(runtime::AnalysisArtifact{
              admission->artifact_path(), admission->file(), admission->companion_digest(),
              admission->descriptor_digest()});
    }
  }

  /// Returns a fixed compatible image batch or zero when profile geometry or outputs prevent
  /// priming.
  [[nodiscard]] std::int64_t priming_batch() const noexcept {
    if (!backend)
      return 0;
    const auto& model = backend->model_info();
    if (!model.input_profile)
      return 0;
    const auto& shape = model.input_profile->minimum;
    const auto batch = shape.extents[0];
    if (shape != model.input_profile->maximum ||
        shape != runtime::RuntimeShape{4, {batch, 3, resolution, resolution}} || batch <= 0 ||
        batch > static_cast<std::int64_t>(runtime::kMaximumAnalysisRegions))
      return 0;
    for (const auto& head : std::span(model.outputs).first(model.output_count)) {
      if (head.shape.extents[0] != -1 && head.shape.extents[0] != batch)
        return 0;
    }
    return batch;
  }

  /// Synchronizes work and closes active execution owners before releasing the event and
  /// preprocessing state.
  runtime::RuntimeStatus Close() noexcept {
    if (const auto status = cudaStreamSynchronize(stream); status != cudaSuccess)
      return status;
    if (native) {
      if (const auto status = native->Close(); status != runtime::kRuntimeSuccess)
        return status;
    }
    if (backend) {
      if (const auto status = backend->Close(); status != runtime::kRuntimeSuccess)
        return status;
    }
    if (ready) {
      if (const auto status = cudaEventDestroy(ready); status != cudaSuccess)
        return status;
    }
    ready = {};
    native.reset();
    active_submission.reset();
    ClearCounts();
    preprocessor.reset();
    backend.reset();
    return runtime::kRuntimeSuccess;
  }

  /// Grows preprocessing capacity to fit the requested number of regions.
  void ensure_regions(std::int64_t count) {
    if (!preprocessor || count > preprocessor->batch_capacity())
      preprocessor = std::make_unique<GpuBatchPreprocessor>(count, resolution, resolution, device,
                                                            input_format.storage);
  }

  /// Returns the Torch view of the borrowed stream or the selected device's default stream.
  [[nodiscard]] c10::cuda::CUDAStream cuda_stream() const {
    const auto index = c10::DeviceIndex(device);
    return stream ? c10::cuda::getStreamFromExternal(stream, index)
                  : c10::cuda::getDefaultCUDAStream(index);
  }

  /// Installed deployed model lane when using runtime execution.
  std::shared_ptr<RfdetrRuntimeBackend> backend;
  /// Native weight execution path when selected.
  std::unique_ptr<NativeInferenceLane> native;
  /// CUDA event identifying native analysis completion.
  cudaEvent_t ready{};
  /// Class catalog and label domain exposed to receivers.
  runtime::AnalysisCatalog meaning;
  /// Admitted detection and optional head capacity.
  runtime::AnalysisOutputCapacity limits;
  /// Paired input storage type and normalization writer.
  AnalysisInputFormat input_format = analysis_input_format(at::kFloat);
  /// Records successful execution priming.
  bool primed{};
  /// Reusable device input preparation for region batches.
  std::unique_ptr<GpuBatchPreprocessor> preprocessor;
  /// Retains the current runtime receipt until completion is observed.
  std::optional<runtime::RuntimeSubmission> active_submission;
  /// Borrows result descriptors whose pending counts require settlement or reset.
  std::span<runtime::AnalysisAnnotationStorage> active_annotations;

  /// Resets pending scalar views and optional product flags before dropping borrowed descriptors.
  void ClearCounts() noexcept {
    for (auto& annotation : active_annotations) {
      annotation.count.Reset();
      annotation.proposals_available = false;
      annotation.masks_available = false;
      annotation.keypoints_available = false;
    }
    active_annotations = {};
  }

  /// Source evidence retained to verify the native model.
  ArtifactEvidence native_selection;
  /// Minimum score requested for analysis results.
  float confidence_threshold = 0.0F;
  /// Square model input size in pixels.
  std::uint32_t resolution = 0U;
  /// CUDA ordinal owning provider work.
  std::int32_t device = -1;
  /// Stream used for preprocessing, execution and final settlement.
  cudaStream_t stream = nullptr;
  /// Expected number of independently retained result graphs used to size retirement storage.
  const std::size_t retained_count_slots;
};

RfdetrAnalysisProvider::RfdetrAnalysisProvider(const RfdetrRuntimeBackendOptions& options,
                                               float confidence_threshold)
    : impl_(std::make_shared<Impl>(options.lane, confidence_threshold)) {
}

void RfdetrAnalysisProvider::VerifyAdmission(std::stop_token stop) const {
  if (impl_->backend)
    impl_->backend->RequireSourcesUnchanged(stop);
  else
    impl_->native_selection.RequireUnchanged(stop);
}

bool RfdetrAnalysisProvider::primed() const noexcept {
  return impl_->primed;
}

std::shared_ptr<runtime::AnalysisProvider> RfdetrAnalysisProvider::MakeLane(
    runtime::BorrowedCommandStream stream, std::stop_token stop) const {
  if (!impl_->primed || impl_->priming_batch() != 1)
    return {};
  RfdetrRuntimeBackendOptions options{
    .lane = {.device = impl_->device,
             .command_stream = stream,
             .stop = stop,
             .retained_count_slots = impl_->retained_count_slots}};
  auto provider = std::make_shared<RfdetrAnalysisProvider>(options, impl_->confidence_threshold);
  provider->Initialize(options, this);
  return provider;
}

void RfdetrAnalysisProvider::Initialize(const RfdetrRuntimeBackendOptions& options,
                                        const RfdetrAnalysisProvider* parent) {
  try {
    impl_->Initialize(options, parent ? parent->impl_.get() : nullptr);
    VerifyAdmission(options.lane.stop);
  } catch (...) {
    const auto failure = std::current_exception();
    if (const auto status = rfdetr_physical_failure(failure); status != runtime::kRuntimeSuccess) {
      FailInitialization(status);
    } else if (Shutdown()) {
      std::rethrow_exception(failure);
    }
  }
}

RfdetrAnalysisProvider::~RfdetrAnalysisProvider() {
  if (!Shutdown()) {
    const auto failure = physical_status();
    std::move(retirement_.lease)
        .Install(frameworks::gpu::TerminalCudaCustody::Share(std::move(impl_)),
                 failure == runtime::kRuntimeSuccess ? cudaErrorUnknown
                                                     : static_cast<cudaError_t>(failure));
  }
}

runtime::AnalysisInput RfdetrAnalysisProvider::AcquireInput(std::uintptr_t stream) {
  if (!stream || impl_->active_submission || !impl_->preprocessor ||
      impl_->preprocessor->batch_capacity() != 1)
    return {};
  const auto input = impl_->preprocessor->acquire_output(1, reinterpret_cast<cudaStream_t>(stream));
  runtime::AnalysisInput binding{.tensor = input_buffer(input)};
  std::ranges::copy(kModelRgbMean, binding.mean.begin());
  std::ranges::copy(kModelRgbStd, binding.stddev.begin());
  return binding;
}

runtime::CapturedAnalysis RfdetrAnalysisProvider::Capture(
    const runtime::AnalysisInput& input, runtime::AnalysisAnnotationStorage output) {
  if (!impl_->backend)
    return {.refusal = "Native inference uses stream execution"};
  if (!impl_->primed)
    return {.refusal = "TensorRT requires a static one-image profile"};
  c10::cuda::CUDAGuard device_guard{c10::DeviceIndex(impl_->device)};
  c10::cuda::CUDAStreamGuard stream_guard{impl_->cuda_stream()};
  return impl_->backend->Capture(input.tensor, std::move(output), impl_->confidence_threshold);
}

runtime::AnalysisCatalog RfdetrAnalysisProvider::catalog() const noexcept {
  return impl_->meaning;
}

runtime::AnalysisOutputCapacity RfdetrAnalysisProvider::capacity(
    runtime::AnalysisRegion) const noexcept {
  return impl_->limits;
}

std::shared_ptr<runtime::AnalysisProvider> MakeRfdetrAnalysisProvider(
    const RfdetrRuntimeBackendOptions& options, float confidence_threshold) {
  auto provider = std::make_shared<RfdetrAnalysisProvider>(options, confidence_threshold);
  provider->Initialize(options);
  return provider;
}

RfdetrAnalysisProvider::ProviderWorkResult RfdetrAnalysisProvider::DoAnalyze(
    const runtime::AnalysisRequest& request) noexcept {
  try {
    if (request.source.device != impl_->device || request.source.channels != 3U ||
        request.regions.size() > runtime::kMaximumAnalysisRegions ||
        impl_->active_submission.has_value()) {
      return {.identity = request.identity, .terminal = runtime::AnalysisTerminal::InvalidInput};
    }
    for (const auto& annotation : request.annotations)
      if (annotation.keypoint_capacity != capacity(annotation.source_region).joints)
        return {.identity = request.identity, .terminal = runtime::AnalysisTerminal::InvalidInput};
    c10::cuda::CUDAGuard device_guard{c10::DeviceIndex(impl_->device)};
    c10::cuda::CUDAStreamGuard stream_guard{impl_->cuda_stream()};
    mmltk::frameworks::gpu::ensure_cuda_ok(
        cudaStreamWaitEvent(impl_->stream,
                            reinterpret_cast<cudaEvent_t>(request.source_ready.event), 0U),
        "RF-DETR analysis source readiness");
    impl_->active_annotations = request.annotations;
    const std::size_t count = request.regions.size();
    if (impl_->backend) {
      const auto model_batch = impl_->backend->model_info().input.shape.extents[0];
      if (model_batch > 0 && static_cast<std::size_t>(model_batch) != count)
        throw std::invalid_argument("RF-DETR analysis batch does not match the model input");
    }
    const auto batch = static_cast<std::int64_t>(count);
    impl_->ensure_regions(batch);
    auto input = impl_->preprocessor->acquire_output(batch, impl_->stream);
    if (request.prepared_input) {
      if (request.prepared_input != input.data_ptr() || count != 1)
        throw std::invalid_argument("Live input binding changed");
      if (auto* activity = runtime::AnalysisActivity::current)
        ++activity->prepared_bindings;
    } else {
      auto* destination = static_cast<std::byte*>(input.data_ptr());
      const auto image_bytes = input.nbytes() / count;
      /// Raster conversion operations used for region preparation.
      namespace raster = mmltk::backend::imaging::raster;
      const auto raster_stream = impl_->stream ? impl_->stream : cudaStreamLegacy;
      /// Stored source channel order derived from the requested component mapping.
      using Order = mmltk::frameworks::gpu::SourceChannels;
      const auto red =
          request.source.component(request.source.requested_order == Order::Rgb ? 0U : 2U);
      const auto stored = red == 0U ? Order::Rgb : Order::Bgr;
      for (std::size_t index = 0U; index < count; ++index) {
        const runtime::AnalysisRegion& region = request.regions[index];
        const auto* source = reinterpret_cast<const std::uint8_t*>(request.source.pixels.address) +
                             static_cast<std::size_t>(region.y) * request.source.pitch_bytes +
                             static_cast<std::size_t>(region.x) * request.source.channels;
        mmltk::frameworks::gpu::ensure_cuda_ok(
            static_cast<cudaError_t>(raster::launch_bgr_to_normalized_planar_rgb(
                source, request.source.pitch_bytes, region.width, region.height,
                destination + index * image_bytes, impl_->resolution, impl_->resolution,
                impl_->input_format.writer, {kModelRgbMean, kModelRgbStd},
                reinterpret_cast<std::uintptr_t>(raster_stream), stored)),
            "RF-DETR analysis preprocessing");
        if (auto* activity = runtime::AnalysisActivity::current)
          ++activity->input_writes;
      }
    }
    auto event = reinterpret_cast<std::uintptr_t>(impl_->ready);
    impl_->detector = {};
    auto* timing = request.measure_detector ? &impl_->detector : nullptr;
    if (impl_->native) {
      impl_->native->Run(input, request.annotations, {},
                         impl_->native->artifacts().config.has_masks(), impl_->confidence_threshold,
                         timing);
      mmltk::frameworks::gpu::ensure_cuda_ok(cudaEventRecord(impl_->ready, impl_->stream),
                                             "record native RF-DETR completion");
    } else {
      impl_->active_submission.emplace(impl_->backend->Run(input_buffer(input), request.annotations,
                                                           {}, impl_->backend->has_masks(),
                                                           impl_->confidence_threshold, timing));
      event = impl_->active_submission->completion_event();
    }
    impl_->preprocessor->record_consumer(impl_->stream);
    return {.identity = request.identity,
            .terminal = runtime::AnalysisTerminal::Completed,
            .completed_ns = steady_now_ns(),
            .output_count = request.annotations.size(),
            .completion = {.device = impl_->device,
                           .event = event,
                           .producer_stream = reinterpret_cast<std::uintptr_t>(impl_->stream)},
            .detector = timing};
  } catch (...) {
    return {.identity = request.identity,
            .terminal = runtime::AnalysisTerminal::ExecutionFailure,
            .physical_status = rfdetr_physical_failure(std::current_exception())};
  }
}

runtime::RuntimeStatus RfdetrAnalysisProvider::ObserveCompletion(
    const runtime::AnalysisCompletion& completion) noexcept {
  if (completion.device != impl_->device ||
      completion.producer_stream != reinterpret_cast<std::uintptr_t>(impl_->stream))
    return cudaErrorInvalidResourceHandle;
  try {
    if (impl_->native) {
      if (completion.event != reinterpret_cast<std::uintptr_t>(impl_->ready))
        return cudaErrorInvalidResourceHandle;
      if (const auto status = cudaEventSynchronize(impl_->ready); status != cudaSuccess)
        return status;
    } else {
      if (!impl_->active_submission ||
          completion.event != impl_->active_submission->completion_event())
        return cudaErrorInvalidResourceHandle;
      impl_->backend->ReleaseAfterCompletion(impl_->active_submission);
    }
    impl_->active_annotations = {};
    return runtime::kRuntimeSuccess;
  } catch (const runtime::CudaOperationError& failure) {
    return failure.status();
  } catch (...) {
    return cudaErrorUnknown;
  }
}

runtime::RuntimeStatus RfdetrAnalysisProvider::RetireIssuedWork(
    const ProviderWorkResult&) noexcept {
  if (const auto status = cudaStreamSynchronize(impl_->stream); status != cudaSuccess)
    return status;
  if (impl_->active_submission) {
    try {
      impl_->backend->ReleaseAfterCompletion(impl_->active_submission);
    } catch (const runtime::CudaOperationError& failure) {
      return failure.status();
    } catch (...) {
      return cudaErrorUnknown;
    }
  }
  impl_->ClearCounts();
  return runtime::kRuntimeSuccess;
}

runtime::RuntimeStatus RfdetrAnalysisProvider::DoShutdown() noexcept {
  // Restore the caller's device even when a partial native initialization has
  // already unwound its LibTorch stream guard.
  cudaError_t reported = cudaSuccess;
  frameworks::gpu::CudaDeviceScope device(frameworks::gpu::CudaDeviceOwner{
    impl_->device, &reported, [](void* context, cudaError_t status) noexcept {
      auto& first = *static_cast<cudaError_t*>(context);
      if (first == cudaSuccess)
        first = status;
    }});
  const auto operation = device ? static_cast<cudaError_t>(impl_->Close()) : device.status();
  const auto status = device.FinalizeStatus(operation);
  return status == cudaSuccess ? reported : status;
}
}  // namespace mmltk::backend::models::rfdetr
