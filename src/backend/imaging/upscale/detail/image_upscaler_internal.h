#pragma once
#include <cuda_runtime_api.h>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>
#include "upscale_execution.h"
#include "backend/ml/runtime/tensorrt_runtime.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/image/image_failure.h"

namespace mmltk::backend::imaging::upscale {
/// Use the ML runtime's engine owner when constructing the TensorRT backend.
using mmltk::backend::ml::runtime::TensorRtEngine;

/// Collect independent cleanup failures while retaining resources whose dependencies could not
/// settle.
class UpscalerCleanup {
public:
  /// Return success for a clean CUDA call or save its typed failure alongside the first error
  /// status.
  inline bool Record(cudaError_t status, const char* operation) noexcept {
    if (status == cudaSuccess)
      return true;
    if (status_ == cudaSuccess)
      status_ = status;
    try {
      throw mmltk::frameworks::gpu::CudaError(status, operation);
    } catch (...) {
      failure_ = mmltk::frameworks::gpu::combine_image_failures(failure_, std::current_exception());
    }
    return false;
  }

  /// Invoke an optional cleanup observer and retain any exception without interrupting teardown.
  inline void Checkpoint(const ImageUpscalerExecutionCheckpoint& checkpoint,
                         ImageUpscalerExecutionStage stage) noexcept {
    if (!checkpoint)
      return;
    try {
      checkpoint(stage);
    } catch (...) {
      if (status_ == cudaSuccess)
        status_ = cudaErrorUnknown;
      failure_ = mmltk::frameworks::gpu::combine_image_failures(failure_, std::current_exception());
    }
  }

  /// Attempt event destruction and clear the handle only on success, recording the cleanup stage.
  inline void Destroy(cudaEvent_t& event, const char* operation,
                      const ImageUpscalerExecutionCheckpoint& checkpoint = {}) noexcept {
    if (!event)
      return;
    if (Record(cudaEventDestroy(event), operation))
      event = nullptr;
    Checkpoint(checkpoint, ImageUpscalerExecutionStage::EventDestroyed);
  }

  /// Attempt stream destruction and clear the handle only on success, recording the cleanup stage.
  inline void Destroy(cudaStream_t& stream, const char* operation,
                      const ImageUpscalerExecutionCheckpoint& checkpoint = {}) noexcept {
    if (!stream)
      return;
    if (Record(cudaStreamDestroy(stream), operation))
      stream = nullptr;
    Checkpoint(checkpoint, ImageUpscalerExecutionStage::StreamDestroyed);
  }

  /// Report the first accumulated CUDA error or the unknown status for an initial observer failure.
  [[nodiscard]] inline cudaError_t status() const noexcept { return status_; }

  /// Return the combined exception tree for all recorded cleanup errors.
  [[nodiscard]] inline std::exception_ptr failure() const noexcept { return failure_; }

private:
  /// First failing status retained across subsequent cleanup attempts.
  cudaError_t status_ = cudaSuccess;
  /// Combined typed exceptions from CUDA operations and checkpoint callbacks.
  std::exception_ptr failure_;
};

/// End any outstanding capture, return its graph through the reference and synchronize the stream
/// unless settlement fails.
[[nodiscard]] cudaError_t settle_upscaler_stream(cudaStream_t,
                                                 cudaGraph_t& abandoned_capture) noexcept;

/// Bind a model's asset identity, graph names, tiling policy and allowed engine precision.
struct ImageUpscalerDescriptor {
  /// Neural model selected by the descriptor's registry position.
  ImageUpscalerKind kind;
  /// ONNX asset basename searched in repository and installed model directories.
  std::string_view filename;
  /// Model input tensor name used when binding the tile.
  const char* input_name;
  /// Model output tensor name for the enlarged RGB planes.
  const char* output_name;
  /// Expected SHA-256 digest of the packaged model before initialization.
  std::string_view sha256;
  /// Model-specific identifier for compiled engine cache entries.
  std::string_view cache_name;
  /// Readable model name for diagnostics and progress reporting.
  std::string_view label;
  /// Context pixels included on each side of the input tile before enlargement.
  std::uint32_t halo;
  /// Whether this model permits the TensorRT runtime.
  bool tensor_rt_enabled;
  /// Whether engine construction may use half-precision arithmetic.
  bool allow_fp16;
  /// Whether engine construction may use TensorFloat-32 arithmetic.
  bool allow_tf32;
};

/// Borrow the static model entry for a concrete kind, terminating on an invalid index.
[[nodiscard]] const ImageUpscalerDescriptor& image_upscaler_descriptor(
    ImageUpscalerKind kind) noexcept;
/// Find a regular repository asset first, then an installed model, throwing if neither exists.
[[nodiscard]] std::filesystem::path image_upscaler_model_path(
    const ImageUpscalerDescriptor& descriptor);

/// Own reusable float storage on the selected CUDA device with explicit release before destruction.
class UpscalerFloatBuffer {
public:
  /// Begin without any device allocation.
  UpscalerFloatBuffer() = default;
  /// Terminate if either active or replacement storage remains owned.
  ~UpscalerFloatBuffer();
  /// Prevent multiple owners from releasing the same device allocation.
  UpscalerFloatBuffer(const UpscalerFloatBuffer&) = delete;
  /// Forbid replacing an owner by copying device addresses.
  UpscalerFloatBuffer& operator=(const UpscalerFloatBuffer&) = delete;
  /// Grow to at least the requested float count, throwing on byte overflow, unresolved replacement
  /// or CUDA failure.
  void ensure(std::size_t elements, const char* context);
  /// Attempt both active and replacement frees, optionally collecting errors and returning the
  /// first failure.
  [[nodiscard]] cudaError_t Release(UpscalerCleanup* = nullptr) noexcept;

  /// Borrow writable active device storage until replacement or release.
  [[nodiscard]] inline float* data() noexcept { return storage_.active(); }

  /// Borrow read-only active device storage until replacement or release.
  [[nodiscard]] inline const float* data() const noexcept { return storage_.active(); }

private:
  /// Track both the active allocation and any unresolved replacement.
  frameworks::gpu::CudaHighWaterAllocation<float*> storage_;
  /// Current allocation capacity measured in float elements.
  std::size_t capacity_ = 0U;
};

/// Describe the caller's restored device image or indicate a cancelled tile submission.
struct ImageUpscalerRuntimeOutput {
  /// Borrowed target address, null for cancellation.
  const std::uint8_t* device_pixels = nullptr;
  /// Restored width in pixels, zero when no output is returned.
  std::uint32_t width = 0U;
  /// Restored height in pixels, zero when no output is returned.
  std::uint32_t height = 0U;
  /// Distinguish a submitted output from cancellation before publication.
  ImageUpscalerOutcome outcome = ImageUpscalerOutcome::Completed;
};

/// Control backend activation, stream ordering, output consumption and explicit teardown.
class ImageUpscalerRuntime {
public:
  /// Allow polymorphic destruction after the backend has stopped safely.
  inline virtual ~ImageUpscalerRuntime() = default;
  /// Initialize the runtime while the supplied currentness check permits work.
  [[nodiscard]] virtual ImageUpscalerOutcome Activate(ImageUpscalerCurrent) = 0;
  /// Identify the provider implementing this model instance.
  [[nodiscard]] virtual ImageUpscalerBackend backend() const noexcept = 0;
  /// Report whether this runtime uses CUDA graph replay for inference.
  [[nodiscard]] virtual bool graph_replay() const noexcept = 0;
  /// Queue crop restoration for a consumer stream and return cancellation or the borrowed target.
  /// Mark each successful output consumed before reuse.
  [[nodiscard]] virtual ImageUpscalerRuntimeOutput enqueue(const ImageUpscalerRequest& request,
                                                           cudaStream_t consumer_stream) = 0;
  /// Record when a stream finishes consuming the outstanding output so later submissions can reuse
  /// resources.
  virtual void mark_consumed(cudaStream_t stream) = 0;
  /// Flag lost consumer ownership to prevent releasing potentially referenced resources.
  virtual void abandon_consumer() noexcept = 0;
  /// Settle pending backend work without tearing down the runtime and report the CUDA result.
  [[nodiscard]] virtual cudaError_t Settle() noexcept = 0;
  /// Close backend resources after proving consumers have finished, reporting failures without
  /// throwing.
  [[nodiscard]] virtual cudaError_t Stop() noexcept = 0;
  /// Expose exceptions retained during common and provider-specific cleanup.
  [[nodiscard]] virtual std::exception_ptr cleanup_failure() const noexcept = 0;
};

/// Call a backend with a borrowed request, stream and validated restored pixel extents, returning
/// false for cancellation.
using ImageUpscalerSubmitTiles = bool (*)(void*, const ImageUpscalerRequest&, cudaStream_t,
                                          std::uint32_t, std::uint32_t);
/// Invoke the concrete provider's teardown without throwing and return its CUDA status.
using ImageUpscalerReleaseBackend = cudaError_t (*)(void*) noexcept;

/// Serialize common tile submission, consumer handoff and cleanup for one model on one device.
class TiledImageUpscalerRuntimeState {
public:
  /// Capture the model policy and device ordinal without activating CUDA resources.
  TiledImageUpscalerRuntimeState(ImageUpscalerDescriptor descriptor, int device_id);
  /// Require a clean stop in normal use and terminate on unresolved consumer ownership or live CUDA
  /// handles.
  ~TiledImageUpscalerRuntimeState();
  /// Select the device and create a consumer event and cleanup stream with cancellation points
  /// between steps.
  [[nodiscard]] ImageUpscalerOutcome Activate(const ImageUpscalerExecutionCheckpoint&,
                                              ImageUpscalerCurrent);
  /// Validate crop, pitch and target dimensions and queue a dependency on prior consumption. An
  /// unacknowledged output prevents submission.
  [[nodiscard]] ImageUpscalerRuntimeOutput enqueue(const ImageUpscalerRequest& request,
                                                   cudaStream_t consumer_stream, void* backend,
                                                   ImageUpscalerSubmitTiles submit_tiles,
                                                   const ImageUpscalerExecutionCheckpoint&);
  /// Record the outstanding output's completion event on the consumer stream or do nothing if none
  /// is due.
  void mark_consumed(cudaStream_t stream);
  /// Mark any unacknowledged consumer as fatal for subsequent cleanup.
  void abandon_consumer() noexcept;
  /// Wait for consumer and cleanup work before releasing provider resources, retaining them if
  /// settlement fails.
  [[nodiscard]] cudaError_t Stop(void* backend, ImageUpscalerReleaseBackend release_backend,
                                 const ImageUpscalerExecutionCheckpoint&) noexcept;

  /// Return the common cleanup exception tree independently of backend failures.
  [[nodiscard]] inline std::exception_ptr cleanup_failure() const noexcept {
    return cleanup_.failure();
  }

  /// Borrow the model descriptor for the remaining lifetime of this runtime state.
  [[nodiscard]] inline const ImageUpscalerDescriptor& descriptor() const noexcept {
    return descriptor_;
  }

  /// Return the CUDA device ordinal used to activate and stop this runtime.
  [[nodiscard]] inline int device_id() const noexcept { return device_id_; }

private:
  /// Model policy copied into the common submission state.
  ImageUpscalerDescriptor descriptor_;
  /// CUDA device selected before enqueueing or destroying resources.
  int device_id_ = 0;
  /// Reusable marker recorded after each successful consumer handoff.
  cudaEvent_t consumer_done_ = nullptr;
  /// Whether the previous consumer's event still needs to order reuse or shutdown.
  bool consumer_pending_ = false;
  /// Whether a successfully submitted output still needs a consumption marker.
  bool awaiting_consumer_ = false;
  /// Whether a consumer was lost with unresolved access to backend storage.
  bool consumer_fatal_ = false;
  /// Nonblocking stream synchronized before releasing backend resources.
  cudaStream_t cleanup_stream_ = nullptr;
  /// Whether every cleanup obligation completed successfully.
  bool stopped_ = false;
  /// Guard requests, outstanding consumer state and stop against concurrent mutation.
  std::mutex mutex_;
  /// Preserve the common runtime's first status and accumulated cleanup exceptions.
  UpscalerCleanup cleanup_;
};

/// Apply shared admission and consumption rules to a concrete provider's tile operations.
template <typename BackendOwner, ImageUpscalerBackend Backend>
class TiledImageUpscalerRuntimeAdapter : public ImageUpscalerRuntime {
public:
  /// Store the model, device and checkpoint callback for the provider's lifetime.
  TiledImageUpscalerRuntimeAdapter(ImageUpscalerDescriptor descriptor, const int device_id,
                                   ImageUpscalerExecutionCheckpoint checkpoint)
      : state_(descriptor, device_id), checkpoint_(std::move(checkpoint)) {}

  /// Activate shared CUDA resources before the backend, propagating early cancellation.
  [[nodiscard]] ImageUpscalerOutcome Activate(ImageUpscalerCurrent current) final {
    if (state_.Activate(checkpoint_, current) == ImageUpscalerOutcome::Cancelled)
      return ImageUpscalerOutcome::Cancelled;
    return owner().ActivateBackend(current);
  }

  /// Return the provider identity fixed by this adapter specialization.
  [[nodiscard]] ImageUpscalerBackend backend() const noexcept final { return Backend; }

  /// Route checked requests through the shared state to the concrete tile implementation.
  [[nodiscard]] ImageUpscalerRuntimeOutput enqueue(const ImageUpscalerRequest& request,
                                                   const cudaStream_t consumer_stream) final {
    return state_.enqueue(
        request, consumer_stream, &owner(),
        [](void* context, const ImageUpscalerRequest& submitted, const cudaStream_t stream,
           const std::uint32_t width, const std::uint32_t height) {
          return static_cast<BackendOwner*>(context)->submit_tiles(submitted, stream, width,
                                                                   height);
        },
        checkpoint_);
  }

  /// Publish a consumer marker through the shared runtime state.
  void mark_consumed(const cudaStream_t stream) final { state_.mark_consumed(stream); }

  /// Prevent normal release after loss of an outstanding output consumer.
  void abandon_consumer() noexcept final { state_.abandon_consumer(); }

  /// Ask the concrete backend to drain its inference streams.
  [[nodiscard]] cudaError_t Settle() noexcept final { return owner().SettleBackend(); }

  /// Run provider release only after common consumer settlement succeeds.
  [[nodiscard]] cudaError_t Stop() noexcept final {
    return state_.Stop(
        &owner(),
        [](void* context) noexcept {
          return static_cast<BackendOwner*>(context)->ReleaseBackend();
        },
        checkpoint_);
  }

  /// Combine shared teardown errors with the concrete provider's exception tree.
  [[nodiscard]] std::exception_ptr cleanup_failure() const noexcept final {
    return mmltk::frameworks::gpu::combine_image_failures(state_.cleanup_failure(),
                                                          owner().cleanup_.failure());
  }

protected:
  /// Borrow model metadata used to prepare, infer and stitch tiles.
  [[nodiscard]] const ImageUpscalerDescriptor& descriptor() const noexcept {
    return state_.descriptor();
  }

  /// Select the configured device ordinal for provider-specific work.
  [[nodiscard]] int device_id() const noexcept { return state_.device_id(); }

  /// Invoke the optional stage observer, propagating its exception during execution.
  void Checkpoint(ImageUpscalerExecutionStage stage) const {
    if (checkpoint_)
      checkpoint_(stage);
  }

  /// Borrow the stored observer for nested operations and cleanup.
  [[nodiscard]] const ImageUpscalerExecutionCheckpoint& checkpoint() const noexcept {
    return checkpoint_;
  }

  /// Attempt release of both tile buffers and record an observation after each attempt.
  void ReleaseBuffers(UpscalerCleanup& cleanup, UpscalerFloatBuffer& input,
                      UpscalerFloatBuffer& output) const noexcept {
    for (auto* buffer : {&input, &output}) {
      static_cast<void>(buffer->Release(&cleanup));
      CleanupCheckpoint(cleanup, ImageUpscalerExecutionStage::BufferReleased);
    }
  }

  /// Capture exceptions raised by a teardown observer in the cleanup record.
  void CleanupCheckpoint(UpscalerCleanup& cleanup,
                         ImageUpscalerExecutionStage stage) const noexcept {
    cleanup.Checkpoint(checkpoint_, stage);
  }

private:
  /// Access the concrete provider for activation, inference and release.
  [[nodiscard]] BackendOwner& owner() noexcept { return static_cast<BackendOwner&>(*this); }

  /// Inspect the concrete provider's retained cleanup state without mutation.
  [[nodiscard]] const BackendOwner& owner() const noexcept {
    return static_cast<const BackendOwner&>(*this);
  }

  /// Common lifetime and synchronization state shared by this adapter's operations.
  TiledImageUpscalerRuntimeState state_;
  /// Optional stage callback owned by the adapter.
  ImageUpscalerExecutionCheckpoint checkpoint_;
};

/// Create a shared ONNX runtime for the supplied model path and device for subsequent activation.
[[nodiscard]] std::shared_ptr<ImageUpscalerRuntime> make_onnx_upscaler_runtime(
    const ImageUpscalerDescriptor& descriptor, const std::filesystem::path& model_path,
    int device_id, const ImageUpscalerExecutionCheckpoint&);
/// Transfer an engine into a shared device-specific TensorRT runtime for subsequent activation.
[[nodiscard]] std::shared_ptr<ImageUpscalerRuntime> make_tensorrt_upscaler_runtime(
    const ImageUpscalerDescriptor& descriptor, std::unique_ptr<TensorRtEngine> engine,
    int device_id, const ImageUpscalerExecutionCheckpoint&);
}  // namespace mmltk::backend::imaging::upscale
