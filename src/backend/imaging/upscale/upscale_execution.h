#pragma once
#include "frameworks/gpu/image/image_types.h"
#include <cstdint>
#include <cstddef>
#include <functional>
#include <exception>
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::imaging::upscale {
/// Distinguish regular processing from a request to establish inference readiness.
enum class ImageUpscalerPurpose : std::uint8_t {
  /// Process the requested image without extra graph readiness runs.
  Normal,
  /// Allow graph-enabled ONNX inference to repeat the final tile until replay readiness.
  Warm
};
/// Report successful work submission separately from withdrawal of demand.
enum class ImageUpscalerOutcome : std::uint8_t {
  /// Finish the requested stage or submit its work, with GPU completion governed by stream
  /// ordering.
  Completed,
  /// Stop after loss of demand, allowing previously submitted device work to require settlement.
  Cancelled
};
/// Borrow a validity predicate only for the current invocation, keeping it out of queued ownership.
using ImageUpscalerCurrent = std::function_ref<bool()>;

/// Keep an operation eligible when the caller supplies no cancellation check.
inline bool image_upscaler_current() noexcept {
  return true;
}
/// Identify a neural restoration asset independently of the basic filter.
enum class ImageUpscalerKind : std::uint8_t {
  /// Select the strict float lookup-table model.
  ShiftLUT,
  /// Select the RealPLKSR neural restoration asset.
  RealPLKSR,
  /// Bound the neural model inventory at two concrete kinds.
  Count
};
/// Identify the execution provider serving an upscaling request.
enum class ImageUpscalerBackend : std::uint8_t {
  /// Scale and sharpen immediately with the device NIS implementation.
  NisFallback,
  /// Run the model through an ONNX session on CUDA.
  OnnxRuntime,
  /// Run fixed model tiles through a TensorRT engine.
  TensorRt,
  /// Bound the provider inventory at three concrete implementations.
  Count
};
static_assert(static_cast<std::size_t>(ImageUpscalerKind::Count) == 2U);

/// Borrow a clean image, crop and pitched output for fourfold restoration with invocation-local
/// cancellation.
struct ImageUpscalerRequest {
  /// Clean device plane whose pixels remain readable until submitted accesses settle.
  frameworks::gpu::ImagePlaneView source{};
  /// Caller-owned device RGBA destination kept writable through stream completion.
  std::uint8_t* target_pixels = nullptr;
  /// Bytes between target rows, at least four bytes per enlarged pixel.
  std::size_t target_pitch = 0U;
  /// Leftmost input column of the crop in source pixels.
  std::uint32_t crop_x = 0U;
  /// Top input row of the crop in source pixels.
  std::uint32_t crop_y = 0U;
  /// Positive source columns remaining inside the image from the crop origin.
  std::uint32_t crop_width = 0U;
  /// Positive source rows remaining inside the image from the crop origin.
  std::uint32_t crop_height = 0U;
  /// Borrowed predicate consulted during this invocation before committing further work.
  ImageUpscalerCurrent current{image_upscaler_current};
  /// Choose ordinary submission or provider readiness work.
  ImageUpscalerPurpose purpose = ImageUpscalerPurpose::Normal;
};

/// Signal that safe completion or release of GPU work could not be established.
struct ImageUpscalerUnsettledFailure final {
  /// Primary operation exception when one preceded the failed settlement.
  std::exception_ptr failure{};
  /// Optional additional error from synchronization, consumer handoff or resource retirement.
  std::exception_ptr settlement{};
};

/// Distinguish an activation failure after checked settlement from a resident execution failure.
class ImageUpscalerInitializationFailure final : public mmltk::frameworks::gpu::ImageFailure {
public:
  /// Preserve the underlying exception through the shared image failure constructor.
  using ImageFailure::ImageFailure;
};
/// Identify observation points during activation, execution, cancellation checks and cleanup.
enum class ImageUpscalerExecutionStage : std::uint8_t {
  /// A runtime or inference lane acquired a CUDA stream.
  StreamCreated,
  /// A CUDA ordering or completion event was created.
  EventCreated,
  /// A neural provider context or validated ONNX session is installed.
  ContextCreated,
  /// One of the model tile buffers was provisioned.
  BuffersAllocated,
  /// Zero initialization of the warm-up input was queued.
  WarmInputSubmitted,
  /// Provider inference was submitted during warm-up or an ONNX tile run.
  WarmSubmitted,
  /// The initial TensorRT warm-up inference finished on its lane.
  WarmSettled,
  /// Thread-local CUDA graph capture began on the lane.
  CaptureBegan,
  /// An inference enqueue was attempted inside the capture.
  CaptureSubmitted,
  /// Capture ended before evaluation of the resulting graph.
  CaptureEnded,
  /// A captured model graph acquired its executable instance.
  GraphInstantiated,
  /// Warm graph replay was launched on the lane.
  ReplaySubmitted,
  /// Warm replay completed and the lane can be used for inference.
  ReplaySettled,
  /// Cleanup attempted to release an instantiated CUDA graph.
  GraphExecutableDestroyed,
  /// Cleanup attempted to destroy the graph definition.
  GraphDestroyed,
  /// Cleanup attempted to destroy a CUDA event.
  EventDestroyed,
  /// Cleanup attempted to destroy a CUDA stream.
  StreamDestroyed,
  /// Cleanup attempted to free a model tile buffer.
  BufferReleased,
  /// The provider released its session or execution context.
  ContextReleased,
  /// Check demand before beginning a new runtime activation.
  InitializationAdmitted,
  /// Check demand before reading the model for digest verification.
  ChecksumAdmitted,
  /// Check demand before acquiring the engine cache lock.
  CacheLockAdmitted,
  /// Recheck demand after a contested or interrupted cache lock attempt.
  CacheLockWaiting,
  /// Check demand before beginning an engine build.
  BuildAdmitted,
  /// Check demand before committing basic scaling scratch allocations.
  BasicAllocationAdmitted,
  /// Check demand before launching a basic scaling or sharpening operation.
  BasicLaunchAdmitted,
  /// Check demand before submitting neural preprocessing work.
  PreprocessAdmitted,
  /// Check demand after validating the destination and before tile submission.
  TargetAdmitted,
  /// Input tile preparation has been queued and its launch checked.
  TilePrepared,
  /// Tile inference has returned successfully before stitching.
  TileInferred,
  /// The enlarged tile core has been queued for composition.
  TileStitched,
  /// A provider completion event was recorded for consumer ordering.
  CompletionRecorded,
  /// ONNX input and output bindings are installed and activation is complete.
  BindingsReady,
  /// The runtime enqueue call returned before the caller checked its result.
  RuntimeEnqueued,
  /// Upper bound for concrete observation stages.
  Count,
};
MMLTK_REFLECT_ENUM(ImageUpscalerExecutionStage)
/// Optional per-owner instrumentation whose exceptions follow the observed operation's checked
/// settlement path.
using ImageUpscalerExecutionCheckpoint = std::function<void(ImageUpscalerExecutionStage)>;

/// Invoke the stage observer when present, then return whether the caller still wants the
/// operation.
[[nodiscard]] inline bool image_upscaler_admitted(
    const ImageUpscalerExecutionCheckpoint& checkpoint, ImageUpscalerExecutionStage stage,
    ImageUpscalerCurrent current) {
  if (checkpoint)
    checkpoint(stage);
  return current();
}
}  // namespace mmltk::backend::imaging::upscale
