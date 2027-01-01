// CLEANUP-IGNORE: The TensorRT backend declares its own vendor global fragment and imports for this independent module
// implementation.
module;
#include <optional>
#include "backend/ml/runtime/tensorrt_context.h"
#include <cuda_runtime.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <expected>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include "detail/image_upscaler_cuda.h"
#include "detail/image_upscaler_request_tile.h"
#include "backend/ml/runtime/analysis_provider.h"
#include "backend/ml/runtime/backend_factory.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/image/image_failure.h"
#include "upscale_execution.h"
module mmltk.backend.imaging.upscale.image_upscaler;
import mmltk.common.logging.mmltk_logging;
#include "detail/image_upscaler_internal.h"

namespace mmltk::backend::imaging::upscale {
/// Translate CUDA failures during TensorRT activation and tile submission into GPU exceptions.
using mmltk::frameworks::gpu::ensure_cuda_ok;

namespace {
/// Alternate tiles between two independent execution lanes.
constexpr std::size_t kLaneCount = 2U;
/// Use the ML runtime's context to bind float tiles and enqueue inference.
using ml::runtime::TensorRtContext;

/// Own one context, tile buffer pair and CUDA execution sequence for parallel inference.
struct TensorRtTileLane {
  /// Per-lane execution state created from the retained engine during activation.
  std::optional<TensorRtContext> context;
  /// Device float input allocation bound to this lane's context.
  UpscalerFloatBuffer input;
  /// Device allocation for the enlarged RGB output tile.
  UpscalerFloatBuffer output;
  /// Nonblocking stream serializing all work assigned to this lane.
  cudaStream_t stream = nullptr;
  /// Event through which the consumer waits for this lane's final tile.
  cudaEvent_t completion = nullptr;
  /// Capture definition and optional executable specialized to the bound buffers.
  ml::runtime::TensorRtGraph graph;
  /// Whether this request selected the lane, including preparation cancelled before inference.
  bool touched = false;
  /// Begin with no context, stream, graph or marker installed.
  TensorRtTileLane() = default;
  /// Prevent sharing mutable tile resources through copying.
  TensorRtTileLane(const TensorRtTileLane&) = delete;
  /// Keep each lane's context and CUDA handles under exclusive ownership.
  TensorRtTileLane& operator=(const TensorRtTileLane&) = delete;

  /// Terminate if the context, graph, event or stream survives lane shutdown.
  ~TensorRtTileLane() {
    if (context || graph || completion != nullptr || stream != nullptr)
      std::terminate();
  }
};

/// Match rank and all static axes to the fixed tile shape while accepting dynamic dimensions.
[[nodiscard]] bool shape_matches(const ml::runtime::RuntimeShape& actual,
                                 const UpscalerTileShape& expected) {
  return actual.rank == expected.size() && tile_axes_match(actual.active(), expected);
}

/// Run tiled TensorRT inference on alternating streams with independent graph capture per lane.
class TensorRtImageUpscalerRuntime final
    : public TiledImageUpscalerRuntimeAdapter<TensorRtImageUpscalerRuntime,
                                              ImageUpscalerBackend::TensorRt> {
public:
  /// Require every lane to have an instantiated CUDA graph before reporting replay.
  [[nodiscard]] bool graph_replay() const noexcept override {
    return std::ranges::all_of(lanes_,
                               [](const auto& lane) { return lane.graph.executable != nullptr; });
  }

  /// Take engine ownership and reject disallowed providers, absent engines or incompatible float
  /// boundaries.
  TensorRtImageUpscalerRuntime(const ImageUpscalerDescriptor& descriptor,
                               std::unique_ptr<TensorRtEngine> engine, const int device_id,
                               const ImageUpscalerExecutionCheckpoint& checkpoint)
      : TiledImageUpscalerRuntimeAdapter(descriptor, device_id, checkpoint),
        engine_(std::move(engine)) {
    if (!descriptor.tensor_rt_enabled) {
      throw std::invalid_argument(std::string(descriptor.label) + " does not permit TensorRT");
    }
    if (engine_ == nullptr) {
      throw std::invalid_argument("TensorRT Image upscaler requires an engine");
    }
    validate_engine();
  }

  /// Create the source fence and initialize each lane sequentially while the request remains
  /// current.
  ImageUpscalerOutcome ActivateBackend(ImageUpscalerCurrent current) {
    // CLEANUP-IGNORE: ONNX and TensorRT activation share only cancellation and descriptor access; each backend owns different admission, runtime, and failure paths.
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    const auto& descriptor = this->descriptor();
    const auto device_id = this->device_id();
    ensure_cuda_ok(cudaSetDevice(device_id), "cudaSetDevice for TensorRT Image upscaler");
    ensure_cuda_ok(cudaEventCreateWithFlags(&source_ready_, cudaEventDisableTiming),
                   "cudaEventCreate for TensorRT upscaler source");
    Checkpoint(ImageUpscalerExecutionStage::EventCreated);
    for (TensorRtTileLane& lane : lanes_) {
      if (!current() || initialize_lane(lane, current) == ImageUpscalerOutcome::Cancelled)
        return ImageUpscalerOutcome::Cancelled;
    }
    mmltk::common::logging::trace([&](auto& logger) {
      const std::uint64_t context_bytes = TensorRtContext::DeviceMemorySize(*engine_);
      constexpr std::uint64_t lane_buffer_bytes =
          UpscalerInputTile::bytes + UpscalerOutputTile::bytes;
      logger.trace(
          "event=image_upscaler_tensorrt_runtime_allocated device={} model={} model_sha256={} "
          "lane_count={} "
          "context_device_memory_bytes={} total_context_device_memory_bytes={} "
          "lane_buffer_bytes={} "
          "total_lane_buffer_bytes={}",
          device_id, descriptor.label, descriptor.sha256, kLaneCount, context_bytes,
          context_bytes * kLaneCount, lane_buffer_bytes, lane_buffer_bytes * kLaneCount);
    });
    return ImageUpscalerOutcome::Completed;
  }

  /// Require explicit release of the source marker and engine before destruction.
  ~TensorRtImageUpscalerRuntime() override {
    if (source_ready_ != nullptr || engine_)
      std::terminate();
  }

private:
  friend class TiledImageUpscalerRuntimeAdapter<TensorRtImageUpscalerRuntime,
                                                ImageUpscalerBackend::TensorRt>;

  /// Drain lanes newest first so any active thread-local capture ends before synchronizing earlier
  /// streams.
  [[nodiscard]] cudaError_t SettleBackend() noexcept {
    // Activation is sequential. The newest initialized lane is the only
    // lane that can still own thread-local capture, which must end before
    // CUDA permits synchronization of any earlier lane.
    for (auto lane = lanes_.rbegin(); lane != lanes_.rend(); ++lane)
      cleanup_.Record(settle_upscaler_stream(lane->stream, lane->graph.definition),
                      "settle TensorRT lane");
    return cleanup_.status();
  }

  /// Retire settled lanes independently, retaining buffers and contexts referenced by surviving
  /// graphs and keeping the engine on failure.
  [[nodiscard]] cudaError_t ReleaseBackend() noexcept {
    bool settled = true;
    for (TensorRtTileLane& lane : lanes_) {
      if (lane.stream != nullptr &&
          !cleanup_.Record(settle_upscaler_stream(lane.stream, lane.graph.definition),
                           "settle TensorRT lane")) {
        settled = false;
        continue;
      }
      if (lane.graph.executable != nullptr) {
        cleanup_.Record(lane.graph.ReleaseExecutable(), "destroy TensorRT graph executable");
        CleanupCheckpoint(cleanup_, ImageUpscalerExecutionStage::GraphExecutableDestroyed);
      }
      if (lane.graph.definition != nullptr) {
        cleanup_.Record(lane.graph.ReleaseDefinition(), "destroy TensorRT graph");
        CleanupCheckpoint(cleanup_, ImageUpscalerExecutionStage::GraphDestroyed);
      }
      cleanup_.Destroy(lane.completion, "destroy TensorRT completion", checkpoint());
      // A retained executable still owns references to the context and
      // bound buffers, even though its stream has settled.
      if (!lane.graph) {
        lane.context.reset();
        CleanupCheckpoint(cleanup_, ImageUpscalerExecutionStage::ContextReleased);
        ReleaseBuffers(cleanup_, lane.input, lane.output);
      }
      cleanup_.Destroy(lane.stream, "destroy TensorRT lane stream", checkpoint());
      lane.touched = false;
    }
    if (settled)
      cleanup_.Destroy(source_ready_, "destroy TensorRT source fence", checkpoint());
    if (cleanup_.status() == cudaSuccess)
      engine_.reset();
    return cleanup_.status();
  }

  /// Reject incompatible named float tensor pairs or shapes as engine cache integrity failures.
  void validate_engine() const {
    const auto shapes =
        TensorRtContext::FloatPair(*engine_, descriptor().input_name, descriptor().output_name);
    if (!shapes || !shape_matches((*shapes)[0], UpscalerInputTile::shape) ||
        !shape_matches((*shapes)[1], UpscalerOutputTile::shape)) {
      throw mmltk::backend::ml::runtime::TensorRtCacheIntegrityError(
          std::string(descriptor().label) +
          " TensorRT engine does not match the fixed FP32 boundary contract");
    }
  }

  /// Bind fixed tile storage, warm the context and attempt capture and synchronized replay with
  /// cancellation checkpoints.
  ImageUpscalerOutcome initialize_lane(TensorRtTileLane& lane, ImageUpscalerCurrent current) {
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    lane.context.emplace(*engine_, "create TensorRT upscaler execution context");
    Checkpoint(ImageUpscalerExecutionStage::ContextCreated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    lane.input.ensure(UpscalerInputTile::elements, "cudaMalloc for TensorRT upscaler input");
    Checkpoint(ImageUpscalerExecutionStage::BuffersAllocated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    lane.output.ensure(UpscalerOutputTile::elements, "cudaMalloc for TensorRT upscaler output");
    Checkpoint(ImageUpscalerExecutionStage::BuffersAllocated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    ensure_cuda_ok(cudaStreamCreateWithFlags(&lane.stream, cudaStreamNonBlocking),
                   "cudaStreamCreate for TensorRT upscaler lane");
    Checkpoint(ImageUpscalerExecutionStage::StreamCreated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    ensure_cuda_ok(cudaEventCreateWithFlags(&lane.completion, cudaEventDisableTiming),
                   "cudaEventCreate for TensorRT upscaler lane");
    Checkpoint(ImageUpscalerExecutionStage::EventCreated);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    constexpr auto bind_input = "configure TensorRT upscaler input";
    lane.context->SetInputShape(descriptor().input_name,
                                ml::runtime::RuntimeShape::From(UpscalerInputTile::shape),
                                bind_input);
    lane.context->SetInputAddress(descriptor().input_name, lane.input.data(), bind_input);
    lane.context->InferShapes("resolve TensorRT upscaler fixed tile shapes");
    constexpr auto bind_output = "configure TensorRT upscaler output";
    if (!shape_matches(lane.context->OutputShape(descriptor().output_name, bind_output),
                       UpscalerOutputTile::shape))
      lane.context->Check(false, bind_output);
    lane.context->SetOutputAddress(descriptor().output_name, lane.output.data(), bind_output);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    ensure_cuda_ok(cudaMemsetAsync(lane.input.data(), 0, UpscalerInputTile::bytes, lane.stream),
                   "initialize TensorRT warm input");
    Checkpoint(ImageUpscalerExecutionStage::WarmInputSubmitted);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    lane.context->Enqueue(lane.stream, "TensorRT first warm inference");
    Checkpoint(ImageUpscalerExecutionStage::WarmSubmitted);
    ensure_cuda_ok(cudaStreamSynchronize(lane.stream), "complete TensorRT first warm inference");
    Checkpoint(ImageUpscalerExecutionStage::WarmSettled);
    if (!current())
      return ImageUpscalerOutcome::Cancelled;
    const auto capture = cudaStreamBeginCapture(lane.stream, cudaStreamCaptureModeThreadLocal);
    if (capture == cudaSuccess) {
      Checkpoint(ImageUpscalerExecutionStage::CaptureBegan);
      if (!current())
        return ImageUpscalerOutcome::Cancelled;
      const bool captured = lane.context->TryEnqueue(lane.stream);
      Checkpoint(ImageUpscalerExecutionStage::CaptureSubmitted);
      const cudaError_t ended = lane.graph.EndCapture(lane.stream);
      if (ended != cudaErrorStreamCaptureInvalidated)
        ensure_cuda_ok(ended, "finish TensorRT warm capture");
      Checkpoint(ImageUpscalerExecutionStage::CaptureEnded);
      lane.context->Check(captured, "capture TensorRT warm inference");
      if (!current())
        return ImageUpscalerOutcome::Cancelled;
      if (ended == cudaSuccess && lane.graph.definition != nullptr) {
        ensure_cuda_ok(lane.graph.Instantiate(), "instantiate TensorRT warm graph");
        Checkpoint(ImageUpscalerExecutionStage::GraphInstantiated);
        if (!current())
          return ImageUpscalerOutcome::Cancelled;
        ensure_cuda_ok(lane.graph.Launch(lane.stream), "replay TensorRT warm graph");
        Checkpoint(ImageUpscalerExecutionStage::ReplaySubmitted);
        ensure_cuda_ok(cudaStreamSynchronize(lane.stream), "complete TensorRT warm replay");
        Checkpoint(ImageUpscalerExecutionStage::ReplaySettled);
        // Settlement completes this lane. Demand gates the next lane,
        // not the already completed activation of the final lane.
        return ImageUpscalerOutcome::Completed;
      }
    } else if (capture != cudaErrorStreamCaptureUnsupported) {
      ensure_cuda_ok(capture, "begin TensorRT warm capture");
    }
    ensure_cuda_ok(lane.graph.ReleaseDefinition(), "destroy unavailable TensorRT warm graph");
    return ImageUpscalerOutcome::Completed;
  }

  /// Join every touched lane to the consumer stream and report the first CUDA recording or wait
  /// error.
  void publish_lanes(const cudaStream_t consumer_stream) {
    cudaError_t first_error = cudaSuccess;
    const char* first_operation = "join TensorRT upscaler completion";
    for (TensorRtTileLane& lane : lanes_) {
      if (!lane.touched) {
        continue;
      }
      const cudaError_t recorded = cudaEventRecord(lane.completion, lane.stream);
      if (first_error == cudaSuccess && recorded != cudaSuccess) {
        first_error = recorded;
        first_operation = "cudaEventRecord for TensorRT upscaler completion";
      }
      if (recorded != cudaSuccess)
        continue;
      Checkpoint(ImageUpscalerExecutionStage::CompletionRecorded);
      const cudaError_t status = cudaStreamWaitEvent(consumer_stream, lane.completion, 0U);
      if (first_error == cudaSuccess && status != cudaSuccess) {
        first_error = status;
        first_operation = "cudaStreamWaitEvent for TensorRT upscaler completion";
      }
    }
    ensure_cuda_ok(first_error, first_operation);
  }

  /// Queue a source-ready dependency on each lane before reusing the crop.
  void wait_lanes_for_source() {
    for (TensorRtTileLane& lane : lanes_) {
      ensure_cuda_ok(cudaStreamWaitEvent(lane.stream, source_ready_, 0U),
                     "cudaStreamWaitEvent for TensorRT upscaler source");
    }
  }

  /// Distribute tiles round-robin, launching graphs when available and joining all selected lanes
  /// even on cancellation.
  [[nodiscard]] bool submit_tiles(const ImageUpscalerRequest& request,
                                  const cudaStream_t consumer_stream,
                                  const std::uint32_t restored_width,
                                  const std::uint32_t restored_height) {
    if (!request.current())
      return false;
    ensure_cuda_ok(cudaEventRecord(source_ready_, consumer_stream),
                   "cudaEventRecord for TensorRT upscaler source");
    for (auto& lane : lanes_)
      lane.touched = false;
    wait_lanes_for_source();
    const auto select = [&](std::size_t dispatch) {
      auto& lane = lanes_[dispatch % lanes_.size()];
      // Mark custody before preparation so even a cancelled lane joins.
      lane.touched = true;
      return image_upscaler_cuda::TileLane{
        lane.input.data(), lane.output.data(), lane.stream, [&lane] {
          if (lane.graph.executable != nullptr)
            ensure_cuda_ok(lane.graph.Launch(lane.stream),
                           "cudaGraphLaunch for TensorRT upscaler tile");
          else
            lane.context->Enqueue(lane.stream, "TensorRT upscaler enqueue failed");
          return ImageUpscalerOutcome::Completed;
        }};
    };
    const auto outcome = image_upscaler_cuda::submit_request_tiles(
        request, restored_width, restored_height, descriptor(), checkpoint(),
        "launch TensorRT upscaler tile preparation", "launch TensorRT upscaler tile composition",
        select);
    publish_lanes(consumer_stream);
    return outcome.has_value();
  }

  /// Engine retained for all per-lane contexts until teardown succeeds.
  std::unique_ptr<TensorRtEngine> engine_;
  /// Collected backend errors from settling lanes and releasing resources.
  UpscalerCleanup cleanup_;
  /// Two independent execution contexts with stable graph and buffer identities.
  std::array<TensorRtTileLane, kLaneCount> lanes_;
  /// Consumer-stream marker that must precede input reads on either lane.
  cudaEvent_t source_ready_ = nullptr;
};
}  // namespace

std::shared_ptr<ImageUpscalerRuntime> make_tensorrt_upscaler_runtime(
    const ImageUpscalerDescriptor& descriptor, std::unique_ptr<TensorRtEngine> engine,
    const int device_id, const ImageUpscalerExecutionCheckpoint& checkpoint) {
  return std::make_shared<TensorRtImageUpscalerRuntime>(descriptor, std::move(engine), device_id,
                                                        checkpoint);
}
}  // namespace mmltk::backend::imaging::upscale
