#include "controller/presentation/runtime/workspace_input.h"
#include "upscale_system.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/imaging/raster/image_operations.h"
#include "controller/presentation/runtime/visual_runtime_owner.h"
#include "frameworks/gpu/image/image_failure.h"
#include "frameworks/gpu/runtime/system_image_runtime.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <cuda.h>
#include <algorithm>
#include <array>
#include <cstddef>
#include <mutex>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include "common/types/generation.h"
import mmltk.backend.imaging.upscale.image_upscaler;
import mmltk.backend.imaging.raster;

namespace mmltk::controller {
VisualExtent checked_upscale_output_extent(const VisualExtent source) {
  const auto result =
      backend::imaging::checked_visual_scale(source, UpscaleImageMetadata::output_scale);
  if (!source.valid() || !result)
    throw contracts::InvalidIntentError("Upscale four-times extent is invalid or overflows");
  return *result;
}

VisualExtent restored_upscale_input_extent(const VisualFrame& frame) {
  const auto extent = frame.extent;
  if (!extent.valid())
    throw contracts::InvalidIntentError("Upscale input extent is invalid");
  const VisualRegion full{0U, 0U, extent.width, extent.height};
  if (frame.content.valid() && !frame.content.fits_within(extent))
    throw contracts::InvalidIntentError("Upscale content is outside the input extent");
  if (frame.resize_mode != mmltk::backend::imaging::resample::ImageResizeMode::Stretch ||
      !frame.source_extent.valid() || (frame.content.valid() && frame.content != full))
    return extent;
  const auto wide = static_cast<std::uint64_t>(extent.width) * frame.source_extent.height;
  const auto tall = static_cast<std::uint64_t>(extent.height) * frame.source_extent.width;
  const auto enclosing = [](std::uint64_t numerator, std::uint32_t denominator) {
    const auto value = numerator / denominator + (numerator % denominator != 0U);
    if (value > std::numeric_limits<std::uint32_t>::max())
      throw contracts::InvalidIntentError("Upscale restored extent overflows");
    return static_cast<std::uint32_t>(value);
  };
  if (wide < tall)
    return {enclosing(tall, frame.source_extent.height), extent.height};
  return {extent.width, enclosing(wide, frame.source_extent.width)};
}

namespace {
/// Compares reusable clean content, original geometry and resize policy independently of overlays.
[[nodiscard]] bool SameClean(const VisualFrame& left, const VisualFrame& right) {
  return visual_clean_content_identity(left) == visual_clean_content_identity(right) &&
         left.source_extent == right.source_extent && left.resize_mode == right.resize_mode;
}

/// Checks the complete source frame and immutable document independently of kernel choice.
[[nodiscard]] bool SameSource(const UpscaleRequest& left, const UpscaleRequest& right) {
  return left.source == right.source && left.document == right.document;
}
}  // namespace

void UpscaleAlgorithm::BindExecutionContext(
    const mmltk::frameworks::gpu::DeviceContext& context,
    std::shared_ptr<mmltk::frameworks::gpu::ImageStream> stream) {
  prepared_ = std::make_unique<mmltk::frameworks::gpu::ImageBuffer>(context);
  preparation_stream_ = std::move(stream);
}

UpscaleAlgorithm::Release UpscaleAlgorithm::ReleaseResources() noexcept {
  // Runtime retirement has settled both the runtime stream and model reads.
  prepared_source_.reset();
  prepared_.reset();
  preparation_stream_.reset();
  return {};
}

mmltk::frameworks::gpu::BorrowedImageReadView UpscaleAlgorithm::Prepare(
    const mmltk::frameworks::gpu::ImagePlaneView source, const VisualFrame& frame,
    const VisualExtent extent) {
  if (extent == frame.extent)
    return {};
  if (!prepared_ || !preparation_stream_)
    throw std::runtime_error("Upscale preparation context is unavailable");
  if (!prepared_source_ || !SameClean(*prepared_source_, frame) || prepared_extent_ != extent) {
    prepared_source_.reset();
    prepared_->Write(*preparation_stream_, source.descriptor.kind, extent.width, extent.height,
                     [&](auto target, auto stream) { Resample(source, target, stream); });
    // Readiness is ordered on the runtime stream. The enclosing product
    // publication settles that stream (including joined model reads) before
    // another job can reuse or grow this retained allocation.
    prepared_extent_ = extent;
    prepared_source_ = frame;
  }
  return prepared_->Borrow();
}

namespace {
/// Provides model modes, execution handles and cleanup for native upscaling.
namespace native_upscale = mmltk::backend::imaging::upscale;

/// Maps a validated controller kernel to its positionally equivalent backend mode.
[[nodiscard]] constexpr native_upscale::ImageUpscalerMode NativeMode(
    UpscaleKernel kernel) noexcept {
  return static_cast<native_upscale::ImageUpscalerMode>(kernel);
}

static_assert(kUpscaleKernelCount ==
              static_cast<std::size_t>(native_upscale::ImageUpscalerMode::Count));
static_assert(NativeMode(UpscaleKernel::Default) == native_upscale::ImageUpscalerMode::Basic);
static_assert(NativeMode(UpscaleKernel::ShiftLut) == native_upscale::ImageUpscalerMode::ShiftLUT);
static_assert(NativeMode(UpscaleKernel::RealPlksr) == native_upscale::ImageUpscalerMode::RealPLKSR);

/// Propagates unsafe GPU execution errors beyond ordinary per-method failure handling.
void rethrow_physical_upscale_failure(const std::exception_ptr& failure) {
  if (mmltk::frameworks::gpu::is_image_execution_failure(failure))
    std::rethrow_exception(failure);
  try {
    if (const auto cuda =
            mmltk::frameworks::gpu::find_image_failure<mmltk::frameworks::gpu::CudaError>(failure))
      std::rethrow_exception(cuda);
  } catch (const mmltk::frameworks::gpu::CudaError& cuda) {
    if (cuda.shared_failure())
      throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(failure);
  }
}

/// Carries the CUDA driver status alongside the failed upscale operation.
class UpscaleDriverFailure final : public std::runtime_error {
public:
  /// Appends the numeric driver result to the operation diagnostic.
  UpscaleDriverFailure(const CUresult status, const std::string& detail)
      : std::runtime_error(detail + " (CUDA driver status " +
                           std::to_string(static_cast<int>(status)) + ")"),
        status_(status) {}

  /// Returns the underlying driver status for failure classification.
  [[nodiscard]] CUresult status() const noexcept { return status_; }

private:
  /// Retains the CUDA result independently of formatted error text.
  CUresult status_;
};

/// Reports driver errors and promotes shared failures to image execution failures.
void ensure_cuda_driver_ok(const CUresult status, const char* const operation) {
  if (status == CUDA_SUCCESS)
    return;
  const char* detail = nullptr;
  static_cast<void>(cuGetErrorString(status, &detail));
  const auto failure = UpscaleDriverFailure(
      status, std::string{operation} + ": " + (detail == nullptr ? "unknown CUDA error" : detail));
  if (mmltk::frameworks::gpu::cuda_shared_failure(status))
    throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(std::make_exception_ptr(failure));
  throw failure;
}

/// Resolves a stream's CUDA context and rejects a missing binding.
[[nodiscard]] CUcontext stream_context(const std::uintptr_t stream, const char* const operation) {
  CUcontext context = nullptr;
  ensure_cuda_driver_ok(cuStreamGetCtx(reinterpret_cast<CUstream>(stream), &context), operation);
  if (context == nullptr)
    ensure_cuda_driver_ok(CUDA_ERROR_INVALID_CONTEXT, operation);
  return context;
}

/// Orders producer and model work across distinct streams using a pair of events.
class UpscaleStreamBridge final {
public:
  /// Borrows the image runtime context for the bridge lifetime.
  explicit UpscaleStreamBridge(CUcontext context) : context_(context) {}

  /// Binds the runtime context and creates missing synchronization events without timing.
  void Activate() {
    ensure_cuda_driver_ok(cuCtxSetCurrent(context_), "bind Upscale bridge context");
    if (source_ready_ == nullptr)
      ensure_cuda_driver_ok(cuEventCreate(&source_ready_, CU_EVENT_DISABLE_TIMING),
                            "create Upscale source-ready event");
    if (model_done_ == nullptr)
      ensure_cuda_driver_ok(cuEventCreate(&model_done_, CU_EVENT_DISABLE_TIMING),
                            "create Upscale model-done event");
  }

  /// Terminates if explicit retirement left either synchronization event owned.
  ~UpscaleStreamBridge() {
    if (model_done_ != nullptr || source_ready_ != nullptr)
      std::terminate();
  }

  /// Destroys events under their owner context and preserves combined release errors.
  std::exception_ptr ReleaseResources() noexcept {
    std::exception_ptr failure;
    const auto record = [&](CUresult status, const char* operation) {
      if (status == CUDA_SUCCESS)
        return true;
      try {
        throw UpscaleDriverFailure(status, operation);
      } catch (...) {
        failure = mmltk::frameworks::gpu::combine_image_failures(failure, std::current_exception());
      }
      return false;
    };
    if (!record(cuCtxSetCurrent(context_), "bind Upscale bridge release context"))
      return failure;
    for (auto* event : {&model_done_, &source_ready_})
      if (*event != nullptr && record(cuEventDestroy(*event), "release Upscale bridge event"))
        *event = nullptr;
    return failure;
  }

  /// Prevents duplicate ownership of stream synchronization events.
  UpscaleStreamBridge(const UpscaleStreamBridge&) = delete;
  /// Disallows copying a live bridge into another owner.
  UpscaleStreamBridge& operator=(const UpscaleStreamBridge&) = delete;

  /// Orders model work after producer readiness unless both streams coincide.
  void AwaitSource(const std::uintptr_t source_stream, const std::uintptr_t model_stream) const {
    // CLEANUP-IGNORE: This stream/context admission precedes opposite source-readiness and model-completion fences with distinct events and errors.
    if (source_stream == model_stream)
      return;
    ensure_cuda_driver_ok(cuCtxSetCurrent(context_), "bind Upscale bridge context");
    ensure_cuda_driver_ok(cuEventRecord(source_ready_, reinterpret_cast<CUstream>(source_stream)),
                          "record Upscale source readiness");
    ensure_cuda_driver_ok(
        cuStreamWaitEvent(reinterpret_cast<CUstream>(model_stream), source_ready_, 0U),
        "wait for Upscale source readiness");
  }

  /// Orders subsequent producer work after model completion on a distinct stream.
  void JoinModel(const std::uintptr_t source_stream, const std::uintptr_t model_stream) const {
    // CLEANUP-IGNORE: This stream/context admission precedes opposite source-readiness and model-completion fences with distinct events and errors.
    if (source_stream == model_stream)
      return;
    ensure_cuda_driver_ok(cuCtxSetCurrent(context_), "bind Upscale bridge context");
    ensure_cuda_driver_ok(cuEventRecord(model_done_, reinterpret_cast<CUstream>(model_stream)),
                          "record Upscale model completion");
    ensure_cuda_driver_ok(
        cuStreamWaitEvent(reinterpret_cast<CUstream>(source_stream), model_done_, 0U),
        "join Upscale model completion");
  }

private:
  /// Identifies the CUDA context used for event operations.
  CUcontext context_ = nullptr;
  /// Marks completion of inputs needed by the model stream.
  CUevent source_ready_ = nullptr;
  /// Marks completion of model reads and writes for the runtime stream.
  CUevent model_done_ = nullptr;
};

/// Adapts native image upscalers to the visual runtime with explicit stream handoff.
class NativeUpscaleModel final : public UpscaleAlgorithm {
public:
  /// Bilinearly scales source pixels into the prepared model input.
  void Resample(const mmltk::frameworks::gpu::ImagePlaneView source,
                const mmltk::frameworks::gpu::ImagePlaneView target,
                const std::uintptr_t stream) override {
    Scale(source, target, stream, true, "Upscale input preparation failed");
  }

  /// Scales semantic pixels without bilinear blending or clears the output for absent input.
  void Semantics(const mmltk::frameworks::gpu::ImagePlaneView source,
                 const mmltk::frameworks::gpu::ImagePlaneView target,
                 const std::uintptr_t stream) override {
    if (!source.valid()) {
      ensure_cuda_driver_ok(
          cuMemsetD2D8Async(target.data, target.descriptor.pitch_bytes, 0,
                            target.descriptor.row_bytes(), target.descriptor.height,
                            reinterpret_cast<CUstream>(stream)),
          "clear Upscale absent semantics");
      return;
    }
    Scale(source, target, stream, false, "Upscale semantic scaling failed");
  }

  /// Assigns device-local model handles and retains the execution checkpoint callback.
  explicit NativeUpscaleModel(const int device,
                              native_upscale::ImageUpscalerExecutionCheckpoint checkpoint)
      : device_(device),
        release_failure_(std::make_exception_ptr(
            std::runtime_error("failed to release Upscale model resources"))),
        checkpoint_(std::move(checkpoint)) {
    std::uint64_t id = 0U;
    for (auto& model : models_)
      model = {++id, 1U, 1U, device};
  }

  /// Requires the model aggregate and stream bridge to have retired before destruction.
  ~NativeUpscaleModel() override {
    if (owner_ || stream_bridge_)
      std::terminate();
  }

  /// Stops model execution and retires synchronization before releasing prepared pixels.
  Release ReleaseResources() noexcept override {
    if (!owner_)
      return UpscaleAlgorithm::ReleaseResources();
    if (owner_->Stop() != native_upscale::kImageUpscalerSuccess) {
      std::exception_ptr physical;
      try {
        throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(release_failure_,
                                                                  owner_->cleanup_failure());
      } catch (...) {
        physical = std::current_exception();
      }
      return {
        .all_released = false,
        .failure = std::move(physical),
      };
    }
    if (stream_bridge_) {
      if (auto failure = stream_bridge_->ReleaseResources()) {
        try {
          throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(std::move(failure));
        } catch (...) {
          return {.all_released = false, .failure = std::current_exception()};
        }
      }
    }
    stream_bridge_.reset();
    owner_.reset();
    return UpscaleAlgorithm::ReleaseResources();
  }

  /// Activates native model ownership in the current CUDA context.
  void Warm() override {
    CUcontext context = nullptr;
    ensure_cuda_driver_ok(cuCtxGetCurrent(&context), "resolve Upscale warm context");
    if (context == nullptr)
      throw std::runtime_error("Upscale warm context is unavailable");
    Activate(context);
  }

  /// Queries graph replay for a claimable model operation, returning false otherwise.
  [[nodiscard]] bool GraphReplay(const UpscaleKernel kernel) const override {
    if (!owner_)
      return false;
    auto operation = owner_->client().ClaimOperation();
    return operation && operation.graph_replay(NativeMode(kernel));
  }

  /// Requires runtime and model streams in the same CUDA context, skips superseded work and joins
  /// model operations before runtime reuse. Unsettled work raises an execution failure.
  void Run(const UpscaleKernel kernel, const mmltk::frameworks::gpu::ImagePlaneView source,
           const mmltk::frameworks::gpu::ImagePlaneView target, const std::uintptr_t stream,
           const std::function<bool()>& current, const UpscalePurpose purpose) override {
    if (current && !current())
      return;
    const auto source_context = stream_context(stream, "resolve Upscale image-runtime context");
    Activate(source_context);
    const auto index = static_cast<std::size_t>(kernel);
    const auto mode = NativeMode(kernel);
    const auto still_current = [&] {
      return !current || current();
    };
    auto operation = owner_->client().ClaimOperation();
    std::uintptr_t model_stream = 0U;
    try {
      model_stream = operation ? operation.operation_stream(mode, device_, still_current) : 0U;
    } catch (const native_upscale::ImageUpscalerUnsettledFailure& failure) {
      throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(failure.failure,
                                                                failure.settlement);
    } catch (const mmltk::frameworks::gpu::CudaError& failure) {
      if (failure.shared_failure())
        throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(std::current_exception());
      throw native_upscale::ImageUpscalerInitializationFailure(std::current_exception());
    }
    if (model_stream == 0U && !still_current())
      return;
    if (!operation || model_stream == 0U)
      throw std::runtime_error("Upscale model execution failed");
    if (stream_context(model_stream, "resolve Upscale model context") != source_context)
      ensure_cuda_driver_ok(CUDA_ERROR_INVALID_CONTEXT,
                            "Upscale model and image runtime use different CUDA contexts");
    try {
      if (!stream_bridge_)
        stream_bridge_.emplace(source_context);
      try {
        stream_bridge_->Activate();
      } catch (...) {
        const auto failure = std::current_exception();
        rethrow_physical_upscale_failure(failure);
        throw native_upscale::ImageUpscalerInitializationFailure(failure);
      }
      stream_bridge_->AwaitSource(stream, model_stream);
      const auto outcome = operation.run_clean(
          models_[index], mode, source, reinterpret_cast<std::uint8_t*>(target.data),
          target.descriptor.pitch_bytes, model_stream, still_current, purpose);
      stream_bridge_->JoinModel(stream, model_stream);
      if (outcome == native_upscale::ImageUpscalerOutcome::Cancelled)
        return;
    } catch (const native_upscale::ImageUpscalerUnsettledFailure& failure) {
      throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(failure.failure,
                                                                failure.settlement);
    } catch (...) {
      const auto failure = std::current_exception();
      const auto settled = cuStreamSynchronize(reinterpret_cast<CUstream>(model_stream));
      if (settled != CUDA_SUCCESS)
        throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(
            failure, std::make_exception_ptr(
                         UpscaleDriverFailure(settled, "Upscale model stream could not settle")));
      const auto residual = cudaGetLastError();
      if (residual != cudaSuccess) {
        const mmltk::frameworks::gpu::CudaError cuda(residual, "Upscale settled runtime error");
        if (cuda.shared_failure())
          throw mmltk::frameworks::gpu::ImageStreamExecutionFailure(failure,
                                                                    std::make_exception_ptr(cuda));
      }
      rethrow_physical_upscale_failure(failure);
      std::rethrow_exception(failure);
    }
  }

private:
  /// Scales pitched input into RGBA, converting BGR when required.
  static void Scale(const mmltk::frameworks::gpu::ImagePlaneView source,
                    const mmltk::frameworks::gpu::ImagePlaneView target,
                    const std::uintptr_t stream, const bool bilinear, const char* const operation) {
    if (source.descriptor.format != frameworks::gpu::ImageFormat::Rgba8) {
      const auto& input = source.descriptor;
      const auto& output = target.descriptor;
      const auto status = backend::imaging::raster::scale_bgr_to_rgba(
          reinterpret_cast<const std::uint8_t*>(source.data), input.pitch_bytes,
          static_cast<int>(input.width), static_cast<int>(input.height),
          reinterpret_cast<std::uint8_t*>(target.data), output.pitch_bytes,
          static_cast<int>(output.width), static_cast<int>(output.height), stream, input, bilinear);
      frameworks::gpu::ensure_cuda_ok(static_cast<cudaError_t>(status), operation);
      return;
    }
    const auto status = mmltk::backend::imaging::raster::scale_rgba(
        {reinterpret_cast<const std::uint8_t*>(source.data), source.descriptor.pitch_bytes,
         static_cast<int>(source.descriptor.width), static_cast<int>(source.descriptor.height)},
        {reinterpret_cast<std::uint8_t*>(target.data), target.descriptor.pitch_bytes,
         static_cast<int>(target.descriptor.width), static_cast<int>(target.descriptor.height)},
        stream, bilinear);
    mmltk::frameworks::gpu::ensure_cuda_ok(static_cast<cudaError_t>(status), operation);
  }

  /// Creates and activates the device model aggregate on first use.
  void Activate(CUcontext context) {
    if (owner_)
      return;
    ensure_cuda_driver_ok(cuCtxSetCurrent(context), "bind Upscale image-runtime context");
    auto created = native_upscale::ImageUpscaler::Create(
        device_, 1U, {.models = models_, .checkpoint = checkpoint_});
    if (!created)
      throw std::runtime_error("failed to construct the Upscale model aggregate");
    if (!(*created)->Activate())
      throw std::runtime_error("failed to activate the Upscale model aggregate");
    owner_ = std::move(*created);
  }

  /// CUDA ordinal assigned to all native kernel handles.
  int device_ = -1;
  /// Prebuilt diagnostic for reporting failure during model shutdown.
  std::exception_ptr release_failure_;
  /// Owns cross-stream synchronization when model and runtime streams differ.
  std::optional<UpscaleStreamBridge> stream_bridge_;
  /// Retains activated model resources through explicit shutdown.
  std::unique_ptr<native_upscale::ImageUpscaler> owner_;
  /// Supplies the backend's execution checkpoint callback.
  native_upscale::ImageUpscalerExecutionCheckpoint checkpoint_;
  /// Provides one stable model handle per supported kernel.
  std::array<native_upscale::ImageUpscalerModelHandle, kUpscaleKernelCount> models_{};
};
}  // namespace

/// Manages upscaling demand, warm-up and reusable completed products by method.
class UpscaleSystem::Impl final {
  /// Tracks pointer events from the active upscale presentation peer.
  WorkspaceInput input_;

  /// Records validated source and destination geometry in pixels.
  struct Geometry final {
    /// Input dimensions after any restoration of the original aspect ratio.
    VisualExtent prepared_extent{};
    /// Content rectangle within the prepared model input.
    VisualRegion prepared_content{};
    /// Full fourfold output dimensions checked against device limits.
    VisualExtent target{};
    /// Scaled content bounds within the output image.
    VisualRegion content{};
  };

  /// Captures the current request with its validated drawing geometry.
  struct Desired final {
    /// Selects the source revision, document and requested kernel.
    UpscaleRequest request;
    /// Preserves checked pixel dimensions for scheduling and result selection.
    Geometry geometry;
  };

public:
  /// Installs source borrowing, worker creation and failure handling for the selected visual
  /// device.
  Impl(const VisualDeviceSettings settings, VisualRuntimeFactory factory,
       ExactVisualDocumentBorrower borrow_source, SystemEventSink<event_type> events,
       VisualDiagnosticSink diagnostics)
      : settings_(settings),
        borrow_source_(std::move(borrow_source)),
        events_(std::move(events)),
        diagnostics_(diagnostics),
        worker_(std::move(factory), [this](const std::exception_ptr failure) {
          std::optional<UpscaleRequest> request;
          {
            std::scoped_lock lock(mutex_);
            request = state_.pending;
            WithdrawLocked();
            state_.frame = {};
            warm_attempted_ = false;
            warm_initialized_ = false;
            ResetProductsLocked();
            state_.methods = {};
            AdvanceRevision();
          }
          const auto reported = mmltk::frameworks::gpu::combine_image_failures(
              failure, worker_.FinishDeferredRetirement());
          auto detail = visual_failure_detail(reported, "Upscale GPU worker failed");
          report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Upscale,
                                       settings_.device, detail);
          Publish(event_type{
            UpscaleFailed{snapshot(), std::move(detail), request, UpscaleFailureKind::Physical}});
        }) {
    if (!settings_.valid() || !borrow_source_)
      throw contracts::InvalidIntentError("Upscale device settings are invalid");
    worker_.RegisterContinuation(
        [this](auto& runtime, auto stop) { return WarmNext(runtime, stop); }, {}, false,
        detail::VisualRuntimeOwner::ContinuationCancellation::YieldToWorkspace);
  }

  /// Stops visual work before releasing cached products and model resources.
  ~Impl() { Shutdown(); }

  /// Requests warm-up for a valid extent and suppresses repeated or oversized requests.
  void Warm(const VisualExtent extent) noexcept {
    std::scoped_lock admission_lock(mutex_);
    if (!extent.valid() ||
        extent.width > settings_.maximum_width / UpscaleImageMetadata::output_scale ||
        extent.height > settings_.maximum_height / UpscaleImageMetadata::output_scale)
      return;
    if (warm_extent_ == extent && (warm_admitted_ || warm_attempted_))
      return;
    warm_extent_ = extent;
    warm_next_ = 0U;
    warm_admitted_ = true;
    diagnostics_.Emit([&] {
      return VisualDiagnosticFact{
        .system = contracts::DiagnosticOwner::Upscale,
        .operation = VisualDiagnosticOperation::UpscaleWarmAdmissionStarted,
        .device = settings_.device,
      };
    });
    if (!worker_.NotifyContinuation())
      warm_admitted_ = false;
  }

  /// Warms one method while interactive work is idle, retaining initialization failures against the
  /// method even when a new source interrupts it.
  detail::VisualRuntimeOwner::Notification WarmNext(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, std::stop_token stop) {
    VisualExtent extent;
    std::size_t index;
    {
      std::scoped_lock lock(mutex_);
      if (!warm_admitted_ || warm_next_ == state_.methods.size() || stop.stop_requested())
        return {};
      extent = warm_extent_;
      index = warm_next_++;
    }
    std::string failure;
    bool graph_replay = false;
    const auto current = [this, extent, stop] {
      std::scoped_lock lock(mutex_);
      return !stop.stop_requested() && warm_admitted_ && warm_extent_ == extent && !state_.busy;
    };
    try {
      if (current()) {
        auto candidate = AcquireOutput(runtime, stop);
        if (candidate.valid() && current()) {
          auto* const model = dynamic_cast<UpscaleAlgorithm*>(runtime.model());
          if (model == nullptr)
            throw std::runtime_error("Upscale runtime model is unavailable during warm-up");
          services::RuntimeDiagnosticSpan warm_span{
            diagnostics_, [&] {
              return visual_diagnostic_boundary(
                  {.system = contracts::DiagnosticOwner::Upscale,
                   .operation = VisualDiagnosticOperation::UpscaleWarmRuntimeStarted,
                   .device = settings_.device,
                   .value = index,
                   .context = {.capacity_width = extent.width, .capacity_height = extent.height},
                   .failure_detail =
                       mmltk::frameworks::reflection::enum_name(static_cast<UpscaleKernel>(index))},
                  VisualDiagnosticOperation::UpscaleWarmRuntimeCompleted);
            }};
          if (!warm_initialized_) {
            warm_initialized_ = true;
            model->Warm();
          }
          bool prepare_input = false;
          {
            const auto retained = runtime.BorrowInput();
            prepare_input = !retained.valid() ||
                            retained.plane(0U).plane().descriptor.width != extent.width ||
                            retained.plane(0U).plane().descriptor.height != extent.height;
          }
          if (prepare_input) {
            ResetInput();
            runtime.PublishInput(extent.width, extent.height,
                                 [model](auto clean, auto semantic, auto stream) {
                                   model->Semantics({}, clean, stream);
                                   if (semantic.valid())
                                     model->Semantics({}, semantic, stream);
                                 });
          }
          const auto input = runtime.BorrowInput();
          const auto dimensions = input.plane(0U).plane().descriptor;
          const auto target = checked_upscale_output_extent({dimensions.width, dimensions.height});
          runtime.PublishRetained(
              candidate, target.width, target.height,
              [model, &input, index, &current](auto clean, auto semantic, auto stream) {
                const auto kernel = static_cast<UpscaleKernel>(index);
                if (current())
                  model->Run(kernel, input.plane(0U).plane(), clean, stream, current,
                             UpscalePurpose::Warm);
                if (semantic.valid() && current())
                  model->Semantics({}, semantic, stream);
              });
          warm_span.Finish();
          graph_replay = model->GraphReplay(static_cast<UpscaleKernel>(index));
        }
      }
    } catch (...) {
      rethrow_physical_upscale_failure(std::current_exception());
      failure = visual_failure_detail(std::current_exception(), "Upscale model warm-up failed");
    }
    {
      std::scoped_lock lock(mutex_);
      if (stop.stop_requested() || !warm_admitted_ || extent != warm_extent_ || state_.busy) {
        // Initialization belongs to the method, not to the
        // source that happened to preempt its warm attempt.
        if (!failure.empty()) {
          InitializationFailedLocked(index);
          AdvanceRevision();
        }
        if (warm_admitted_) {
          if (extent == warm_extent_)
            warm_next_ = index;
          static_cast<void>(worker_.NotifyContinuation());
        }
        if (!failure.empty())
          return [this] {
            PublishChanged();
          };
        return {};
      }
      if (failure.empty()) {
        state_.methods[index].warm = true;
        state_.methods[index].initialization_failed = false;
      } else
        InitializationFailedLocked(index);
      state_.methods[index].graph_replay = graph_replay;
      warm_admitted_ = warm_next_ < state_.methods.size();
      warm_attempted_ = !warm_admitted_;
      AdvanceRevision();
      if (warm_admitted_)
        static_cast<void>(worker_.NotifyContinuation());
    }
    if (failure.empty())
      return [this] {
        PublishChanged();
      };
    return [this, failure = std::move(failure)]() mutable noexcept {
      report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Upscale,
                                   settings_.device, failure);
      Publish(event_type{UpscaleFailed{snapshot(), std::move(failure)}});
    };
  }

  /// Rejects invalid requests, pixel overflow and output beyond the configured device limits.
  [[nodiscard]] Geometry AdmitGeometry(const UpscaleRequest& request) const {
    if (!valid_upscale_kernel(request.kernel))
      throw contracts::InvalidIntentError("Upscale kernel is invalid");
    if (!request.document.valid())
      throw contracts::InvalidIntentError("Upscale document facts are invalid");
    if (!request.source.valid())
      throw contracts::InvalidIntentError("Upscale source frame is invalid");
    const auto prepared_extent = restored_upscale_input_extent(request.source);
    const auto target = checked_upscale_output_extent(prepared_extent);
    const auto prepared_content =
        prepared_extent == request.source.extent
            ? request.source.content
            : VisualRegion{0U, 0U, prepared_extent.width, prepared_extent.height};
    const auto content = backend::imaging::checked_visual_scale(prepared_content,
                                                                UpscaleImageMetadata::output_scale);
    if (!content)
      throw contracts::InvalidIntentError("Upscale content geometry overflows");
    if (target.width > settings_.maximum_width || target.height > settings_.maximum_height ||
        target.width > static_cast<std::uint32_t>(std::numeric_limits<int>::max()) ||
        target.height > static_cast<std::uint32_t>(std::numeric_limits<int>::max()))
      throw contracts::InvalidIntentError("Upscale four-times extent exceeds device bounds");
    return {prepared_extent, prepared_content, target, *content};
  }

  /// Selects a reusable result or schedules work for the newest admitted source and method.
  UpscaleSnapshot Start(const UpscaleRequest request) {
    const auto geometry = AdmitGeometry(request);
    {
      std::unique_lock admission_lock(mutex_);
      if (state_.pending == request) {
        desired_ = Desired{request, geometry};
        return state_;
      }
      auto& cached = records_[static_cast<std::size_t>(request.kernel)];
      if (cached.AvailableFor(request, request.kernel, geometry.target)) {
        if (state_.pending && !SameSource(*state_.pending, request)) {
          ++demand_;
          FinishPendingLocked();
        }
        cached.request = request;
        state_.methods[static_cast<std::size_t>(request.kernel)].completed = request;
        if (!state_.ready || state_.frame != cached.frame || state_.kernel != request.kernel)
          Select(cached, geometry);
        desired_ = Desired{request, geometry};
        RefreshAvailability(*desired_);
        AdvanceRevision();
        const auto selected = state_;
        diagnostics_.Emit([&] {
          auto fact =
              RequestDiagnostic(VisualDiagnosticOperation::UpscaleResultReused, request, demand_);
          fact.value = selected.frame.revision;
          fact.context.observation_revision = selected.revision;
          fact.context.document_resource = request.document.resource.view();
          fact.context.document_revision = request.document.resource.revision;
          fact.context.document_meaning_identity = request.document.meaning_identity;
          return fact;
        });
        admission_lock.unlock();
        Publish(event_type{UpscaleChanged{selected}});
        return selected;
      }
      const auto prior = state_;
      const auto prior_desired = desired_;
      desired_ = Desired{request, geometry};
      const auto demand = ++demand_;
      contracts::DiagnosticLink admission_link;
      diagnostics_.Emit([&] {
        admission_link = services::DiagnosticSpanIds::Next();
        return RequestDiagnostic(VisualDiagnosticOperation::UpscaleRequestAdmitted, request, demand,
                                 admission_link);
      });
      state_.pending = request;
      state_.busy = true;
      state_.methods[static_cast<std::size_t>(request.kernel)].failed = false;
      state_.methods[static_cast<std::size_t>(request.kernel)].failure.reset();
      RefreshAvailability(*desired_);
      AdvanceRevision();
      if (!worker_.SubmitLatest([this, request, geometry, demand, admission_link](
                                    mmltk::frameworks::gpu::SystemImageRuntime& runtime,
                                    std::stop_token stop) mutable
                                    -> detail::VisualRuntimeOwner::Notification {
            const auto target = geometry.target;
            const auto current = [this, demand, stop] {
              std::scoped_lock lock(mutex_);
              return demand == demand_ && !stop.stop_requested();
            };
            if (!current())
              return {};
            contracts::DiagnosticLink worker_link;
            diagnostics_.Emit([&] {
              worker_link = services::DiagnosticSpanIds::Next(admission_link);
              return RequestDiagnostic(VisualDiagnosticOperation::UpscaleWorkerStarted, request,
                                       demand, worker_link);
            });
            try {
              VisualDocumentRead source;
              const bool retained_input = input_request_ && SameSource(*input_request_, request);
              if (!current())
                return {};
              if (!retained_input)
                source = borrow_source_(request.source);
              if (!current())
                return {};
              if (!retained_input &&
                  (!source.valid() ||
                   !visual_product_matches_frame(request.source, source.pixels) ||
                   source.document->facts() != request.document)) {
                std::scoped_lock lock(mutex_);
                if (demand != demand_)
                  return {};
                FailMethodLocked(request);
                return [this, request] {
                  Publish(
                      event_type{UpscaleFailed{snapshot(), "Upscale source is no longer available",
                                               request, UpscaleFailureKind::Unavailable}});
                };
              }
              const auto source_descriptor =
                  retained_input ? runtime.BorrowInput().plane(0U).plane().descriptor
                                 : source.pixels.plane(0U).plane().descriptor;
              if (source_descriptor.width != request.source.extent.width ||
                  source_descriptor.height != request.source.extent.height)
                throw contracts::UnavailableError(
                    "Upscale source geometry does not match its frame");
              auto document = retained_input ? input_document_
                                             : scale_visual_document(source.document,
                                                                     request.source.extent, target);
              auto image_metadata = retained_input ? input_image_metadata_ : source.image_metadata;
              auto* const model = dynamic_cast<UpscaleAlgorithm*>(runtime.model());
              if (model == nullptr)
                throw std::runtime_error("Upscale runtime model is unavailable");
              const auto copied_planes = diagnostics_.valid() ? source.pixels.plane_count() : 0U;
              if (!retained_input) {
                services::RuntimeDiagnosticSpan copy_span{
                  diagnostics_,
                  [&] {
                    return visual_diagnostic_boundary(
                        RequestDiagnostic(VisualDiagnosticOperation::UpscaleCopyStarted, request,
                                          demand),
                        VisualDiagnosticOperation::CopyCompleted);
                  },
                  worker_link};
                const bool preserve_clean =
                    input_request_ && visual_clean_content_identity(input_request_->source) ==
                                          visual_clean_content_identity(request.source);
                if (!current())
                  return {};
                ResetInput();
                if (!current())
                  return {};
                const auto paths = runtime.CopyInputFrom(
                    std::move(source.pixels),
                    [model](const auto plane, const auto stream) {
                      model->Semantics({}, plane, stream);
                    },
                    preserve_clean);
                input_request_ = request;
                input_document_ = document;
                input_image_metadata_ = image_metadata;
                copy_span.FinishWith(
                    [&](auto& fact) { fact.copy_path = paths[preserve_clean ? 1U : 0U]; });
              }
              if (stop.stop_requested())
                return {};
              const auto input = runtime.BorrowInput();
              if (!input.valid())
                throw std::runtime_error("Upscale runtime model is unavailable");
              if (diagnostics_.valid()) {
                const auto plane = input.plane(0U).plane();
                diagnostics_.Emit([&] {
                  auto fact = Diagnostic(VisualDiagnosticOperation::UpscaleInputGeometry, demand);
                  fact.value = source_descriptor.pitch_bytes;
                  fact.detail = plane.descriptor.pitch_bytes;
                  fact.context.capacity_width = plane.descriptor.width;
                  fact.context.capacity_height = plane.descriptor.height;
                  fact.context.frame_revision = request.source.revision;
                  return fact;
                });
                diagnostics_.Emit([&] {
                  return VisualDiagnosticFact{
                    .system = contracts::DiagnosticOwner::Upscale,
                    .operation = VisualDiagnosticOperation::UpscaleInputAllocation,
                    .device = settings_.device,
                    .generation = demand,
                    .value = plane.data,
                    .detail =
                        plane.descriptor.row_bytes() * plane.descriptor.height * copied_planes};
                });
              }
              Record baseline;
              {
                std::scoped_lock lock(mutex_);
                if (demand != demand_)
                  return {};
                baseline = records_[static_cast<std::size_t>(request.kernel)];
                for (auto& record : records_) {
                  if (!SameClean(record.request.source, request.source))
                    record = {};
                }
              }
              const bool reuse_clean = baseline.product.valid() &&
                                       SameClean(baseline.request.source, request.source) &&
                                       baseline.frame.extent == target;
              auto output_candidate = AcquireOutput(
                  runtime, stop,
                  reuse_clean ? baseline.product
                              : mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput{},
                  mmltk::frameworks::gpu::ImagePlanePreservation::Clean);
              if (!output_candidate.valid() || !current())
                return {};
              const auto write_output = [this, model, &input, &request, &geometry, reuse_clean,
                                         demand, &current](const auto output, const auto semantic,
                                                           const auto stream) {
                if (diagnostics_.valid())
                  diagnostics_.Emit([&] {
                    auto fact =
                        Diagnostic(VisualDiagnosticOperation::UpscaleOutputAllocation, demand);
                    fact.value = output.data;
                    fact.detail = output.descriptor.pitch_bytes;
                    fact.context.capacity_width = output.descriptor.width;
                    fact.context.capacity_height = output.descriptor.height;
                    return fact;
                  });
                if (!current())
                  return;
                if (!reuse_clean) {
                  const auto prepared = model->Prepare(input.plane(0U).plane(), request.source,
                                                       geometry.prepared_extent);
                  model->Run(request.kernel,
                             prepared.valid() ? prepared.plane() : input.plane(0U).plane(), output,
                             stream, current);
                }
                if (!current())
                  return;
                model->Semantics(input.plane(1U).plane(), semantic, stream);
              };
              if (reuse_clean)
                runtime.Publish(output_candidate, target.width, target.height, write_output);
              else
                runtime.PublishRetained(output_candidate, target.width, target.height,
                                        write_output);
              {
                std::scoped_lock lock(mutex_);
                if (demand != demand_ || stop.stop_requested())
                  return {};
                auto product = runtime.CommitOutput(std::move(output_candidate));
                const auto clean_revision =
                    reuse_clean ? baseline.frame.clean_revision : product.revision();
                FinishPendingLocked();
                auto& record = records_[static_cast<std::size_t>(request.kernel)];
                record.product = std::move(product);
                record.request = request;
                record.document = std::move(document);
                record.image_metadata = std::move(image_metadata);
                record.frame = {
                  .source = visual_source::identity,
                  .extent = target,
                  .revision = record.product.revision(),
                  .content = geometry.content,
                  .clean_revision = clean_revision,
                  .source_extent = request.source.source_extent,
                };
                state_.methods[static_cast<std::size_t>(request.kernel)] = {
                  .available = true,
                  .warm = true,
                  .graph_replay = model->GraphReplay(request.kernel),
                  .completed = request,
                };
                if (desired_ && desired_->request == request)
                  Select(record, geometry);
                else if (selected_.valid())
                  runtime.SelectOutput(selected_);
                if (desired_)
                  RefreshAvailability(*desired_);
                AdvanceRevision();
              }
              diagnostics_.Emit([&] {
                return VisualDiagnosticFact{
                  .system = contracts::DiagnosticOwner::Upscale,
                  .operation = VisualDiagnosticOperation::UpscaleModelSubmitted,
                  .device = settings_.device,
                  .generation = runtime.OutputFacts().revision,
                  .value = static_cast<std::uint64_t>(request.kernel),
                  .detail = demand,
                };
              });
              return [this] {
                PublishChanged();
              };
            } catch (...) {
              const auto failure = std::current_exception();
              rethrow_physical_upscale_failure(failure);
              const auto detail = visual_failure_detail(failure, "Upscale method failed");
              const auto kind = [failure] {
                try {
                  std::rethrow_exception(failure);
                } catch (const contracts::UnavailableError&) {
                  return UpscaleFailureKind::Unavailable;
                } catch (...) {
                  return UpscaleFailureKind::Failed;
                }
              }();
              {
                std::scoped_lock lock(mutex_);
                const auto index = static_cast<std::size_t>(request.kernel);
                const bool initialization =
                    static_cast<bool>(mmltk::frameworks::gpu::find_image_failure<
                                      native_upscale::ImageUpscalerInitializationFailure>(failure));
                if (initialization)
                  InitializationFailedLocked(index);
                if (demand != demand_) {
                  if (initialization) {
                    AdvanceRevision();
                    return [this] {
                      PublishChanged();
                    };
                  }
                  return {};
                }
                state_.methods[index].warm = false;
                FailMethodLocked(request);
              }
              return [this, detail, request, kind] {
                report_visual_worker_failure(diagnostics_, contracts::DiagnosticOwner::Upscale,
                                             settings_.device, detail);
                Publish(event_type{UpscaleFailed{snapshot(), detail, request, kind}});
              };
            }
          })) {
        state_ = prior;
        desired_ = prior_desired;
        throw contracts::UnavailableError("Upscale desired-product ingress is stopped");
      }
    }
    return snapshot();
  }

  /// Copies control and selected image state while excluding concurrent updates.
  UpscaleSnapshot snapshot() const {
    UpscaleSnapshot result;
    {
      std::scoped_lock lock(
          mutex_);  // CLEANUP-IGNORE: This typed snapshot projects Upscale facts while deriving
                    // admission from the shared worker owner.
      result = state_;
    }
    return result;
  }

  /// Supersedes current demand, withdraws readiness and requests cancellation of active work.
  void Stop() noexcept {
    {
      std::scoped_lock lock(mutex_);
      diagnostics_.Emit([&] {
        return VisualDiagnosticFact{
          .system = contracts::DiagnosticOwner::Upscale,
          .operation = VisualDiagnosticOperation::UpscaleStopRequested,
          .device = settings_.device,
          .generation = demand_,
          .context = {.observation_revision = state_.revision,
                      .source = visual_diagnostic_source({.frame = state_.input})}};
      });
      ++demand_;
      WithdrawLocked();
      AdvanceRevision();
    }
    worker_.RequestActiveStop();
    PublishChanged();
  }

  /// Stops the worker before dropping cached products and completing physical retirement.
  void Shutdown() noexcept {
    worker_.StopAndWait();
    {
      std::scoped_lock lock(mutex_);
      ResetProductsLocked();
      WithdrawLocked();
    }
    worker_.FinishStoppedRetirement();
  }

  /// Dispatches an upscale event without allowing observer failure to escape.
  void Publish(event_type event) noexcept {
    publish_visual_event_noexcept(events_, std::move(event));
  }

  /// Publishes the latest control state to interested observers.
  void PublishChanged() noexcept { Publish(event_type{UpscaleChanged{snapshot()}}); }

  /// Advances the monotonic revision used for upscale observations.
  void AdvanceRevision() {
    state_.revision = mmltk::common::types::advance_monotonic_identity(state_.revision);
  }

private:
  friend class UpscaleSystem;

  /// Clears busy status and the pending request under the state lock.
  void FinishPendingLocked() noexcept {
    state_.busy = false;
    state_.pending.reset();
  }

  /// Withdraws visible readiness, desired output and pending warm-up.
  void WithdrawLocked() noexcept {
    FinishPendingLocked();
    state_.ready = false;
    desired_.reset();
    warm_admitted_ = false;
  }

  /// Associates method failure with its source and closes the pending request.
  void FailMethodLocked(const UpscaleRequest& request) {
    auto& method = state_.methods[static_cast<std::size_t>(request.kernel)];
    method.failed = true;
    method.failure = request;
    FinishPendingLocked();
    AdvanceRevision();
  }

  /// Records failed initialization and invalidates the method's warm status.
  void InitializationFailedLocked(std::size_t index) noexcept {
    auto& method = state_.methods[index];
    method.initialization_failed = true;
    method.warm = false;
  }

  /// Drops the retained input request, document and source metadata together.
  void ResetInput() noexcept {
    input_request_.reset();
    input_document_.reset();
    input_image_metadata_.reset();
  }

  /// Releases all method results, selected output and associated input evidence.
  void ResetProductsLocked() {
    records_ = {};
    selected_ = {};
    document_.reset();
    ResetInput();
  }

  /// Constructs a device and demand observation for an upscale operation.
  [[nodiscard]] VisualDiagnosticFact Diagnostic(const VisualDiagnosticOperation operation,
                                                const std::uint64_t demand) const noexcept {
    return {.system = contracts::DiagnosticOwner::Upscale,
            .operation = operation,
            .device = settings_.device,
            .generation = demand};
  }

  /// Adds source, kernel and optional correlation data to a demand observation.
  [[nodiscard]] VisualDiagnosticFact RequestDiagnostic(
      const VisualDiagnosticOperation operation, const UpscaleRequest& request,
      const std::uint64_t demand, const contracts::DiagnosticLink link = {}) const noexcept {
    auto fact = Diagnostic(operation, demand);
    fact.value = request.source.revision;
    fact.detail = static_cast<std::uint64_t>(request.kernel);
    fact.context.source = visual_diagnostic_source({.frame = request.source});
    fact.context.demand.demand_generation = demand;
    fact.context.link = link;
    return fact;
  }

  /// Acquires a cancellable output candidate with optional baseline preservation and admission
  /// timing.
  mmltk::frameworks::gpu::SystemImageRuntime::OutputCandidate AcquireOutput(
      mmltk::frameworks::gpu::SystemImageRuntime& runtime, std::stop_token stop,
      mmltk::frameworks::gpu::SystemImageRuntime::CompletedOutput baseline = {},
      mmltk::frameworks::gpu::ImagePlanePreservation preservation =
          mmltk::frameworks::gpu::ImagePlanePreservation::All) {
    services::RuntimeDiagnosticSpan admission{
      diagnostics_, [&] {
        return visual_diagnostic_boundary(
            {.system = contracts::DiagnosticOwner::Upscale,
             .operation = VisualDiagnosticOperation::UpscaleOutputAdmissionStarted,
             .device = settings_.device},
            VisualDiagnosticOperation::UpscaleOutputAdmissionCompleted);
      }};
    auto candidate = runtime.AcquireOutput(stop, std::move(baseline), preservation);
    admission.Finish();
    return candidate;
  }

  // CLEANUP-IGNORE: The shared checked-borrow helper owns product validation; this sealed receiver still reads its
  // own typed readiness snapshot under its own mutex.
  /// Borrows the selected product or returns empty while output is unavailable.
  [[nodiscard]] mmltk::frameworks::gpu::BorrowedImageProductReadView BorrowFrame() const {
    mmltk::frameworks::gpu::ImageProductPool::Product committed;
    {
      std::scoped_lock lock(mutex_);
      if (!state_.ready)
        return {};
      committed = selected_;
    }
    return committed.Borrow();
  }

  /// Keeps a completed method result and its immutable source context together.
  struct Record final {
    /// Identifies the source and kernel that produced these pixels.
    UpscaleRequest request{};
    /// Pins the completed GPU product for reuse and selection.
    mmltk::frameworks::gpu::ImageProductPool::Product product{};
    /// Identifies the rendered revision and pixel geometry.
    VisualFrame frame{};
    /// Retains the annotation document scaled to the cached output dimensions.
    std::shared_ptr<const VisualDocument> document{};
    /// Preserves encoded input metadata for later presentation visits.
    std::shared_ptr<const mmltk::frameworks::serialization::wire::Value> image_metadata{};

    /// Requires valid pixels, identical source facts, matching kernel and exact output dimensions.
    [[nodiscard]] bool AvailableFor(const UpscaleRequest& source, UpscaleKernel kernel,
                                    VisualExtent target) const {
      return product.valid() && SameSource(request, source) && request.kernel == kernel &&
             frame.extent == target;
    }
  };

  /// Recomputes method availability and failure for the newly requested source.
  void RefreshAvailability(const Desired& desired) {
    for (std::size_t index = 0U; index < records_.size(); ++index) {
      const auto& record = records_[index];
      auto& method = state_.methods[index];
      method.available = record.AvailableFor(desired.request, static_cast<UpscaleKernel>(index),
                                             desired.geometry.target);
      method.failed = method.failure && SameSource(*method.failure, desired.request);
    }
  }

  /// Selects the cached product and installs its document, scene and geometry together.
  void Select(const Record& record, const Geometry& geometry) {
    auto scene = record.document->scene;
    worker_.SelectOutput(record.product);
    selected_ = record.product;
    state_.ready = true;
    state_.kernel = record.request.kernel;
    state_.input = record.request.source;
    state_.prepared_extent = geometry.prepared_extent;
    state_.prepared_content = geometry.prepared_content;
    state_.frame = record.frame;
    document_ = record.document;
    state_.scene = std::move(scene);
  }

  /// Defines visible device placement and maximum output size.
  VisualDeviceSettings settings_;
  /// Borrows a source document with pixels matching the requested frame.
  ExactVisualDocumentBorrower borrow_source_;
  /// Receives control updates and critical upscale failures.
  SystemEventSink<event_type> events_;
  /// Records optional observations for demand, warm-up and output admission.
  VisualDiagnosticSink diagnostics_{};
  /// Serializes request replacement, selection and public snapshot access.
  mutable std::mutex mutex_;
  /// Tracks current method statuses and selected display content.
  UpscaleSnapshot state_;
  /// Distinguishes current requests from superseded asynchronous work.
  std::uint64_t demand_ = 0U;
  /// Holds the requested source and geometry while output is desired.
  std::optional<Desired> desired_;
  /// Caches one completed output for each supported kernel.
  std::array<Record, kUpscaleKernelCount> records_{};
  /// Keeps the chosen product available for direct frame borrows.
  mmltk::frameworks::gpu::ImageProductPool::Product selected_;
  /// Identifies the source associated with retained input metadata.
  std::optional<UpscaleRequest> input_request_;
  /// Shares the document projected from input to output dimensions across methods for the same
  /// source.
  std::shared_ptr<const VisualDocument> input_document_;
  /// Retains the original image metadata across method changes.
  std::shared_ptr<const mmltk::frameworks::serialization::wire::Value> input_image_metadata_;
  /// Anchors the displayed scene to its immutable visual document.
  std::shared_ptr<const VisualDocument> document_;
  /// Allows the worker to continue servicing pending warm-up steps.
  bool warm_admitted_ = false;
  /// Prevents repeated warm-up of an already attempted size.
  bool warm_attempted_ = false;
  /// Tracks whether the shared warm-up initialization step ran.
  bool warm_initialized_ = false;
  /// Records the input pixel size requested for model preparation.
  VisualExtent warm_extent_{};
  /// Indexes the next method to warm on the visual worker.
  std::size_t warm_next_ = 0U;
  /// Owns serialized GPU work, cancellation and physical retirement.
  detail::VisualRuntimeOwner worker_;
};

// CLEANUP-IGNORE: The public Upscale facade forwards construction to its one private implementation owner.
UpscaleSystem::UpscaleSystem(
    const VisualDeviceSettings settings, VisualRuntimeFactory factory,
    ExactVisualDocumentBorrower borrow_source, SystemEventSink<event_type> events,
    // CLEANUP-IGNORE: Upscale construction forwards its own diagnostic sink at the pimpl boundary.
    VisualDiagnosticSink diagnostics)
    : impl_(std::make_unique<Impl>(settings, std::move(factory), std::move(borrow_source),
                                   std::move(events), diagnostics)) {
}

UpscaleSystem::~UpscaleSystem() = default;

void UpscaleSystem::Warm(const VisualExtent extent) noexcept {
  impl_->Warm(extent);
}

UpscaleSnapshot UpscaleSystem::Start(const UpscaleRequest request) {
  // CLEANUP-IGNORE: Upscale facade forwarding preserves its domain-specific receiver-owned transfer endpoint.
  return impl_->Start(request);
}

void UpscaleSystem::Stop() noexcept {
  // CLEANUP-IGNORE: Upscale facade forwarding preserves its void Stop semantics.
  impl_->Stop();
}

void UpscaleSystem::Shutdown() noexcept {
  impl_->Shutdown();
}

UpscaleSnapshot UpscaleSystem::snapshot() const {
  return impl_->snapshot();
}

VisualSourceObservation UpscaleSystem::ObserveSource() const {
  return visual_source::Observe(impl_->mutex_, impl_->state_);
}

std::optional<UpscaleImageMetadata> UpscaleSystem::ImageSnapshot(const VisualFrame& frame) const {
  return visual_source::ImageSnapshot(impl_->mutex_, impl_->state_, frame);
}

bool UpscaleSystem::VisitImageMetadata(const VisualSourceObservation& observation,
                                       ImageMetadataVisitor visit) const {
  UpscaleImageMetadata product;
  std::shared_ptr<const mmltk::frameworks::serialization::wire::Value> source;
  {
    std::scoped_lock lock(impl_->mutex_);
    if (!observation.valid() || visual_source::Observe(impl_->state_) != observation)
      return false;
    product = visual_source::ImageOf(impl_->state_);
    source = impl_->records_[static_cast<std::size_t>(product.kernel)].image_metadata;
  }
  return visit(product, source);
}

mmltk::frameworks::gpu::BorrowedImageProductReadView UpscaleSystem::BorrowFrame() const {
  return impl_->BorrowFrame();
}

detail::VisualRuntimeOwner& UpscaleSystem::WorkspaceOwner() const noexcept {
  return impl_->worker_;
}
template class VisualWorkspaceProducer<UpscaleSystem>;

VisualDocumentRead UpscaleSystem::BorrowDocument(const VisualFrame& frame) const {
  std::shared_ptr<const VisualDocument> document;
  mmltk::frameworks::gpu::ImageProductPool::Product product;
  {
    std::scoped_lock lock(impl_->mutex_);
    const auto found = std::ranges::find(impl_->records_, frame, &Impl::Record::frame);
    if (found == impl_->records_.end() || !found->product.valid())
      return {};
    document = found->document;
    product = found->product;
  }
  return {product.Borrow(), std::move(document)};
}

VisualRuntimeFactory make_native_upscale_runtime_factory(
    const VisualDeviceSettings settings,
    native_upscale::ImageUpscalerExecutionCheckpoint checkpoint) {
  if (!settings.valid())
    throw contracts::InvalidIntentError("Upscale device settings are invalid");
  return [settings, execution = resolve_visual_device_execution(settings),
          checkpoint = std::move(checkpoint)](auto revisions) {
    return make_visual_runtime(settings, execution, std::move(revisions), 4U,
                               std::make_unique<NativeUpscaleModel>(settings.device, checkpoint),
                               frameworks::gpu::DeviceContextMode::PrimaryInterop, {},
                               frameworks::gpu::ImageProductLayout::CleanAndSemantic);
  };
}
}  // namespace mmltk::controller

namespace mmltk::controller {
void UpscaleSystem::Input(WorkspaceMouse mouse) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.Accept(std::move(mouse), visual_source::kind,
                       impl_->worker_.stopped() ? "Upscale input is unavailable" : nullptr);
}

void UpscaleSystem::SetInputPeer(std::uint64_t epoch) {
  std::scoped_lock lock(impl_->mutex_);
  impl_->input_.SetPeer(epoch);
}
}  // namespace mmltk::controller
