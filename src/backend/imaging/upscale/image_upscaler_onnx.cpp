module;
#include <cuda_runtime.h>
#include <onnxruntime_cxx_api.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <charconv>
#include <cstdlib>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#include "detail/image_upscaler_cuda.h"
#include "detail/image_upscaler_request_tile.h"
#include "shiftlut/shiftlut_model_format.h"
#include "shiftlut/shiftlut_onnx_ops.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/onnx_environment.h"
#include "backend/ml/runtime/onnx_cuda_session.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/image/image_failure.h"
#include "upscale_execution.h"
#include "upscale_geometry.h"
module mmltk.backend.imaging.upscale.image_upscaler;
import mmltk.common.logging.mmltk_logging;
#include "detail/image_upscaler_internal.h"

namespace mmltk::backend::imaging::upscale {
/// Report CUDA setup and submission failures through the shared GPU exception path.
using mmltk::frameworks::gpu::ensure_cuda_ok;

namespace {
static_assert(kUpscalerRgbChannels == shiftlut::kRgbChannels);
static_assert(kImageUpscalerOutputScale == shiftlut::kScale);
static_assert(UpscalerInputTile::extent <= shiftlut::kMaximumTileExtent);

/// Require a rank-four tensor whose fixed axes match the expected tile and accept dynamic axes.
void validate_shape(const std::vector<std::int64_t>& actual, const UpscalerTileShape& expected,
                    const std::string& context) {
  if (actual.size() != expected.size()) {
    throw std::runtime_error(context + " must be a rank-four NCHW tensor");
  }
  if (!tile_axes_match(actual, expected)) {
    throw std::runtime_error(context + " does not support the fixed upscaler tile shape");
  }
}

/// Manage an ONNX CUDA session with fixed tile bindings, stream fences and optional graph capture.
class OnnxImageUpscalerRuntime final
    : public TiledImageUpscalerRuntimeAdapter<OnnxImageUpscalerRuntime,
                                              ImageUpscalerBackend::OnnxRuntime> {
public:
  /// Report replay readiness when graphs remain enabled after at least three successful inference
  /// submissions.
  [[nodiscard]] bool graph_replay() const noexcept override {
    return graph_enabled_ && inference_runs_ >= 3U;
  }

  /// Retain the model path, device policy and ONNX environment ahead of activation.
  OnnxImageUpscalerRuntime(const ImageUpscalerDescriptor& descriptor,
                           const std::filesystem::path& model_path, const int device_id,
                           const ImageUpscalerExecutionCheckpoint& checkpoint)
      : TiledImageUpscalerRuntimeAdapter(descriptor, device_id, checkpoint),
        environment_(ORT_LOGGING_LEVEL_ERROR, "mmltk_backend_imaging_upscale"),
        model_path_(model_path) {}

  /// Create CUDA fences and validate a session, retrying graph-ineligible construction once before
  /// installing resident tensor bindings.
  ImageUpscalerOutcome ActivateBackend(ImageUpscalerCurrent current) {
    // CLEANUP-IGNORE: ONNX and TensorRT activation share only cancellation and descriptor access; each backend owns different admission, runtime, and failure paths.
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    const auto& descriptor = this->descriptor();
    const auto device_id = this->device_id();
    bool diagnostics_enabled = false;
    mmltk::common::logging::trace([&](auto&) { diagnostics_enabled = true; });
    std::size_t free_before = 0U;
    std::size_t total_before = 0U;
    if (diagnostics_enabled) {
      (void)cudaMemGetInfo(&free_before, &total_before);
    }
    ensure_cuda_ok(cudaSetDevice(device_id), "cudaSetDevice for ONNX Image upscaler");
    ensure_cuda_ok(cudaStreamCreateWithFlags(&stream_, cudaStreamNonBlocking),
                   "cudaStreamCreate for ONNX Image upscaler");
    Checkpoint(ImageUpscalerExecutionStage::StreamCreated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    ensure_cuda_ok(cudaEventCreateWithFlags(&source_ready_, cudaEventDisableTiming),
                   "cudaEventCreate for ONNX upscaler source");
    Checkpoint(ImageUpscalerExecutionStage::EventCreated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    ensure_cuda_ok(cudaEventCreateWithFlags(&completion_, cudaEventDisableTiming),
                   "cudaEventCreate for ONNX upscaler completion");
    Checkpoint(ImageUpscalerExecutionStage::EventCreated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    const char* reference = std::getenv("MMLTK_UPSCALE_ONNX_REFERENCE");
    const bool reference_run = reference != nullptr && std::string_view(reference) == "1";
    graph_enabled_ = !reference_run;
    try {
      create_session(graph_enabled_);
    } catch (const Ort::Exception& error) {
      const std::string_view detail{error.what()};
      if (!graph_enabled_ || !graph_ineligible(detail))
        throw;
      // ORT validates complete CUDA partitioning/control-flow eligibility at
      // session construction. Rebuild once without capture for that model.
      graph_enabled_ = false;
      mmltk::common::logging::trace([&](auto& logger) {
        logger.trace("event=image_upscaler_onnx_graph_unavailable device={} model={} detail={}",
                     device_id, descriptor.label, error.what());
      });
      if (!current())
        return ImageUpscalerOutcome::Cancelled;
      create_session(false);
    }
    if (!reference_run)
      ml::runtime::configure_onnx_async_run(run_options_);
    validate_model();
    Checkpoint(ImageUpscalerExecutionStage::ContextCreated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    input_.ensure(UpscalerInputTile::elements, "cudaMalloc for ONNX upscaler FP32 input");
    Checkpoint(ImageUpscalerExecutionStage::BuffersAllocated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    output_.ensure(UpscalerOutputTile::elements, "cudaMalloc for ONNX upscaler output");
    Checkpoint(ImageUpscalerExecutionStage::BuffersAllocated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    device_memory_ =
        std::make_unique<Ort::MemoryInfo>("Cuda", OrtArenaAllocator, device_id, OrtMemTypeDefault);
    input_value_ = std::make_unique<Ort::Value>(Ort::Value::CreateTensor<float>(
        *device_memory_, input_.data(), UpscalerInputTile::elements,
        UpscalerInputTile::shape.data(), UpscalerInputTile::shape.size()));
    output_value_ = std::make_unique<Ort::Value>(Ort::Value::CreateTensor<float>(
        *device_memory_, output_.data(), UpscalerOutputTile::elements,
        UpscalerOutputTile::shape.data(), UpscalerOutputTile::shape.size()));
    bind_tensors();
    // All activation-owned objects are installed. Withdrawal here is
    // handled by the resident execution path, not partial cleanup.
    Checkpoint(ImageUpscalerExecutionStage::BindingsReady);
    mmltk::common::logging::trace([&](auto& logger) {
      std::size_t free_after = 0U;
      std::size_t total_after = 0U;
      (void)cudaMemGetInfo(&free_after, &total_after);
      logger.trace(
          "event=image_upscaler_onnx_runtime_allocated device={} model={} model_sha256={} tf32={} "
          "input_buffer_bytes={} output_buffer_bytes={} input_buffer={} output_buffer={} graph={} "
          "free_before_bytes={} "
          "free_after_bytes={} "
          "total_device_bytes={} observed_device_allocation_bytes={}",
          device_id, descriptor.label, descriptor.sha256, descriptor.allow_tf32,
          UpscalerInputTile::bytes, UpscalerOutputTile::bytes,
          reinterpret_cast<std::uintptr_t>(input_.data()),
          reinterpret_cast<std::uintptr_t>(output_.data()), graph_enabled_, free_before, free_after,
          total_after != 0U ? total_after : total_before,
          free_before > free_after ? free_before - free_after : 0U);
    });
    return ImageUpscalerOutcome::Completed;
  }

  /// Terminate if explicit shutdown left provider handles, bindings or CUDA resources alive.
  ~OnnxImageUpscalerRuntime() override {
    if (stream_ != nullptr || source_ready_ != nullptr || completion_ != nullptr ||
        abandoned_capture_ != nullptr || session_ || binding_ || input_value_ || output_value_ ||
        device_memory_)
      std::terminate();
  }

private:
  friend class TiledImageUpscalerRuntimeAdapter<OnnxImageUpscalerRuntime,
                                                ImageUpscalerBackend::OnnxRuntime>;

  /// Configure the CUDA provider on the runtime stream, registering lookup operators for ShiftLUT.
  void create_session(const bool graph) {
    Ort::SessionOptions options;
    if (descriptor().kind == ImageUpscalerKind::ShiftLUT)
      shiftlut_operators_.Register(options);
    ml::runtime::configure_onnx_cuda_session(options, device_id(), stream_, descriptor().allow_tf32,
                                             graph);
    session_ =
        std::make_unique<Ort::Session>(environment_.get(), model_path_.string().c_str(), options);
  }

  /// Install a new session binding only after both named device tensors bind successfully.
  void bind_tensors() {
    auto binding = std::make_unique<Ort::IoBinding>(*session_);
    binding->BindInput(descriptor().input_name, *input_value_);
    binding->BindOutput(descriptor().output_name, *output_value_);
    binding_ = std::move(binding);
  }

  /// Recognize provider messages that reject CUDA graph eligibility during session construction.
  [[nodiscard]] static bool graph_ineligible(const std::string_view detail) noexcept {
    return detail.find("graph capture feature") != std::string_view::npos ||
           detail.find("CUDA Graph feature") != std::string_view::npos;
  }

  /// Recognize initial graph capture restrictions without classifying memory exhaustion or
  /// unrelated CUDA faults as retryable.
  [[nodiscard]] static bool first_capture_rejected(const std::string_view detail) noexcept {
    if (graph_ineligible(detail) ||
        detail.find("CUDAGraph::CaptureEnd: graph_ is NULL") != std::string_view::npos ||
        (detail.find("Graph capture did not complete after ") != std::string_view::npos &&
         detail.find(" internal runs for CUDAExecutionProvider") != std::string_view::npos))
      return true;
    // ORT 1.27.1 CudaCall emits the numeric CUDA status before its expression.
    // Decode only capture restrictions, never OOM or arbitrary CUDA failures.
    constexpr std::string_view prefix = "CUDA failure ";
    const auto start = detail.find(prefix);
    if (start == std::string_view::npos)
      return false;
    const auto code_text = detail.substr(start + prefix.size());
    int code = 0;
    const auto parsed =
        std::from_chars(code_text.data(), code_text.data() + code_text.size(), code);
    if (parsed.ec != std::errc{} || parsed.ptr == code_text.data() + code_text.size() ||
        *parsed.ptr != ':')
      return false;
    switch (static_cast<cudaError_t>(code)) {
      case cudaErrorStreamCaptureUnsupported:
      case cudaErrorStreamCaptureInvalidated:
      case cudaErrorStreamCaptureMerge:
      case cudaErrorStreamCaptureUnmatched:
      case cudaErrorStreamCaptureUnjoined:
      case cudaErrorStreamCaptureIsolation:
      case cudaErrorStreamCaptureImplicit:
      case cudaErrorStreamCaptureWrongThread:
      case cudaErrorCapturedEvent:
        return true;
      case cudaErrorNotSupported:
        return detail.find("expr=cudaStreamBeginCapture(") != std::string_view::npos ||
               detail.find("expr=cudaGraphInstantiate(") != std::string_view::npos ||
               detail.find("expr=cudaGraphLaunch(") != std::string_view::npos;
      default:
        return false;
    }
  }

  /// End an abandoned capture if necessary and synchronize the provider stream.
  [[nodiscard]] cudaError_t settle_stream() noexcept {
    return settle_upscaler_stream(stream_, abandoned_capture_);
  }

  /// Record provider settlement failures and return the accumulated cleanup status.
  [[nodiscard]] cudaError_t SettleBackend() noexcept {
    cleanup_.Record(settle_stream(), "settle ONNX provider stream");
    return cleanup_.status();
  }

  /// Submit a bound tile, retrying a recognized first capture rejection once without graphs on the
  /// same buffers and stream.
  ImageUpscalerOutcome run_tile(ImageUpscalerCurrent current) {
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    try {
      session_->Run(run_options_, *binding_);
      Checkpoint(ImageUpscalerExecutionStage::WarmSubmitted);
    } catch (const Ort::Exception& error) {
      if (!graph_enabled_ || inference_submitted_ || !first_capture_rejected(error.what()))
        throw;
      ensure_cuda_ok(settle_stream(), "settle rejected ONNX CUDA graph capture");
      if (abandoned_capture_ != nullptr) {
        ensure_cuda_ok(cudaGraphDestroy(abandoned_capture_), "destroy rejected ONNX CUDA graph");
        abandoned_capture_ = nullptr;
      }
      // Only provider-owned state is replaced. The stream, input/output
      // allocations, OrtValues and current tile remain unchanged.
      if (!current())
        return ImageUpscalerOutcome::Cancelled;
      binding_.reset();
      session_.reset();
      graph_enabled_ = false;
      create_session(false);
      validate_model();
      bind_tensors();
      if (!current())
        return ImageUpscalerOutcome::Cancelled;
      mmltk::common::logging::trace([&](auto& logger) {
        logger.trace(
            "event=image_upscaler_onnx_first_capture_fallback device={} model={} detail={}",
            device_id(), descriptor().label, error.what());
      });
      // One ordinary retry; errors here are outside the graph catch path.
      session_->Run(run_options_, *binding_);
    }
    inference_submitted_ = true;
    if (inference_runs_ < 3U)
      ++inference_runs_;
    return ImageUpscalerOutcome::Completed;
  }

  /// Correlate one traced ONNX submission with its eventual GPU completion.
  struct CompletionTiming final {
    /// Whether a callback still owns the timing sample.
    std::atomic_bool pending{false};
    /// Monotonic host timestamp from which enqueue-to-completion latency is measured.
    std::chrono::steady_clock::time_point admitted;
    /// Increasing trace identifier used to correlate submission with completion.
    std::uint64_t sequence = 0U;
    /// CUDA device ordinal included in the completion trace.
    int device = -1;
    /// Borrowed model label used for diagnostic correlation.
    std::string_view model;
    /// Whether the timed request began before any successful inference submission.
    bool first_inference = false;
  };

  /// Reusable diagnostic sample retained until the asynchronous trace callback releases it.
  CompletionTiming timing_;

  /// Log elapsed microseconds in the stream callback and release the timing slot.
  static void CUDART_CB completed(void* data) noexcept {
    auto& timing = *static_cast<CompletionTiming*>(data);
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - timing.admitted)
                             .count();
    mmltk::common::logging::trace([&](auto& logger) {
      logger.trace(
          "event=image_upscaler_onnx_gpu_completed device={} model={} sequence={} "
          "first_inference={} enqueue_to_completion_us={}",
          timing.device, timing.model, timing.sequence, timing.first_inference, elapsed);
    });
    timing.pending.store(false, std::memory_order_release);
  }

  /// Settle the provider before releasing its custom storage, session and tensors, retaining
  /// dependencies when settlement fails.
  [[nodiscard]] cudaError_t ReleaseBackend() noexcept {
    // Session/provider, binding and buffers all remain owned if stream
    // settlement fails; no destructor may race the provider's work.
    if (!cleanup_.Record(settle_stream(), "settle ONNX provider stream"))
      return cleanup_.status();
    if (abandoned_capture_ != nullptr &&
        cleanup_.Record(cudaGraphDestroy(abandoned_capture_), "destroy abandoned ONNX capture"))
      abandoned_capture_ = nullptr;
    if (abandoned_capture_ == nullptr) {
      if (!cleanup_.Record(shiftlut_operators_.Release(), "release resident ShiftLUT storage"))
        return cleanup_.status();
      binding_.reset();
      output_value_.reset();
      input_value_.reset();
      device_memory_.reset();
      session_.reset();
      CleanupCheckpoint(cleanup_, ImageUpscalerExecutionStage::ContextReleased);
      ReleaseBuffers(cleanup_, input_, output_);
    }
    cleanup_.Destroy(completion_, "destroy ONNX completion", checkpoint());
    cleanup_.Destroy(source_ready_, "destroy ONNX source fence", checkpoint());
    cleanup_.Destroy(stream_, "destroy ONNX stream", checkpoint());
    return cleanup_.status();
  }

  /// Require one correctly named float input and output with compatible rank-four tile geometry.
  void validate_model() const {
    if (session_->GetInputCount() != 1U || session_->GetOutputCount() != 1U) {
      throw std::runtime_error(std::string(descriptor().label) +
                               " ONNX model must have exactly one input and one output");
    }
    Ort::AllocatorWithDefaultOptions allocator;
    const auto input_name = session_->GetInputNameAllocated(0U, allocator);
    const auto output_name = session_->GetOutputNameAllocated(0U, allocator);
    if (std::string_view(descriptor().input_name) != input_name.get() ||
        std::string_view(descriptor().output_name) != output_name.get()) {
      throw std::runtime_error(std::string(descriptor().label) +
                               " ONNX tensor names do not match the upscaler contract");
    }
    const auto input_type = session_->GetInputTypeInfo(0U);
    const auto output_type = session_->GetOutputTypeInfo(0U);
    const auto input = input_type.GetTensorTypeAndShapeInfo();
    const auto output = output_type.GetTensorTypeAndShapeInfo();
    if (input.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
        output.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
      throw std::runtime_error(
          std::string(descriptor().label) +
          " ONNX boundary tensor types do not match the FP32 upscaler contract: input=" +
          std::to_string(static_cast<int>(input.GetElementType())) +
          ", output=" + std::to_string(static_cast<int>(output.GetElementType())));
    }
    validate_shape(input.GetShape(), UpscalerInputTile::shape,
                   std::string(descriptor().label) + " ONNX input");
    validate_shape(output.GetShape(), UpscalerOutputTile::shape,
                   std::string(descriptor().label) + " ONNX output");
  }

  /// Order provider work after the consumer's source marker and join completion back into the
  /// consumer stream.
  [[nodiscard]] bool submit_tiles(const ImageUpscalerRequest& request,
                                  const cudaStream_t consumer_stream,
                                  const std::uint32_t restored_width,
                                  const std::uint32_t restored_height) {
    if (!request.current())
      return false;
    ensure_cuda_ok(cudaEventRecord(source_ready_, consumer_stream),
                   "cudaEventRecord for ONNX upscaler source");
    ensure_cuda_ok(cudaStreamWaitEvent(stream_, source_ready_, 0U),
                   "cudaStreamWaitEvent for ONNX upscaler source");
    const bool completed = submit_tiles_after_source(request, restored_width, restored_height);
    ensure_cuda_ok(cudaStreamWaitEvent(consumer_stream, completion_, 0U),
                   "cudaStreamWaitEvent for ONNX upscaler completion");
    return completed;
  }

  /// Reuse one binding for all tiles, adding readiness runs only for graph-enabled warm requests
  /// and recording a fence on cancellation.
  [[nodiscard]] bool submit_tiles_after_source(const ImageUpscalerRequest& request,
                                               const std::uint32_t restored_width,
                                               const std::uint32_t restored_height) {
    bool trace = false;
    mmltk::common::logging::trace([&](auto&) { trace = true; });
    const bool timed = trace && !timing_.pending.exchange(true, std::memory_order_acq_rel);
    if (timed) {
      timing_.admitted = std::chrono::steady_clock::now();
      timing_.device = device_id();
      timing_.model = descriptor().label;
      timing_.first_inference = !inference_submitted_;
      ++timing_.sequence;
    }
    const auto cancel = [&](const char* operation) {
      if (timed)
        timing_.pending.store(false, std::memory_order_release);
      ensure_cuda_ok(cudaEventRecord(completion_, stream_), operation);
      return false;
    };
    // Preparation, inference and stitching reuse one fixed binding on its stream.
    const auto select = [&](std::size_t) {
      return image_upscaler_cuda::TileLane{input_.data(), output_.data(), stream_,
                                           [&] { return run_tile(request.current); }};
    };
    /// Identify the stage at which the tiled ONNX request lost admission.
    using image_upscaler_cuda::TileCancellation;
    const auto tiles = image_upscaler_cuda::submit_request_tiles(
        request, restored_width, restored_height, descriptor(), checkpoint(),
        "launch ONNX upscaler tile preparation", "launch ONNX upscaler tile composition", select);
    if (!tiles)
      switch (tiles.error()) {
        case TileCancellation::BeforePreparation:
          return cancel("complete cancelled ONNX tiles");
        case TileCancellation::Preparation:
          return cancel("complete cancelled ONNX preparation");
        case TileCancellation::Inference:
          return cancel("complete cancelled ONNX inference");
      }
    // The full image is already stitched. Only ONNX's existing capture
    // readiness may need more executions of the last valid fixed binding.
    // Ordinary requests and graph-disabled fallback never receive a tail.
    while (request.purpose == ImageUpscalerPurpose::Warm && graph_enabled_ &&
           inference_runs_ < 3U) {
      if (run_tile(request.current) == ImageUpscalerOutcome::Cancelled || !request.current())
        return cancel("complete cancelled ONNX warm readiness");
    }
    if (timed) {
      const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - timing_.admitted)
                               .count();
      mmltk::common::logging::trace([&](auto& logger) {
        logger.trace(
            "event=image_upscaler_onnx_tiles_submitted device={} model={} sequence={} "
            "first_inference={} graph={} width={} "
            "height={} tiles={} host_enqueue_us={} restored={} restored_bytes={} input={} "
            "output={} binding={}",
            device_id(), descriptor().label, timing_.sequence, timing_.first_inference,
            graph_enabled_, request.crop_width, request.crop_height,
            static_cast<std::uint64_t>(*tiles), elapsed,
            reinterpret_cast<std::uintptr_t>(request.target_pixels),
            request.target_pitch * restored_height, reinterpret_cast<std::uintptr_t>(input_.data()),
            reinterpret_cast<std::uintptr_t>(output_.data()),
            reinterpret_cast<std::uintptr_t>(binding_.get()));
      });
      ensure_cuda_ok(cudaLaunchHostFunc(stream_, completed, &timing_),
                     "enqueue ONNX upscaler completion diagnostic");
    }
    ensure_cuda_ok(cudaEventRecord(completion_, stream_),
                   "cudaEventRecord for ONNX upscaler completion");
    Checkpoint(ImageUpscalerExecutionStage::CompletionRecorded);
    return true;
  }

  /// Retained ONNX environment shared with the active session.
  mmltk::backend::ml::runtime::OnnxEnvironment environment_;
  /// Filesystem path used for initial session construction and graph-disabled retries.
  std::filesystem::path model_path_;
  /// Provider-specific errors from stream settlement and resource release.
  UpscalerCleanup cleanup_;
  /// Nonblocking CUDA stream shared by preprocessing, inference and composition.
  cudaStream_t stream_ = nullptr;
  /// Graph returned while ending a failed capture and retained until destruction succeeds.
  cudaGraph_t abandoned_capture_ = nullptr;
  /// Event recorded on the consumer stream before the session may read its source.
  cudaEvent_t source_ready_ = nullptr;
  /// Event ordering consumer work after queued provider operations.
  cudaEvent_t completion_ = nullptr;
  /// Reusable device float planes bound as the model's input.
  UpscalerFloatBuffer input_;
  /// Reusable enlarged float tile bound as the model's output.
  UpscalerFloatBuffer output_;
  /// Resident CUDA operator domain and lookup-table storage for ShiftLUT sessions.
  shiftlut::Operators shiftlut_operators_;
  /// Per-run options configured for asynchronous provider execution outside reference mode.
  Ort::RunOptions run_options_;
  /// Whether CUDA graph execution remains enabled after eligibility checks and fallback.
  bool graph_enabled_ = false;
  /// Whether any inference succeeded, closing the one-time capture retry window.
  bool inference_submitted_ = false;
  /// Number of successful tile submissions saturated at the three-run readiness threshold.
  std::uint32_t inference_runs_ = 0U;
  /// Owned provider session recreated on eligible first-capture failure.
  std::unique_ptr<Ort::Session> session_;
  /// CUDA memory descriptor used to wrap the reusable device allocations.
  std::unique_ptr<Ort::MemoryInfo> device_memory_;
  /// ONNX tensor view borrowing the fixed input allocation.
  std::unique_ptr<Ort::Value> input_value_;
  /// ONNX tensor view borrowing the enlarged output allocation.
  std::unique_ptr<Ort::Value> output_value_;
  /// Named input and output associations retained across runs of the current session.
  std::unique_ptr<Ort::IoBinding> binding_;
};
}  // namespace

std::shared_ptr<ImageUpscalerRuntime> make_onnx_upscaler_runtime(
    const ImageUpscalerDescriptor& descriptor, const std::filesystem::path& model_path,
    const int device_id, const ImageUpscalerExecutionCheckpoint& checkpoint) {
  return std::make_shared<OnnxImageUpscalerRuntime>(descriptor, model_path, device_id, checkpoint);
}
}  // namespace mmltk::backend::imaging::upscale
