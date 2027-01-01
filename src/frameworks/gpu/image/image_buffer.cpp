/// Use per-thread default stream semantics for image command submission.
#define CUDA_API_PER_THREAD_DEFAULT_STREAM
#include "image_buffer.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "device_context.h"
#include "image_failure.h"
#include "image_product_retirement.h"
#include "image_pixel_history.h"
#include "image_source_binding.h"
#include "frameworks/gpu/memory/dma_backing.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <cuda_runtime_api.h>
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "pch_std.h"
#include "common/types/generation.h"
#include <shared_mutex>
#include "pch_linux.h"
#include "common/io/noexcept_io.h"
#include "common/io/scoped_fd.h"
#include "common/system/execution_policy.h"

namespace mmltk::frameworks::gpu {
void ImageStreamSettlement::Join(const ImageStreamSettlement& other) noexcept {
  completion_reached = completion_reached && other.completion_reached;
  failure = combine_image_failures(failure, other.failure);
}

[[nodiscard]] std::uint64_t next_image_allocation_identity() {
  static std::atomic<std::uint64_t> next{1U};
  const auto value = common::types::try_increment_identity(next, 1U);
  if (!value)
    throw std::overflow_error("image allocation identity exhausted");
  return *value;
}

namespace {
/// Append opt-in image transfer diagnostics through a private descriptor.
class TransferTrace final {
public:
  /// Open the configured NUMA transfer trace for appending when requested.
  TransferTrace() {
    const auto* path = std::getenv("MMLTK_NUMA_TRANSFER_TRACE_FILE");
    if (path && *path)
      descriptor_.reset(::open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600));
  }

  /// Report whether the trace destination opened successfully.
  [[nodiscard]] bool enabled() const noexcept { return descriptor_.get() >= 0; }

  /// Write only complete positive-length records that fit the formatting buffer.
  void Write(const char* record, const int size, const std::size_t capacity) const noexcept {
    if (size > 0 && static_cast<std::size_t>(size) < capacity)
      mmltk::common::io::write_all_noexcept(descriptor_.get(),
                                            {record, static_cast<std::size_t>(size)});
  }

private:
  /// Own the trace descriptor until this diagnostic scope ends.
  mmltk::common::io::ScopedFd descriptor_;
};

/// Trace context ownership, current binding and thread identity only when enabled.
void LogContext(const char* operation, const void* owner, std::uintptr_t context, int device,
                DeviceContextMode mode) noexcept {
  const TransferTrace trace;
  if (!trace.enabled())
    return;
  CUcontext current = nullptr;
  const auto status = cuCtxGetCurrent(&current);
  char record[384];
  const int size = std::snprintf(
      record, sizeof(record),
      "{\"event\":\"image_context\",\"operation\":\"%s\",\"owner\":%llu,\"context\":%llu,"
      "\"current\":%llu,\"current_status\":%d,\"device\":%d,\"mode\":\"%s\",\"thread\":%d}\n",
      operation, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(owner)),
      static_cast<unsigned long long>(context),
      static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(current)),
      static_cast<int>(status), device,
      mode == DeviceContextMode::PrimaryInterop ? "primary" : "isolated",
      static_cast<int>(::gettid()));
  trace.Write(record, size, sizeof(record));
}

/// Record staged transfer size and receiver NUMA placement on the configured trace.
void LogStaging(const DeviceContext& receiver, int source_device, std::size_t bytes) noexcept {
  const TransferTrace trace;
  if (!trace.enabled())
    return;
  const auto* execution = receiver.execution();
  char record[256];
  const int size = std::snprintf(
      record, sizeof(record),
      "{\"event\":\"image_host_staging\",\"source_device\":%d,\"receiver_device\":%d,\"node\":%d,"
      "\"bytes\":%zu,"
      "\"completion\":\"source-event,synchronous-d2h,receiver-stream\"}\n",
      source_device, receiver.device(), execution ? execution->placement.numa_node : -1, bytes);
  trace.Write(record, size, sizeof(record));
}

/// Fallback diagnostic when CUDA provides no driver error description.
constexpr char kUnknownCudaError[] = "unknown CUDA error";

/// Convert a driver result to an exception pointer, leaving success empty.
[[nodiscard]] std::exception_ptr CudaFailure(const char* operation,
                                             const CUresult result) noexcept {
  if (result == CUDA_SUCCESS)
    return {};
  try {
    ensure_cuda_driver_ok(result, operation, kUnknownCudaError);
  } catch (...) {
    return std::current_exception();
  }
  return {};
}

/// Throw an execution failure preserving both initiating and settlement causes.
[[noreturn]] void ThrowExecutionFailure(const ImageCopyBackend::StreamSettlement& settled,
                                        std::exception_ptr initiating = {}) {
  throw ImageStreamExecutionFailure(combine_image_failures(std::move(initiating), settled.failure));
}

/// Record physical receiver completion before throwing on any settlement failure.
void SettleReceiver(ImageStream& stream, bool& completed) {
  const auto settled = stream.Settle();
  completed = settled.completion_reached;
  if (!settled.completion_reached || settled.failure)
    ThrowExecutionFailure(settled);
}

/// Trace the boundary where receiver copy failed and whether work finished.
void LogCopyFailure(const DeviceContext& receiver, const char* boundary,
                    const bool completion_reached) noexcept {
  const TransferTrace trace;
  if (!trace.enabled())
    return;
  char record[256];
  const int size =
      std::snprintf(record, sizeof(record),
                    "{\"event\":\"image_copy_failure\",\"boundary\":\"%s\",\"receiver_device\":%d,"
                    "\"completion_reached\":%s}\n",
                    boundary, receiver.device(), completion_reached ? "true" : "false");
  trace.Write(record, size, sizeof(record));
}

/// Correlate optional edit diagnostics with frame identity and competing reader counts.
void LogEditAdmission(const TransferTrace& trace, const ImageSourceBinding& binding, long aliases,
                      unsigned receivers, const char* stage, bool started) noexcept {
  if (!trace.enabled())
    return;
  char record[640];
  const int size =
      std::snprintf(record, sizeof(record),
                    "{\"event\":\"image_edit_admission\",\"stage\":\"%s\",\"session\":%llu,"
                    "\"source_ordinal\":%llu,\"revision\":%llu,"
                    "\"logical_readers\":%ld,\"physical_readers\":%u,\"receiver_reads\":%u,"
                    "\"transparent\":%s,\"started\":%s}\n",
                    stage, static_cast<unsigned long long>(binding.probe.session),
                    static_cast<unsigned long long>(binding.probe.ordinal),
                    static_cast<unsigned long long>(binding.probe.revision), aliases,
                    binding.read ? binding.read->lease.observed_readers() : 0U, receivers,
                    binding.transparent ? "true" : "false", started ? "true" : "false");
  trace.Write(record, size, sizeof(record));
}

/// Quarantine and retain the source view when stream completion cannot be confirmed.
template <typename ReadView>
ImageCopyBackend::StreamSettlement RetainUnsettledRead(ImageStream& stream, ReadView& source,
                                                       std::optional<ReadView>& retained) noexcept {
  const auto settled = stream.Settle();
  if (!settled.completion_reached) {
    source.Quarantine();
    retained.emplace(std::move(source));
  }
  return settled;
}

/// Exclude initialization, context and handle errors that prevent establishing a synchronization
/// boundary.
[[nodiscard]] constexpr bool CompletionBoundaryReached(const CUresult result) noexcept {
  switch (result) {
    case CUDA_ERROR_DEINITIALIZED:
    case CUDA_ERROR_NOT_INITIALIZED:
    case CUDA_ERROR_INVALID_CONTEXT:
    case CUDA_ERROR_INVALID_HANDLE:
      return false;
    default:
      return true;
  }
}

/// Implement image resource management and receiver-ordered transfers through the CUDA driver.
class NativeImageCopyBackend final : public ImageCopyBackend {
public:
  /// Retain a primary context or create and bind an isolated one without leaving an extra stack
  /// entry.
  [[nodiscard]] CreatedContext CreateContext(const int device,
                                             const DeviceContextMode mode) override {
    ensure_cuda_driver_ok(cuInit(0U), "initialize CUDA", kUnknownCudaError);
    CUdevice selected = 0;
    ensure_cuda_driver_ok(cuDeviceGet(&selected, device), "select CUDA device", kUnknownCudaError);
    CUcontext context = nullptr;
    if (mode == DeviceContextMode::PrimaryInterop)
      ensure_cuda_driver_ok(cuDevicePrimaryCtxRetain(&context, selected),
                            "retain CUDA primary context", kUnknownCudaError);
    else {
      ensure_cuda_driver_ok(cuCtxCreate(&context, nullptr, CU_CTX_SCHED_AUTO, selected),
                            "create CUDA context", kUnknownCudaError);
      try {
        // Creation pushes a stack entry, while every ordinary bind
        // replaces the top. Balance the push before leaving the new
        // owner current so later retirement cannot expose stale owners.
        CUcontext created = nullptr;
        ensure_cuda_driver_ok(cuCtxPopCurrent(&created), "detach new CUDA context",
                              kUnknownCudaError);
        ensure_cuda_driver_ok(cuCtxSetCurrent(context), "bind new CUDA context", kUnknownCudaError);
      } catch (...) {
        static_cast<void>(cuCtxDestroy(context));
        throw;
      }
    }
    return {.handle = reinterpret_cast<std::uintptr_t>(context), .native = context};
  }

  /// Destroy an isolated context or drop a primary reference according to creation mode.
  void DestroyContext(const int device, const DeviceContextMode mode,
                      const std::uintptr_t context) noexcept override {
    if (context == 0U)
      return;
    if (mode == DeviceContextMode::Isolated) {
      static_cast<void>(cuCtxDestroy(reinterpret_cast<CUcontext>(context)));
      return;
    }
    // A primary retain owns a reference without pushing a thread stack entry.
    CUdevice selected = 0;
    if (cuDeviceGet(&selected, device) == CUDA_SUCCESS)
      static_cast<void>(cuDevicePrimaryCtxRelease(selected));
  }

  /// Set the calling thread's driver context and report binding errors.
  void BindContext(const std::uintptr_t context) override {
    ensure_cuda_driver_ok(cuCtxSetCurrent(reinterpret_cast<CUcontext>(context)),
                          "bind CUDA context", kUnknownCudaError);
  }

  /// Bind the context and create a nonblocking CUDA stream.
  [[nodiscard]] std::uintptr_t CreateStream(const std::uintptr_t context) override {
    BindContext(context);
    CUstream stream = nullptr;
    ensure_cuda_driver_ok(cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING), "create CUDA stream",
                          kUnknownCudaError);
    return reinterpret_cast<std::uintptr_t>(stream);
  }

  /// Attempt destruction of a nonzero stream under its owning context.
  void DestroyStream(const std::uintptr_t context, const std::uintptr_t stream) noexcept override {
    // CLEANUP-IGNORE: A nullable handle and context binding precede distinct CUDA stream, event, and allocation destruction contracts.
    if (stream == 0U)
      return;
    static_cast<void>(cuCtxSetCurrent(reinterpret_cast<CUcontext>(context)));
    static_cast<void>(cuStreamDestroy(reinterpret_cast<CUstream>(stream)));
  }

  /// Create an event with timing disabled for ordering image operations.
  [[nodiscard]] std::uintptr_t CreateEvent(const std::uintptr_t context) override {
    BindContext(context);
    CUevent event = nullptr;
    // CLEANUP-IGNORE: CUDA events and streams have distinct driver types, flags, and destruction obligations.
    ensure_cuda_driver_ok(cuEventCreate(&event, CU_EVENT_DISABLE_TIMING), "create CUDA event",
                          kUnknownCudaError);
    return reinterpret_cast<std::uintptr_t>(event);
  }

  /// Dispose of a nonzero event after selecting its context.
  void DestroyEvent(const std::uintptr_t context, const std::uintptr_t event) noexcept override {
    // CLEANUP-IGNORE: A nullable handle and context binding precede distinct CUDA stream, event, and allocation destruction contracts.
    if (event == 0U)
      return;
    static_cast<void>(cuCtxSetCurrent(reinterpret_cast<CUcontext>(context)));
    static_cast<void>(cuEventDestroy(reinterpret_cast<CUevent>(event)));
  }

  /// Allocate pitched four-byte RGBA pixels and return their actual byte stride.
  [[nodiscard]] ImagePlaneView AllocatePlane(const std::uintptr_t context,
                                             const ImagePlaneKind kind, const std::uint32_t width,
                                             const std::uint32_t height) override {
    BindContext(context);
    CUdeviceptr data = 0U;
    std::size_t pitch = 0U;
    ensure_cuda_driver_ok(
        cuMemAllocPitch(&data, &pitch, static_cast<std::size_t>(width) * 4U, height, 16U),
        "allocate CUDA image plane", kUnknownCudaError);
    return {
      .data = data,
      // CLEANUP-IGNORE: The real device allocator and the test backend separately construct the canonical plane descriptor for their own storage.
      .descriptor =
          {
            .kind = kind,
            .format = ImageFormat::Rgba8,
            .width = width,
            .height = height,
            .pitch_bytes = pitch,
          },
    };
  }

  /// Free a nonzero device address under the owning CUDA context.
  void FreePlane(const std::uintptr_t context, const CUdeviceptr data) noexcept override {
    // CLEANUP-IGNORE: A nullable handle and context binding precede distinct CUDA stream, event, and allocation destruction contracts.
    if (data == 0U)
      return;
    static_cast<void>(cuCtxSetCurrent(reinterpret_cast<CUcontext>(context)));
    static_cast<void>(cuMemFree(data));
  }

  /// Asynchronously zero active bytes in each row without clearing pitch padding.
  void ClearPlane(const std::uintptr_t context, const std::uintptr_t stream,
                  const ImagePlaneView& plane) override {
    BindContext(context);
    ensure_cuda_driver_ok(cuMemsetD2D8Async(plane.data, plane.descriptor.pitch_bytes, 0U,
                                            plane.descriptor.row_bytes(), plane.descriptor.height,
                                            reinterpret_cast<CUstream>(stream)),
                          "clear CUDA image plane", kUnknownCudaError);
  }

  /// Require receiver placement and return shared access to its pinned host allocation.
  [[nodiscard]] std::shared_ptr<void> AllocatePinned(
      const std::uintptr_t receiver_context,
      const mmltk::common::system::ExecutionPlacement* placement,
      const std::size_t bytes) override {
    if (!placement)
      throw std::invalid_argument("image staging requires receiver placement");
    auto storage = std::make_shared<PinnedHostBuffer>(reinterpret_cast<CUcontext>(receiver_context),
                                                      *placement, true);
    storage->ensure_bytes(bytes);
    return std::shared_ptr<void>(storage, storage->data());
  }

  /// Query directional peer access after resolving both CUDA device ordinals.
  [[nodiscard]] bool CanAccessPeer(const int receiver, const int source) override {
    CUdevice receiver_device = 0;
    CUdevice source_device = 0;
    int accessible = 0;
    ensure_cuda_driver_ok(cuDeviceGet(&receiver_device, receiver), "select receiver CUDA device",
                          kUnknownCudaError);
    ensure_cuda_driver_ok(cuDeviceGet(&source_device, source), "select source CUDA device",
                          kUnknownCudaError);
    ensure_cuda_driver_ok(cuDeviceCanAccessPeer(&accessible, receiver_device, source_device),
                          "query CUDA peer access", kUnknownCudaError);
    return accessible != 0;
  }

  /// Enqueue a source completion dependency on the receiving CUDA stream.
  void WaitEvent(const std::uintptr_t receiver_context, const std::uintptr_t receiver_stream,
                 const std::uintptr_t source_event) override {
    BindContext(receiver_context);
    ensure_cuda_driver_ok(cuStreamWaitEvent(reinterpret_cast<CUstream>(receiver_stream),
                                            reinterpret_cast<CUevent>(source_event), 0U),
                          "wait for source image", kUnknownCudaError);
  }

  /// Submit a same-device copy with explicit source and destination contexts.
  void CopySameDevice(const std::uintptr_t context, const std::uintptr_t stream,
                      const ImagePlaneView& destination, const std::uintptr_t source_context,
                      const ImagePlaneView& source) override {
    CopyDevice(context, stream, destination, source_context, source, "copy same-device image");
  }

  /// Enqueue a cross-device transfer under the receiver's context.
  void CopyPeer(const std::uintptr_t receiver_context, const std::uintptr_t receiver_stream,
                const int, const ImagePlaneView& destination, const std::uintptr_t source_context,
                const int, const ImagePlaneView& source) override {
    CopyDevice(receiver_context, receiver_stream, destination, source_context, source,
               "copy peer image");
  }

  /// Synchronously stage source rows into the supplied pitched host buffer.
  void CopyDeviceToHost(const std::uintptr_t source_context, const ImagePlaneView& source,
                        void* const destination, const std::size_t destination_pitch) override {
    BindContext(source_context);
    CUDA_MEMCPY2D copy{};
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = source.data;
    copy.srcPitch = source.descriptor.pitch_bytes;
    copy.dstMemoryType = CU_MEMORYTYPE_HOST;
    copy.dstHost = destination;
    copy.dstPitch = destination_pitch;
    copy.WidthInBytes = source.descriptor.row_bytes();
    copy.Height = source.descriptor.height;
    ensure_cuda_driver_ok(cuMemcpy2D(&copy), "stage source image", kUnknownCudaError);
  }

  /// Upload pitched staging rows asynchronously on the receiver's stream.
  void CopyHostToDevice(const std::uintptr_t receiver_context, const std::uintptr_t receiver_stream,
                        const void* const source, const std::size_t source_pitch,
                        const ImagePlaneView& destination) override {
    BindContext(receiver_context);
    CUDA_MEMCPY2D copy{};
    copy.srcMemoryType = CU_MEMORYTYPE_HOST;
    copy.srcHost = source;
    copy.srcPitch = source_pitch;
    copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.dstDevice = destination.data;
    copy.dstPitch = destination.descriptor.pitch_bytes;
    copy.WidthInBytes = destination.descriptor.row_bytes();
    copy.Height = destination.descriptor.height;
    ensure_cuda_driver_ok(cuMemcpy2DAsync(&copy, reinterpret_cast<CUstream>(receiver_stream)),
                          "copy staged image", kUnknownCudaError);
  }

  /// Record completion after preceding operations on the bound CUDA stream.
  void RecordEvent(const std::uintptr_t context, const std::uintptr_t stream,
                   const std::uintptr_t event) override {
    BindContext(context);
    ensure_cuda_driver_ok(
        cuEventRecord(reinterpret_cast<CUevent>(event), reinterpret_cast<CUstream>(stream)),
        "record image completion", kUnknownCudaError);
  }

  /// Block for event completion and throw on driver error.
  void SynchronizeEvent(const std::uintptr_t context, const std::uintptr_t event) override {
    BindContext(context);
    ensure_cuda_driver_ok(cuEventSynchronize(reinterpret_cast<CUevent>(event)),
                          "synchronize image event", kUnknownCudaError);
  }

  /// Register a CUDA callback forwarding status to owner-retained notification storage.
  void NotifyStream(std::uintptr_t context, std::uintptr_t stream,
                    StreamNotification& notification) override {
    BindContext(context);
    ensure_cuda_driver_ok(cuStreamAddCallback(
                              reinterpret_cast<CUstream>(stream),
                              [](CUstream, CUresult status, void* value) {
                                static_cast<StreamNotification*>(value)->Notify(status);
                              },
                              &notification, 0U),
                          "enqueue image completion notification", kUnknownCudaError);
  }

  /// Bind and synchronize the stream, distinguishing failure from lack of physical completion.
  StreamSettlement SettleStream(const std::uintptr_t context,
                                const std::uintptr_t stream) noexcept override {
    const auto bound = cuCtxSetCurrent(reinterpret_cast<CUcontext>(context));
    if (bound != CUDA_SUCCESS)
      return {.failure = CudaFailure("bind CUDA context for stream settlement", bound)};
    const auto settled = cuStreamSynchronize(reinterpret_cast<CUstream>(stream));
    return {
      .completion_reached = CompletionBoundaryReached(settled),
      .failure = CudaFailure("synchronize image stream", settled),
    };
  }

private:
  /// Submit a depth-one peer copy respecting both pitches and context identities.
  void CopyDevice(const std::uintptr_t receiver_context, const std::uintptr_t receiver_stream,
                  const ImagePlaneView& destination, const std::uintptr_t source_context,
                  const ImagePlaneView& source, const char* const operation) {
    BindContext(receiver_context);
    CUDA_MEMCPY3D_PEER copy{};
    copy.srcMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.srcDevice = source.data;
    copy.srcPitch = source.descriptor.pitch_bytes;
    copy.srcContext = reinterpret_cast<CUcontext>(source_context);
    copy.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    copy.dstDevice = destination.data;
    copy.dstPitch = destination.descriptor.pitch_bytes;
    copy.dstContext = reinterpret_cast<CUcontext>(receiver_context);
    copy.WidthInBytes = source.descriptor.row_bytes();
    copy.Height = source.descriptor.height;
    copy.Depth = 1U;
    ensure_cuda_driver_ok(cuMemcpy3DPeerAsync(&copy, reinterpret_cast<CUstream>(receiver_stream)),
                          operation, kUnknownCudaError);
  }
};
}  // namespace

std::shared_ptr<ImageCopyBackend> cuda_image_copy_backend() {
  static std::shared_ptr<ImageCopyBackend> backend = std::make_shared<NativeImageCopyBackend>();
  return backend;
}

std::optional<DeviceExecution> ImageCopyBackend::ResolveExecution(int device, int numa_node) {
  return resolve_device_execution(device, mmltk::common::system::NumaTopology::Capture(),
                                  numa_node);
}

/// Retain one backend-created context and the placement used to construct it.
struct DeviceContext::State final {
  /// Validate the ordinal and placement, then create a nonzero handle under the compute policy.
  State(const int selected, std::shared_ptr<ImageCopyBackend> implementation,
        const DeviceContextMode selected_mode, int numa_node,
        std::optional<DeviceExecution> selected_execution)
      : device(selected), mode(selected_mode), backend(std::move(implementation)) {
    if (device < 0 || !backend)
      throw std::invalid_argument("image device context is unavailable");
    execution = selected_execution ? std::move(selected_execution)
                                   : backend->ResolveExecution(device, numa_node);
    std::optional<mmltk::common::system::ScopedExecutionPolicy> policy;
    if (execution) {
      if (execution->device != device)
        throw std::invalid_argument("image context placement device mismatch");
      policy.emplace(
          mmltk::common::system::ExecutionPolicyRequest::compute_group(execution->placement));
    }
    owned = backend->CreateContext(device, mode);
    if (owned.handle == 0U)
      throw std::runtime_error("image device context creation returned no context");
    LogContext("created", this, owned.handle, device, mode);
  }

  /// Release the backend context when the last shared reference disappears.
  ~State() {
    LogContext("destroy", this, owned.handle, device, mode);
    backend->DestroyContext(device, mode, owned.handle);
  }

  /// Device selected for all resources created by this state.
  int device = -1;
  /// Acquisition policy determining how the context must be released.
  DeviceContextMode mode = DeviceContextMode::Isolated;
  /// Retained implementation responsible for every owned handle.
  std::shared_ptr<ImageCopyBackend> backend;
  /// Backend handle and optional native CUDA identity.
  ImageCopyBackend::CreatedContext owned{};
  /// Resolved host placement, absent when unsupported by the backend.
  std::optional<DeviceExecution> execution;
};

DeviceContext::DeviceContext(const int device, std::shared_ptr<ImageCopyBackend> backend,
                             const DeviceContextMode mode, int numa_node,
                             std::optional<DeviceExecution> execution)
    : state_(std::make_shared<State>(device, std::move(backend), mode, numa_node,
                                     std::move(execution))) {
}

DeviceContext::~DeviceContext() = default;

int DeviceContext::device() const noexcept {
  return state_->device;
}

CUcontext DeviceContext::native_context() const noexcept {
  return state_->owned.native;
}

const DeviceExecution* DeviceContext::execution() const noexcept {
  return state_->execution ? &*state_->execution : nullptr;
}

bool DeviceContext::SharesCudaContext(const DeviceContext& other) const noexcept {
  return state_ && other.state_ && state_->owned.native &&
         state_->owned.native == other.state_->owned.native &&
         state_->device == other.state_->device;
}

void DeviceContext::Bind() const {
  LogContext("bind", state_.get(), state_->owned.handle, state_->device, state_->mode);
  state_->backend->BindContext(state_->owned.handle);
}

std::uintptr_t DeviceContext::CreateEvent() const {
  const auto event = state_->backend->CreateEvent(state_->owned.handle);
  if (event == 0U)
    throw std::runtime_error("image completion event creation returned no event");
  return event;
}

void DeviceContext::ValidateSelection(int device, const std::shared_ptr<ImageCopyBackend>& backend,
                                      DeviceContextMode mode, int numa_node,
                                      const std::optional<DeviceExecution>& execution) const {
  if (state_->device != device || state_->mode != mode || (backend && backend != state_->backend) ||
      (execution && (!state_->execution || *execution != *state_->execution)) ||
      (numa_node >= 0 &&
       (!state_->execution || state_->execution->placement.numa_node != numa_node)))
    throw std::invalid_argument("adopted image context does not match selected ownership");
}

DeviceContext DeviceContext::OnDevice(int device, std::optional<DeviceExecution> execution) const {
  if (execution && execution->device != device)
    throw std::invalid_argument("display execution device mismatch");
  if (device == this->device())
    return *this;
  return DeviceContext(device, state_->backend, DeviceContextMode::PrimaryInterop, -1,
                       std::move(execution));
}

void DeviceContext::DestroyEvent(std::uintptr_t event) const noexcept {
  if (event != 0U)
    state_->backend->DestroyEvent(state_->owned.handle, event);
}

void ImageCopyBackend::StreamNotification::Notify(CUresult status) noexcept {
  std::scoped_lock lock(return_mutex_);
  status_.store(status, std::memory_order_release);
  try {
    wake_();
  } catch (...) {
  }
  completed_ = true;
  returned_.notify_all();
}

/// Keep callback storage and its CUDA context alive until settlement is proved.
struct ImageStream::NotificationState final {
  /// Retain the supplying context before registering any callbacks.
  explicit NotificationState(DeviceContext retained) : context(std::move(retained)) {}

  /// Execution context required for safe callback lifetime.
  DeviceContext context;
  /// Stable callback target reused only after physical completion and return.
  ImageCopyBackend::StreamNotification callback;
  /// Prevent a second notification while the first awaits settlement.
  bool armed = false;
  /// Reservation for retaining an unresolved callback and its context.
  ReservedCudaRetirement terminal;
};

void ImageStream::Record(std::uintptr_t event) {
  context_.state_->backend->RecordEvent(context_.state_->owned.handle, stream_, event);
}

void ImageStream::Notify(std::function<void()> wake) {
  if (!wake)
    throw std::invalid_argument("image completion notification is empty");
  if (!notification_)
    notification_ = std::make_shared<NotificationState>(context_);
  if (notification_->armed)
    throw std::logic_error("image completion notification is awaiting settlement");
  auto& callback = notification_->callback;
  callback.wake_ = std::move(wake);
  callback.status_.store(CUDA_SUCCESS, std::memory_order_relaxed);
  callback.completed_ = false;
  notification_->armed = true;
  try {
    context_.state_->backend->NotifyStream(context_.state_->owned.handle, stream_, callback);
  } catch (...) {
    notification_->armed = false;
    callback.wake_ = {};
    throw;
  }
}

void ImageStream::AwaitEvent(std::uintptr_t event) {
  context_.state_->backend->WaitEvent(context_.state_->owned.handle, stream_, event);
}

ImageStream::ImageStream(DeviceContext context) : context_(std::move(context)) {
  stream_ = context_.state_->backend->CreateStream(context_.state_->owned.handle);
  if (stream_ == 0U)
    throw std::runtime_error("image stream creation returned no stream");
}

ImageStream::~ImageStream() {
  Close();
}

void ImageStream::Close() noexcept {
  if (notification_ && notification_->armed && !Settle().completion_reached) {
    // The existing stream boundary retains the callback and its context
    // when even terminal CUDA completion cannot establish safe release.
    auto retained = std::move(notification_);
    auto retention = std::move(retained->terminal.lease);
    std::move(retention).Install(TerminalCudaCustody::Share(std::move(retained)), cudaErrorUnknown);
    stream_ = 0U;
    return;
  }
  if (stream_ != 0U)
    context_.state_->backend->DestroyStream(context_.state_->owned.handle, stream_);
  stream_ = 0U;
  notification_.reset();
}

ImageStream::ImageStream(ImageStream&& other) noexcept
    : context_(std::move(other.context_)),
      stream_(std::exchange(other.stream_, 0U)),
      settlement_failure_(std::move(other.settlement_failure_)),
      notification_(std::move(other.notification_)) {
}

ImageStream& ImageStream::operator=(ImageStream&& other) noexcept {
  if (this == &other)
    return *this;
  Close();
  context_ = std::move(other.context_);
  stream_ = std::exchange(other.stream_, 0U);
  settlement_failure_ = std::move(other.settlement_failure_);
  notification_ = std::move(other.notification_);
  return *this;
}

void ImageStream::Synchronize() {
  const auto settled = Settle();
  if (!settled.completion_reached || settled.failure)
    ThrowExecutionFailure(settled);
}

void ImageStream::ClearPlane(const ImagePlaneView& plane) {
  context_.state_->backend->ClearPlane(context_.state_->owned.handle, stream_, plane);
}

ImageCopyBackend::StreamSettlement ImageStream::Settle() noexcept {
  auto settled = context_.state_->backend->SettleStream(context_.state_->owned.handle, stream_);
  if (notification_ && notification_->armed) {
    auto& callback = notification_->callback;
    std::unique_lock<std::mutex> returned;
    if (settled.completion_reached) {
      returned = std::unique_lock(callback.return_mutex_);
      callback.returned_.wait(returned, [&callback] { return callback.completed_; });
    }
    const auto status = callback.status_.exchange(CUDA_SUCCESS, std::memory_order_acq_rel);
    // Translate on the ordinary owner, never inside the CUDA callback.
    settled.failure = combine_image_failures(
        CudaFailure("image stream completion notification", status), settled.failure);
    if (settled.completion_reached) {
      notification_->armed = false;
      callback.wake_ = {};
    }
  }
  if ((!settled.completion_reached || settled.failure) &&
      !is_image_execution_failure(settled.failure)) {
    try {
      throw ImageStreamExecutionFailure(settled.failure);
    } catch (...) {
      settled.failure = std::current_exception();
    }
  }
  settlement_failure_ = combine_image_failures(settlement_failure_, settled.failure);
  return {.completion_reached = settled.completion_reached, .failure = settlement_failure_};
}

void ImageStream::RethrowAfterSettlement(std::exception_ptr submission) {
  const auto settled = Settle();
  if (!settled.completion_reached || settled.failure)
    ThrowExecutionFailure(settled, submission);
  std::rethrow_exception(submission);
}

/// Serialize one plane's publication and retain its event, memory and staging allocations.
struct ImageBuffer::State final {
  /// Create a nonzero completion event in the selected context.
  explicit State(DeviceContext selected) : context(std::move(selected)) {
    completion = context.state_->backend->CreateEvent(context.state_->owned.handle);
    if (completion == 0U)
      throw std::runtime_error("image completion event creation returned no event");
  }

  /// Wait for exclusive access before releasing owned planes, staging storage and the event.
  ~State() {
    std::unique_lock lock(access);
    if (plane.data != 0U && !external_storage && !source.typed())
      context.state_->backend->FreePlane(context.state_->owned.handle, plane.data);
    if (reusable_plane.data != 0U)
      context.state_->backend->FreePlane(context.state_->owned.handle, reusable_plane.data);
    staging_owner.reset();
    context.state_->backend->DestroyEvent(context.state_->owned.handle, completion);
  }

  /// Invalidate the published revision and return its successor, rejecting exhaustion or unsettled
  /// readers.
  [[nodiscard]] std::uint64_t BeginWrite() {
    if (unsettled_source)
      throw std::runtime_error("image receiver retains an unsettled source");
    if (revision == std::numeric_limits<std::uint64_t>::max())
      throw std::overflow_error("image revision exhausted");
    const auto next = revision + 1U;
    revision = 0U;
    return next;
  }

  /// Adopt a valid externally owned plane and assign the stable buffer owner identity.
  void Bind(ImagePlaneView image, ImageSourceBinding read = {}, std::shared_ptr<void> layer = {}) {
    if (unavailable.load(std::memory_order_acquire) || !image.valid() || (!read.typed() && !layer))
      throw std::runtime_error("invalid external image plane");
    if (plane.data && !source.typed() && !external_storage)
      context.state_->backend->FreePlane(context.state_->owned.handle, plane.data);
    source = std::move(read);
    external_storage = std::move(layer);
    borrowed = true;
    image.allocation.owner = allocation_owner;
    plane = image;
    capacity_width = image.descriptor.width;
    capacity_height = image.descriptor.height;
    external_bytes = external_storage ? image.descriptor.pitch_bytes * capacity_height : 0;
  }

  /// Drop borrowed views and capacity accounting without freeing external device memory directly.
  void ReleaseBorrowed() noexcept {
    if (borrowed) {
      plane = {};
      source = {};
      external_storage.reset();
      borrowed = false;
      external_bytes = capacity_width = capacity_height = 0;
    }
  }

  /// Reuse adequate storage or allocate a larger matching plane before retiring its predecessor.
  void EnsurePlane(const ImagePlaneKind kind, const std::uint32_t width,
                   const std::uint32_t height) {
    if (unavailable.load(std::memory_order_acquire))
      throw std::runtime_error("image storage is quarantined");
    ReleaseBorrowed();
    source = {};
    if (plane.data != 0U && capacity_width >= width && capacity_height >= height &&
        plane.descriptor.kind == kind) {
      plane.descriptor.width = width;
      plane.descriptor.height = height;
      return;
    }
    const std::uint32_t next_width = std::max(capacity_width, width);
    const std::uint32_t next_height = std::max(capacity_height, height);
    const auto identity = next_image_allocation_identity();
    ImagePlaneView candidate = context.state_->backend->AllocatePlane(
        context.state_->owned.handle, kind, next_width, next_height);
    if (!candidate.valid())
      throw std::runtime_error("image plane allocation returned an invalid plane");
    candidate.allocation = {identity, next_width, next_height, allocation_owner};
    if (plane.data != 0U && !external_storage)
      context.state_->backend->FreePlane(context.state_->owned.handle, plane.data);
    external_storage.reset();
    external_bytes = 0U;
    plane = candidate;
    capacity_width = next_width;
    capacity_height = next_height;
    plane.descriptor.width = width;
    plane.descriptor.height = height;
  }

  /// Grow receiver-local pinned staging only when the requested byte count exceeds capacity.
  void EnsureStaging(const std::size_t bytes) {
    if (staging_bytes >= bytes)
      return;
    const auto* execution = context.execution();
    auto candidate = context.state_->backend->AllocatePinned(
        context.state_->owned.handle, execution ? &execution->placement : nullptr, bytes);
    if (candidate == nullptr)
      throw std::runtime_error("pinned staging allocation returned no memory");
    staging_owner.reset();
    staging_owner = std::move(candidate);
    staging = staging_owner.get();
    staging_bytes = bytes;
  }

  /// Creating context for allocation, transfer and release.
  DeviceContext context;
  /// Persistent buffer identity shared by successive physical allocations.
  const std::uint64_t allocation_owner = next_image_allocation_identity();
  /// Exclude plane mutation while readers hold shared locks.
  mutable std::shared_mutex access;
  /// Prevent access after storage has been quarantined.
  std::atomic_bool unavailable{false};
  /// Current pixel address and logical descriptor.
  ImagePlaneView plane{};
  /// Owned allocation retained for reuse across temporary external bindings.
  ImagePlaneView reusable_plane{};
  /// Source lease or saved image supporting a borrowed clean plane.
  ImageSourceBinding source{};
  /// Identify views whose storage comes from another owner.
  bool borrowed{};
  /// Retain backing storage supplied separately from the source lease.
  std::shared_ptr<void> external_storage;
  /// Hold external memory while prior GPU access remains unresolved.
  std::shared_ptr<void> unsettled_external_storage;
  /// Byte extent charged to the retained external layer.
  std::size_t external_bytes = 0U;
  /// Own reusable pinned memory for nonpeer transfers.
  std::shared_ptr<void> staging_owner;
  /// Host address borrowed from the retained staging owner.
  void* staging = nullptr;
  /// Current pinned staging capacity in bytes.
  std::size_t staging_bytes = 0U;
  /// Retained allocation width in pixels.
  std::uint32_t capacity_width = 0U;
  /// Retained allocation height in pixels.
  std::uint32_t capacity_height = 0U;
  /// Event ordering subsequent readers after the last published write.
  std::uintptr_t completion = 0U;
  /// Readable publication number, zero during replacement.
  std::uint64_t revision = 0U;
  /// Retain an incoming plane whose receiver work cannot be proved complete.
  std::optional<BorrowedImageReadView> unsettled_source;
};

/// Hold one plane stable and preserve any encompassing product transaction.
struct BorrowedImageReadView::Lease final {
  /// Capture the product generation or pre-lock plane revision, then take shared plane access or
  /// try once.
  explicit Lease(std::shared_ptr<ImageBuffer::State> owner,
                 const std::uintptr_t product_completion = 0U,
                 std::shared_ptr<void> shared_product_lease = {},
                 const std::uint64_t product_generation = 0U,
                 std::shared_lock<std::shared_mutex>* shared_product_lock = nullptr,
                 std::shared_ptr<const std::function<void()>> availability_callback = {},
                 bool nonblocking = false)
      : state(std::move(owner)),
        completion(product_completion == 0U ? state->completion : product_completion),
        product_lease(std::move(shared_product_lease)),
        product_lock(shared_product_lock),
        lock(state->access, std::defer_lock),
        revision(product_lease ? product_generation : state->revision),
        availability(std::move(availability_callback)) {
    if (nonblocking)
      static_cast<void>(lock.try_lock());
    else
      lock.lock();
  }

  /// Release shared access before dropping the retained plane state.
  ~Lease() {
    if (lock.owns_lock()) {
      lock.unlock();
      state.reset();
    }
  }

  /// Shared buffer state keeping physical storage alive.
  std::shared_ptr<ImageBuffer::State> state;
  /// Product completion event when present, otherwise the plane event.
  std::uintptr_t completion = 0U;
  /// Keep the containing product's transaction alive for an extracted plane.
  std::shared_ptr<void> product_lease;
  /// Borrow the transaction lock retained by the product lease.
  std::shared_lock<std::shared_mutex>* product_lock = nullptr;
  /// Shared access preventing replacement during this read.
  std::shared_lock<std::shared_mutex> lock;
  /// Product generation or scalar revision sampled before locking the plane.
  std::uint64_t revision = 0U;
  /// Wake target for storage availability after reader release.
  std::shared_ptr<const std::function<void()>> availability;
};

BorrowedImageReadView::BorrowedImageReadView() noexcept = default;
BorrowedImageReadView::~BorrowedImageReadView() = default;

BorrowedImageReadView::BorrowedImageReadView(std::unique_ptr<Lease> lease) noexcept
    : lease_(std::move(lease)) {
}

BorrowedImageReadView::BorrowedImageReadView(BorrowedImageReadView&&) noexcept = default;
BorrowedImageReadView& BorrowedImageReadView::operator=(BorrowedImageReadView&&) noexcept = default;

bool BorrowedImageReadView::valid() const noexcept {
  return lease_ && !lease_->state->unavailable.load(std::memory_order_acquire) &&
         lease_->state->plane.valid() && lease_->revision != 0U;
}

int BorrowedImageReadView::device() const noexcept {
  return valid() ? lease_->state->context.device() : -1;
}

bool BorrowedImageReadView::UsesContext(const DeviceContext& context) const noexcept {
  return valid() && lease_->state->context == context;
}

DeviceContext BorrowedImageReadView::context() const {
  if (!valid())
    throw std::invalid_argument("image read context is unavailable");
  return lease_->state->context;
}

std::uint64_t BorrowedImageReadView::revision() const noexcept {
  return valid() ? lease_->revision : 0U;
}

ImagePlaneView BorrowedImageReadView::plane() const noexcept {
  return valid() ? lease_->state->plane : ImagePlaneView{};
}

const ImageSourceBinding* BorrowedImageReadView::source() const noexcept {
  return valid() && lease_->state->source.typed() ? &lease_->state->source : nullptr;
}

const ImageSourceBinding& BorrowedImageReadView::binding() const {
  if (!valid())
    throw std::invalid_argument("image binding expired");
  return lease_->state->source;
}

void BorrowedImageReadView::Quarantine() noexcept {
  if (auto* binding = source())
    binding->pool()->Quarantine();
  if (!lease_)
    return;
  lease_->state->unavailable.store(true, std::memory_order_release);
  if (lease_->lock.owns_lock())
    lease_->lock.unlock();
  if (lease_->product_lock && lease_->product_lock->owns_lock())
    lease_->product_lock->unlock();
  if (lease_->availability) {
    try {
      (*lease_->availability)();
    } catch (...) {
    }
  }
}

ImageBuffer::ImageBuffer(DeviceContext context)
    : state_(std::make_shared<State>(std::move(context))) {
}

ImageBuffer::~ImageBuffer() {
  if (!state_)
    return;
  std::unique_lock retirement(state_->access);
}

ImageBuffer::ImageBuffer(ImageBuffer&&) noexcept = default;

ImageBuffer& ImageBuffer::operator=(ImageBuffer&& other) noexcept {
  if (this != &other) {
    auto retired = std::move(state_);
    if (retired) {
      std::unique_lock retirement(retired->access);
    }
    state_ = std::move(other.state_);
  }
  return *this;
}

void ImageBuffer::Write(ImageStream& stream, const ImagePlaneKind kind, const std::uint32_t width,
                        const std::uint32_t height,
                        const std::function<void(ImagePlaneView, std::uintptr_t)>& submit) {
  if (width == 0U || height == 0U || !submit)
    throw std::invalid_argument("image write request is invalid");
  if (stream.context_.state_ != state_->context.state_)
    throw std::invalid_argument("image stream does not belong to the buffer context");
  std::unique_lock lock(state_->access);
  const auto next_revision = state_->BeginWrite();
  state_->EnsurePlane(kind, width, height);
  submit(state_->plane, stream.stream_);
  state_->context.state_->backend->RecordEvent(state_->context.state_->owned.handle, stream.stream_,
                                               state_->completion);
  state_->revision = next_revision;
}

namespace {
/// Choose and settle a transfer while tracking whether the source may still be accessed.
struct ReceiverTransfer final {
  /// Implementation issuing copies and event dependencies.
  ImageCopyBackend& backend;
  /// Receiving stream used for ordered device submissions.
  ImageStream& stream;
  /// Borrow the receiver's context to resolve placement and device identity.
  const DeviceContext& receiver_context;
  /// Backend context handle owning the destination.
  std::uintptr_t receiver_handle;
  /// Backend context handle required for source reads.
  std::uintptr_t source_handle;
  /// CUDA ordinal supplying the pixels.
  int source_device;
  /// Selected copy route, initially local to one device.
  ImageCopyPath path = ImageCopyPath::SameDevice;
  /// Track whether a failed operation could have submitted source reads.
  bool reads_submitted = false;
  /// Record confirmed settlement independently of any reported execution error.
  bool receiver_completed = false;

  /// Choose peer or staged transfer across devices, rejecting cross-device typed conversion.
  void Select(const ImageSourceBinding* binding, const char* cross_device_error) {
    if (receiver_context.device() == source_device)
      return;
    if (binding)
      throw std::runtime_error(cross_device_error);
    path = backend.CanAccessPeer(receiver_context.device(), source_device)
               ? ImageCopyPath::Peer
               : ImageCopyPath::PinnedStaging;
  }

  /// Synchronize the source event for staging or queue a receiver-stream dependency.
  void Await(const std::uintptr_t producer_event) const {
    if (path == ImageCopyPath::PinnedStaging)
      backend.SynchronizeEvent(source_handle, producer_event);
    else
      stream.AwaitEvent(producer_event);
  }

  // Product copies have already awaited the producer before initializing missing
  // planes. Scalar copies must first validate conversion or reserve staging.
  /// Convert a local typed source or transfer clipped image regions through the selected route.
  ImageCopyPath Copy(ImageBuffer::State& receiver, const ImagePlaneView source_plane,
                     const ImageSourceBinding* binding,
                     const ImageWorkspaceCoverage* display_coverage,
                     const std::optional<std::uintptr_t> scalar_event = {}) {
    if (binding) {
      if (path != ImageCopyPath::SameDevice || !binding->valid() ||
          !binding->pool()->current_context())
        throw std::runtime_error(scalar_event
                                     ? "typed image consumer requires the admitted local context"
                                     : "typed conversion cannot access the selected context");
      if (scalar_event)
        Await(*scalar_event);
      reads_submitted = true;
      binding->convert(source_plane, receiver.plane, stream.native_handle());
      return ImageCopyPath::Conversion;
    }
    // Keep original coordinates/pitches in storage and finalizer views.
    // Only the backend transfer descriptors are cropped.
    const auto visit = [&](const auto& copy) {
      if (!display_coverage || display_coverage->full_image) {
        copy(receiver.plane, source_plane);
        return;
      }
      for (const auto region : display_coverage->regions) {
        const auto left = std::clamp<std::int64_t>(region.x1, 0, source_plane.descriptor.width);
        const auto top = std::clamp<std::int64_t>(region.y1, 0, source_plane.descriptor.height);
        const auto right = std::clamp<std::int64_t>(region.x2, 0, source_plane.descriptor.width);
        const auto bottom = std::clamp<std::int64_t>(region.y2, 0, source_plane.descriptor.height);
        if (right <= left || bottom <= top)
          continue;
        const auto crop = [&](ImagePlaneView plane) {
          const auto row = static_cast<std::size_t>(top);
          const auto column = static_cast<std::size_t>(left) * 4U;
          if (row >
              (std::numeric_limits<std::size_t>::max() - column) / plane.descriptor.pitch_bytes)
            throw std::overflow_error("display transfer offset exceeds addressable memory");
          const auto offset = row * plane.descriptor.pitch_bytes + column;
          if (offset > std::numeric_limits<CUdeviceptr>::max() - plane.data)
            throw std::overflow_error("display transfer address exceeds addressable memory");
          plane.data += offset;
          plane.descriptor.width = static_cast<std::uint32_t>(right - left);
          plane.descriptor.height = static_cast<std::uint32_t>(bottom - top);
          return plane;
        };
        copy(crop(receiver.plane), crop(source_plane));
      }
    };
    if (path == ImageCopyPath::PinnedStaging) {
      std::size_t bytes = 0U;
      visit([&](const auto&, const ImagePlaneView& plane) {
        const auto row_bytes = plane.descriptor.row_bytes();
        if (plane.descriptor.height > (std::numeric_limits<std::size_t>::max() - bytes) / row_bytes)
          throw std::overflow_error("staged image byte size exceeds addressable memory");
        bytes += row_bytes * plane.descriptor.height;
      });
      if (bytes != 0U) {
        receiver.EnsureStaging(bytes);
        LogStaging(receiver_context, source_device, bytes);
      }
    }
    if (scalar_event)
      Await(*scalar_event);
    std::size_t staging_offset = 0U;
    ImageCopyPath result{};
    visit([&](const ImagePlaneView& destination, const ImagePlaneView& input) {
      reads_submitted = true;
      if (path == ImageCopyPath::SameDevice)
        backend.CopySameDevice(receiver_handle, stream.native_handle(), destination, source_handle,
                               input);
      else if (path == ImageCopyPath::Peer)
        backend.CopyPeer(receiver_handle, stream.native_handle(), receiver_context.device(),
                         destination, source_handle, source_device, input);
      else {
        const auto row_bytes = input.descriptor.row_bytes();
        auto* staging = static_cast<std::byte*>(receiver.staging) + staging_offset;
        backend.CopyDeviceToHost(source_handle, input, staging, row_bytes);
        backend.CopyHostToDevice(receiver_handle, stream.native_handle(), staging, row_bytes,
                                 destination);
        staging_offset += row_bytes * input.descriptor.height;
      }
      result = path;
    });
    return result;
  }

  /// Record receiver completion and synchronize before releasing source access.
  void Complete(const std::uintptr_t event) {
    stream.Record(event);
    SettleReceiver(stream, receiver_completed);
  }

  /// Settle possible reads, retain unsafe sources and propagate the original and any execution
  /// errors.
  template <typename ReadView>
  [[noreturn]] void Rethrow(const char* boundary, ReadView& source,
                            std::optional<ReadView>& retained) {
    if (reads_submitted && !receiver_completed) {
      const auto settled = RetainUnsettledRead(stream, source, retained);
      receiver_completed = settled.completion_reached;
      if (!receiver_completed || settled.failure) {
        LogCopyFailure(receiver_context, boundary, receiver_completed);
        ThrowExecutionFailure(settled, std::current_exception());
      }
    }
    LogCopyFailure(receiver_context, boundary, !reads_submitted || receiver_completed);
    throw;
  }
};
}  // namespace

ImageCopyPath ImageBuffer::CopyFrom(ImageStream& stream, BorrowedImageReadView source) {
  if (!source.valid())
    throw std::invalid_argument("borrowed source image is unavailable");
  if (source.lease_->state == state_)
    throw std::invalid_argument("an image buffer cannot copy from itself");
  if (stream.context_.state_ != state_->context.state_)
    throw std::invalid_argument("image stream does not belong to the receiver context");
  if (state_->context.state_->backend != source.lease_->state->context.state_->backend)
    throw std::invalid_argument("source and receiver use different image backends");
  std::unique_lock lock(state_->access);
  const auto next_revision = state_->BeginWrite();
  const ImagePlaneView source_plane = source.plane();
  state_->EnsurePlane(source_plane.descriptor.kind, source_plane.descriptor.width,
                      source_plane.descriptor.height);
  const auto& receiver = *state_->context.state_;
  ReceiverTransfer transfer{*receiver.backend,
                            stream,
                            state_->context,
                            receiver.owned.handle,
                            source.lease_->state->context.state_->owned.handle,
                            source.device()};
  try {
    const auto* binding = source.source();
    transfer.Select(binding, "typed image consumer requires the admitted local context");
    const auto path =
        transfer.Copy(*state_, source_plane, binding, nullptr, source.lease_->completion);
    transfer.Complete(state_->completion);
    state_->revision = next_revision;
    return path;
  } catch (...) {
    transfer.Rethrow("scalar", source, state_->unsettled_source);
  }
}

BorrowedImageReadView ImageBuffer::Borrow() const {
  auto lease = std::make_unique<BorrowedImageReadView::Lease>(state_);
  if (lease->state->unavailable.load(std::memory_order_acquire) || !lease->state->plane.valid() ||
      lease->state->revision == 0U)
    return {};
  return BorrowedImageReadView{std::move(lease)};
}

std::uint32_t ImageBuffer::capacity_width() const noexcept {
  std::shared_lock lock(state_->access);
  return state_->capacity_width;
}

std::uint32_t ImageBuffer::capacity_height() const noexcept {
  std::shared_lock lock(state_->access);
  return state_->capacity_height;
}

std::size_t ImageBuffer::staging_capacity_bytes() const noexcept {
  std::shared_lock lock(state_->access);
  return state_->staging_bytes;
}

std::uint64_t ImageBuffer::revision() const noexcept {
  std::shared_lock lock(state_->access);
  return state_->revision;
}

void ImageProductRetirement::Acquire() noexcept {
  std::scoped_lock lock(mutex_);
  ++live_;
}

ImageStreamSettlement ImageProductRetirement::Retire() noexcept {
  std::scoped_lock lock(mutex_);
  retired_ = true;
  return {.completion_reached = live_ == 0U && !unsafe_, .failure = failure_};
}

std::exception_ptr ImageProductRetirement::failure() const noexcept {
  std::scoped_lock lock(mutex_);
  return failure_;
}

bool ImageProductRetirement::unsafe() const noexcept {
  std::scoped_lock lock(mutex_);
  return unsafe_;
}

void ImageProductRetirement::SetRetirementSink(
    std::shared_ptr<const std::function<void()>> sink) noexcept {
  {
    std::scoped_lock lock(mutex_);
    sink_ = std::move(sink);
  }
  Notify();
}

void ImageProductRetirement::Released(ImageStreamSettlement settled) noexcept {
  {
    std::scoped_lock lock(mutex_);
    --live_;
    failure_ = combine_image_failures(failure_, std::move(settled.failure));
    unsafe_ = unsafe_ || !settled.completion_reached;
  }
  Notify();
}

void ImageProductRetirement::Notify() const noexcept {
  std::shared_ptr<const std::function<void()>> sink;
  {
    std::scoped_lock lock(mutex_);
    if (retired_ && (live_ == 0U || unsafe_))
      sink = sink_;
  }
  if (sink) {
    try {
      (*sink)();
    } catch (...) {
    }
  }
}

/// Coordinates publication, workspace access, reversible edits and retirement across all product
/// planes.
struct ImageProductBuffer::State final {
  // One reusable execution owner per editing product slot. It retains its
  // context until shutdown AND the last independent physical read.
  /// Keeps the edit worker and its undo history alive through the final display read.
  struct EditCompletion {
    /// Identifies the next action permitted on the shared DMA pixels.
    enum class Phase {
      /// The worker can accept a new edit.
      Idle,
      /// Finish saving the original pixels and apply the overlay.
      Draw,
      /// Leave the draw result available until the last display reader releases it.
      Display,
      /// Reinstate the original pixels before returning the DMA slot.
      Restore,
      /// Stop processing edits permanently.
      Closed
    };
    /// CUDA context to bind on the worker for drawing and restoration.
    DeviceContext context;
    /// Tracks outstanding restoration even if the product has already been released.
    std::shared_ptr<ImageProductRetirement> retirement;
    /// Optional owner notification for edit progress.
    std::shared_ptr<const std::function<void()>> wake;
    /// Keeps the mutable DMA slot borrowed through undo.
    std::shared_ptr<DmaImageRead> reader;
    /// Pins the submitting product while the draw is in flight.
    std::shared_ptr<State> owner;
    /// Stores original pixels and reversible patches for one DMA slot.
    ImagePixelHistory history;
    /// Overlay plane supplied by the product for this draw.
    ImagePlaneView semantic;
    /// Combines the semantic plane with the clean pixels in place.
    decltype(ImageSourceBinding::compose) compose{};
    /// Allows a superseded edit to stop before publication.
    std::stop_source cancel;
    /// Synchronizes worker actions with the product and its display readers.
    std::atomic<Phase> phase{Phase::Idle};
    /// Requests shutdown at the next idle transition.
    std::atomic_bool closing{};
    /// Reserves retention for CUDA resources whose completion cannot be established.
    ReservedCudaRetirement terminal;
    /// Carries draw or restoration errors back to the product.
    std::exception_ptr failure;
    /// Indicates that drawing changed the shared pixels and undo is due.
    bool committed{};

    /// Prepares a slot-sized history on the selected device and shares product retirement
    /// accounting.
    explicit EditCompletion(DeviceContext selected,
                            std::shared_ptr<ImageProductRetirement> products)
        : context(std::move(selected)),
          retirement(std::move(products)),
          history(context, kDmaSlotBytes) {}

    /// Publishes the next phase and wakes threads awaiting its predecessor.
    void Signal(Phase next) noexcept {
      phase.store(next, std::memory_order_release);
      phase.notify_all();
    }

    /// Notifies the owner of progress and contains any callback exception.
    void Wake() noexcept {
      try {
        if (wake)
          (*wake)();
      } catch (...) {
      }
    }

    /// Closes an idle worker immediately or lets pending restoration finish first.
    void Close() noexcept {
      closing.store(true);
      auto idle = Phase::Idle;
      if (phase.compare_exchange_strong(idle, Phase::Closed))
        phase.notify_all();
    }

    /// Draws on demand, waits for readers and restores pixels, retaining unsafe resources on
    /// failure.
    void Run() noexcept {
      for (;;) {
        const auto current = phase.load(std::memory_order_acquire);
        if (current == Phase::Closed)
          return;
        if (current == Phase::Idle || current == Phase::Display) {
          phase.wait(current, std::memory_order_acquire);
          continue;
        }
        if (current == Phase::Draw) {
          try {
            context.Bind();
            committed = history.Finish(
                *reader,
                [this](ImagePlaneView target, std::uintptr_t stream) {
                  compose(target, semantic, target, stream);
                },
                cancel.get_token());
          } catch (...) {
            failure = std::current_exception();
            if (history.status() == ImagePixelHistory::Snapshot::Pending) {
              reader->lease.Quarantine();
              // Retain the pending source together with the stream if context binding failed.
              std::move(terminal.lease)
                  .Install(TerminalCudaCustody::Share(std::shared_ptr{owner}), cudaErrorUnknown);
            }
          }
          Signal(Phase::Display);
          Wake();
          owner.reset();
          continue;
        }
        ImageStreamSettlement result{.completion_reached = true};
        try {
          if (committed) {
            context.Bind();
            auto& pool = *reader->owner;
            for (;;) {
              const auto observed = pool.progress();
              if (history.Undo(*reader))
                break;
              if (!pool.available() || !pool.WaitProgress(observed))
                throw std::runtime_error("image restoration lost physical source custody");
            }
          }
        } catch (...) {
          result = {.completion_reached = false, .failure = std::current_exception()};
          reader->lease.Quarantine();
        }
        if (failure && history.status() == ImagePixelHistory::Snapshot::Pending) {
          result = {.completion_reached = false, .failure = failure};
        } else
          reader.reset();
        if (retirement)
          retirement->Released(result);
        if (!result.completion_reached) {
          failure = result.failure;
          Signal(Phase::Closed);
          Wake();
          return;
        }
        Wake();
        Signal(Phase::Idle);
        if (closing.load())
          Close();
      }
    }
  };

  /// Ties restoration to the lifetime of the last shared display view.
  struct DisplayEdit {
    /// Keeps the worker available to undo this edit.
    std::shared_ptr<EditCompletion> completion;
    /// Arms restoration once the worker has received the draw.
    bool started{};

    /// Retains the edit worker without scheduling restoration yet.
    explicit DisplayEdit(std::shared_ptr<EditCompletion> value) : completion(std::move(value)) {}

    /// Signals restoration when the final armed view disappears.
    ~DisplayEdit() noexcept {
      if (started)
        completion->Signal(EditCompletion::Phase::Restore);
    }
  };

  /// Allocates the layout's planes and shared completion event before registering the product.
  State(DeviceContext selected, const ImageProductLayout selected_layout,
        std::shared_ptr<ImageProductRetirement> retirement)
      : context_(std::move(selected)),
        layout_(selected_layout),
        plane_count_(selected_layout == ImageProductLayout::CleanAndSemantic ? 2U : 1U),
        retirement_(std::move(retirement)) {
    planes_[0U] = std::make_unique<ImageBuffer>(context_);
    if (plane_count_ == 2U)
      planes_[1U] = std::make_unique<ImageBuffer>(context_);
    completion_ = context_.state_->backend->CreateEvent(context_.state_->owned.handle);
    if (completion_ == 0U)
      throw std::runtime_error("image product completion event creation returned no event");
    if (retirement_)
      retirement_->Acquire();
  }

  /// Settles distinct workspaces and releases planes before reporting retirement and any failures.
  ~State() {
    ImageStreamSettlement settled{.completion_reached = true};
    std::array workspaces{std::move(workspace_), std::move(raw_workspace_),
                          std::move(workspace_reserved_)};
    std::array<ImageWorkspace::Retirement, 3U> observations;
    const auto owner = planes_[0U]->state_->allocation_owner;
    for (std::size_t index = 0U; index < workspaces.size(); ++index) {
      auto& workspace = workspaces[index];
      if (!workspace)
        continue;
      for (std::size_t next = index + 1U; next < workspaces.size(); ++next)
        if (workspaces[next] == workspace)
          workspaces[next].reset();
      observations[index] = workspace->ObserveRetirement();
      const auto result = workspace->Settle();
      settled.Join(result);
      workspace->Detach(owner);
    }
    for (auto& workspace : workspaces)
      if (workspace && display_.read)
        workspace->RetireSample({owner, generation_});
    if (edit_)
      edit_->Close();
    pending_edit_.reset();
    display_ = {};
    for (auto& plane : planes_)
      plane.reset();
    context_.state_->backend->DestroyEvent(context_.state_->owned.handle, completion_);
    for (auto& workspace : workspaces)
      workspace.reset();
    for (const auto& observation : observations) {
      const auto result = observation.TakeResult();
      if (!result.complete || !result.claimed)
        continue;
      settled.Join(result.settlement);
    }
    if (retirement_)
      retirement_->Released(settled);
  }

  /// Changes a workspace role and detaches its predecessor when no other role needs it.
  void ReplaceWorkspace(std::shared_ptr<ImageWorkspace>& slot,
                        std::shared_ptr<ImageWorkspace> replacement = {}) {
    auto prior = std::exchange(slot, std::move(replacement));
    if (prior && prior != workspace_ && prior != raw_workspace_ && prior != workspace_reserved_)
      prior->Detach(planes_[0U]->state_->allocation_owner);
  }

  /// Copies aliased display pixels into product storage and retains backing if completion remains
  /// uncertain.
  void DetachDisplay(ImageStream& stream, const std::shared_ptr<ImageWorkspace>& workspace) {
    const auto locks = LockPlanes();
    auto& raw = *planes_[0U]->state_;
    if (raw.external_storage == workspace) {
      const auto prior = raw.plane;
      auto next = raw.reusable_plane;
      const bool reused = next.valid() && next.allocation.width >= raw.capacity_width &&
                          next.allocation.height >= raw.capacity_height;
      if (!reused)
        next = context_.state_->backend->AllocatePlane(context_.state_->owned.handle,
                                                       prior.descriptor.kind, raw.capacity_width,
                                                       raw.capacity_height);
      if (!next.valid())
        throw std::runtime_error("detached raw product allocation is invalid");
      next.descriptor.width = prior.descriptor.width;
      next.descriptor.height = prior.descriptor.height;
      if (!reused)
        next.allocation = {next_image_allocation_identity(), raw.capacity_width,
                           raw.capacity_height, raw.allocation_owner};
      try {
        context_.state_->backend->CopySameDevice(context_.state_->owned.handle,
                                                 stream.native_handle(), next,
                                                 context_.state_->owned.handle, prior);
        stream.Synchronize();
      } catch (...) {
        const auto failure = std::current_exception();
        const auto settled = stream.Settle();
        if (!settled.completion_reached) {
          raw.unsettled_external_storage = std::move(raw.external_storage);
          raw.plane = next;
          if (reused)
            raw.reusable_plane = {};
          raw.external_bytes = 0U;
          raw.unavailable.store(true, std::memory_order_release);
        } else if (!reused) {
          context_.state_->backend->FreePlane(context_.state_->owned.handle, next.data);
        }
        stream.RethrowAfterSettlement(failure);
      }
      raw.plane = next;
      if (!reused && raw.reusable_plane.data != 0U)
        context_.state_->backend->FreePlane(context_.state_->owned.handle, raw.reusable_plane.data);
      raw.reusable_plane = {};
      raw.capacity_width = next.allocation.width;
      raw.capacity_height = next.allocation.height;
      raw.external_storage.reset();
      raw.external_bytes = 0U;
    }
    workspace->Detach(raw.allocation_owner);
    if (raw_workspace_ == workspace)
      raw_workspace_.reset();
    if (workspace_ == workspace) {
      workspace_.reset();
      finalize_ = {};
    }
  }

  /// Drains receivers, reserves writes and invalidates publication before returning the next
  /// generation.
  [[nodiscard]] std::uint64_t BeginWrite(ImageStream& stream) {
    AwaitReceiverReads();
    if (!workspace_reserved_ && raw_workspace_ && !raw_workspace_->WriteAvailable()) {
      const auto workspace = raw_workspace_;
      DetachDisplay(stream, workspace);
    }
    if (!workspace_reserved_ && workspace_ && !workspace_->WriteAvailable()) {
      const auto workspace = workspace_;
      DetachDisplay(stream, workspace);
    }
    if (unsettled_source_)
      throw std::runtime_error("image product retains an unsettled source");
    if (generation_sequence_ == std::numeric_limits<std::uint64_t>::max())
      throw std::overflow_error("image product generation exhausted");
    if (!ReservePhysicalWork())
      throw std::runtime_error("image product workspace is acquired");
    // Raw producer callbacks receive the allocation and pitch. Their writes
    // need not preserve any previously copied texel outside the logical image.
    if (raw_workspace_)
      raw_workspace_->InvalidatePadding();
    if (workspace_) {
      workspace_->InvalidateWrite();
      if (workspace_reserved_ != workspace_)
        workspace_reserved_->InvalidateWrite();
    }
    generation_ = 0U;
    edit_refusal_ = {};
    // Detached workspaces and their physical aliases share DisplayEdit.
    // The last return restores the exact source, even after slot reuse.
    private_read_.reset();
    discard_requested_.store(false);
    display_ = {};
    retire_edit_.store(false, std::memory_order_release);
    return generation_sequence_ + 1U;
  }

  /// Blocks until every asynchronous receiver releases its read.
  void AwaitReceiverReads() const noexcept {
    auto readers = receiver_reads_.load(std::memory_order_acquire);
    while (readers != 0U) {
      receiver_reads_.wait(readers, std::memory_order_acquire);
      readers = receiver_reads_.load(std::memory_order_acquire);
    }
  }

  /// Reserves distinct raw and display workspaces together, undoing a partial reservation on
  /// refusal.
  bool ReservePhysicalWork() {
    if (workspace_reserved_)
      return true;
    if (raw_workspace_ && planes_[0U]->state_->external_storage != raw_workspace_)
      ReplaceWorkspace(raw_workspace_);
    const auto first = raw_workspace_ ? raw_workspace_ : workspace_;
    if (!first)
      return true;
    if (!first->ReserveWrite())
      return false;
    if (workspace_ && workspace_ != first && !workspace_->ReserveWrite()) {
      first->CancelWrite();
      return false;
    }
    workspace_reserved_ = first;
    return true;
  }

  /// Excludes readers from each active plane and rejects quarantined storage.
  [[nodiscard]] std::array<std::unique_lock<std::shared_mutex>, 2U> LockPlanes() {
    std::array<std::unique_lock<std::shared_mutex>, 2U> locks;
    for (std::size_t index = 0U; index != plane_count_; ++index) {
      locks[index] = std::unique_lock{planes_[index]->state_->access};
      if (planes_[index]->state_->unavailable.load(std::memory_order_acquire))
        throw std::runtime_error("image product storage is quarantined");
    }
    return locks;
  }

  /// Device and backend shared by the product planes.
  DeviceContext context_;
  /// Workspace selected for display finalization.
  std::shared_ptr<ImageWorkspace> workspace_;
  /// Tracks the first physical write reservation for release or rollback.
  std::shared_ptr<ImageWorkspace> workspace_reserved_;
  /// Workspace supplying the clean plane's backing storage.
  std::shared_ptr<ImageWorkspace> raw_workspace_;
  /// Draw callback used to prepare display pixels.
  ImageWorkspaceFinalize finalize_;
  /// Records changed regions relative to prior workspace contents.
  ImageWorkspaceDamage damage_;
  /// Signals that the submitted draw still needs completion processing.
  std::atomic_bool edit_pending_{};
  /// Keeps the product's private DMA borrow alive until handoff.
  std::shared_ptr<DmaImageRead> private_read_;
  /// Retains the source selected for display sampling.
  ImageSourceBinding display_;
  /// Shares the reusable draw and restoration worker.
  std::shared_ptr<EditCompletion> edit_;
  /// Holds the restoration guard until the draw result can be consumed.
  std::shared_ptr<DisplayEdit> pending_edit_;
  /// Suppresses display publication while a draw is being cancelled.
  bool cancelling_edit_{};
  /// Requires an unpublished candidate to report refusal before selection.
  bool candidate_edit_{};
  /// Preserves recoverable edit failure for the caller deciding whether to publish.
  std::exception_ptr edit_refusal_;
  /// Defers source release when the transaction is busy.
  std::atomic_bool discard_requested_{};
  /// Remembers a retirement request until the transaction can be acquired.
  std::atomic_bool retire_edit_{};
  /// Determines whether clean pixels have a companion semantic plane.
  ImageProductLayout layout_;
  /// Owns the clean buffer followed by the optional overlay buffer.
  std::array<std::unique_ptr<ImageBuffer>, 2U> planes_{};
  /// Number of live buffers in the plane array.
  std::size_t plane_count_;
  /// Counts this product and any outstanding asynchronous restoration.
  std::shared_ptr<ImageProductRetirement> retirement_;
  /// Backend event marking completion of the entire publication.
  std::uintptr_t completion_ = 0U;
  /// Serializes whole-product writes against coherent multi-plane reads.
  mutable std::shared_mutex transaction_;
  /// Counts receiver transfers still accessing the published storage.
  std::atomic<std::uint32_t> receiver_reads_{0U};
  /// Visible revision, zero while publication is invalid.
  std::uint64_t generation_ = 0U;
  /// Last issued generation retained across publication invalidation.
  std::uint64_t generation_sequence_ = 0U;
  /// Pins borrowed inputs when a receiver transfer cannot prove completion.
  std::optional<BorrowedImageProductReadView> unsettled_source_;
  /// Optional notification when a released reader makes reuse possible.
  std::shared_ptr<const std::function<void()>> availability_sink_;
};

/// Shares one coherent generation and transaction lock across borrowed plane views.
struct BorrowedImageProductReadView::Lease final {
  /// Locks the product for reading and snapshots its visible generation.
  explicit Lease(std::shared_ptr<ImageProductBuffer::State> owner)
      : product(std::move(owner)), lock(product->transaction_), generation(product->generation_) {}

  /// Adopts an acquired transaction lock and captures the matching generation.
  Lease(std::shared_ptr<ImageProductBuffer::State> owner,
        std::shared_lock<std::shared_mutex> acquired)
      : product(std::move(owner)), lock(std::move(acquired)), generation(product->generation_) {}

  /// Unlocks ordinary reads before notifying availability and contains notification errors.
  ~Lease() {
    if (completion_access || !lock.owns_lock())
      return;
    const auto availability = product->availability_sink_;
    if (lock.owns_lock())
      lock.unlock();
    product.reset();
    if (availability) {
      try {
        (*availability)();
      } catch (...) {
      }
    }
  }

  // CLEANUP-IGNORE: Product leases lock a transaction; plane leases lock individual buffer storage and retain
  // completion facts.
  /// Pins all storage belonging to the captured product.
  std::shared_ptr<ImageProductBuffer::State> product;
  /// Prevents writers from replacing any plane during the borrow.
  std::shared_lock<std::shared_mutex> lock;
  /// Identifies the publication captured when the read began.
  std::uint64_t generation = 0U;
  /// Suppresses ordinary availability handling for completion-owned access.
  bool completion_access = false;
};

void ImageStream::Await(const BorrowedImageProductReadView& source) {
  if (!source.valid())
    throw std::invalid_argument("cannot await an invalid image product");
  const auto& product = *source.lease_->product;
  if (context_.state_->backend != product.context_.state_->backend)
    throw std::invalid_argument("source and receiver use different image backends");
  context_.state_->backend->WaitEvent(context_.state_->owned.handle, stream_, product.completion_);
}

// CLEANUP-IGNORE: Product read special members retain a shared transaction lease; scalar reads own one plane lease.
BorrowedImageProductReadView::BorrowedImageProductReadView() noexcept = default;
BorrowedImageProductReadView::~BorrowedImageProductReadView() = default;

BorrowedImageProductReadView::BorrowedImageProductReadView(std::shared_ptr<Lease> lease) noexcept
    : lease_(std::move(lease)) {
}

BorrowedImageProductReadView::BorrowedImageProductReadView(
    BorrowedImageProductReadView&&) noexcept = default;
BorrowedImageProductReadView& BorrowedImageProductReadView::operator=(
    BorrowedImageProductReadView&&) noexcept = default;

bool BorrowedImageProductReadView::valid() const noexcept {
  if (!lease_ || lease_->completion_access || lease_->generation == 0U || count_ == 0U)
    return false;
  for (std::size_t index = 0U; index != count_; ++index)
    if (!planes_[index].valid())
      return false;
  return true;
}

std::size_t BorrowedImageProductReadView::plane_count() const noexcept {
  return count_;
}

const BorrowedImageReadView& BorrowedImageProductReadView::plane(const std::size_t index) const {
  if (index >= count_)
    throw std::out_of_range("image product plane index is invalid");
  return planes_[index];
}

BorrowedImageReadView BorrowedImageProductReadView::TakePlane(const std::size_t index) && {
  if (index >= count_)
    throw std::out_of_range("image product plane index is invalid");
  return std::move(planes_[index]);
}

void BorrowedImageProductReadView::Quarantine() noexcept {
  for (std::size_t index = 0U; index != count_; ++index)
    planes_[index].Quarantine();
}

ImageProductReadCompletion::ImageProductReadCompletion(BorrowedImageProductReadView&& source)
    : source_(std::move(source)) {
  if (!source_.valid())
    throw std::invalid_argument("receiver completion requires an intact product borrow");
  auto& lease = *source_.lease_;
  available_ = lease.product->availability_sink_;
  lease.product->receiver_reads_.fetch_add(1U, std::memory_order_acq_rel);
  lease.completion_access = true;
  pending_.store(true, std::memory_order_release);
  // These shared_mutex locks belong to this thread. The callback releases
  // only the counted access established before unlocking them.
  for (std::size_t index = 0U; index != source_.count_; ++index)
    source_.planes_[index].lease_->lock.unlock();
  lease.lock.unlock();
}

ImageProductReadCompletion::~ImageProductReadCompletion() {
  if (pending())
    std::terminate();
}

bool ImageProductReadCompletion::pending() const noexcept {
  return pending_.load(std::memory_order_acquire);
}

void ImageProductReadCompletion::Complete() noexcept {
  if (!pending_.exchange(false, std::memory_order_acq_rel))
    return;
  ReleaseAccess();
}

void ImageProductReadCompletion::ReleaseAccess() noexcept {
  auto& lease = *source_.lease_;
  lease.product->receiver_reads_.fetch_sub(1U, std::memory_order_release);
  lease.product->receiver_reads_.notify_all();
  // Registered availability sinks are wake-only notifications. Keep their
  // retained function and every physical GPU owner alive on the caller.
  if (available_) {
    try {
      (*available_)();
    } catch (...) {
    }
  }
}

void ImageProductReadCompletion::Quarantine() noexcept {
  if (!pending_.exchange(false, std::memory_order_acq_rel))
    return;
  source_.Quarantine();
  ReleaseAccess();
}

ImageProductBuffer::ImageProductBuffer(DeviceContext context, const ImageProductLayout layout,
                                       std::shared_ptr<ImageProductRetirement> retirement)
    : state_(std::make_shared<State>(std::move(context), layout, std::move(retirement))) {
}

ImageProductBuffer::~ImageProductBuffer() {
  if (deferred_release_)
    return;
  std::unique_lock transaction(state_->transaction_);
  state_->AwaitReceiverReads();
}

std::array<ImageAllocation, 2U> ImageProductBuffer::Allocations() const {
  std::shared_lock transaction(state_->transaction_);
  std::array<ImageAllocation, 2U> result{};
  for (std::size_t index = 0U; index != state_->plane_count_; ++index) {
    std::shared_lock access(state_->planes_[index]->state_->access);
    result[index] = state_->planes_[index]->state_->plane.allocation;
  }
  return result;
}

void ImageProductBuffer::Publish(ImageStream& stream, const std::uint32_t width,
                                 const std::uint32_t height, ProductSubmit submit) {
  std::uint64_t next_generation = 0U;
  {
    std::shared_lock transaction(state_->transaction_);
    if (state_->generation_sequence_ == std::numeric_limits<std::uint64_t>::max())
      throw std::overflow_error("image product generation exhausted");
    next_generation = state_->generation_sequence_ + 1U;
  }
  PublishAs(stream, width, height, next_generation, false, std::move(submit));
}

void ImageProductBuffer::MarkTransparent(std::uint64_t generation) {
  std::unique_lock transaction(state_->transaction_);
  if (!generation || state_->generation_ != generation)
    throw std::logic_error("transparency proof requires the selected submission");
  auto& plane = *state_->planes_[0U]->state_;
  std::unique_lock access(plane.access);
  plane.source.transparent = true;
}

void ImageProductBuffer::PublishAs(ImageStream& stream, const std::uint32_t width,
                                   const std::uint32_t height, const std::uint64_t revision,
                                   const bool initialize, ProductSubmit submit,
                                   ImageSourceBinding source) {
  if (width == 0U || height == 0U || !submit)
    throw std::invalid_argument("image product submit is empty");
  if (revision == 0U)
    throw std::invalid_argument("image product revision is invalid");
  if (stream.context_.state_ != state_->context_.state_)
    throw std::invalid_argument("image stream does not belong to the product context");
  std::unique_lock transaction(state_->transaction_);
  static_cast<void>(state_->BeginWrite(stream));
  const auto plane_locks = state_->LockPlanes();
  if (source.typed() && (initialize || state_->plane_count_ != 2U || !source.valid() ||
                         !source.pool()->current_context() || source.view.shape.width != width ||
                         source.view.shape.height != height))
    throw std::invalid_argument("typed clean plane does not match the retained product");
  if (state_->workspace_ && state_->workspace_->admitted() && state_->plane_count_ == 1U &&
      state_->workspace_->layout().device == state_->context_.device() &&
      width <= state_->workspace_->layout().width &&
      height <= state_->workspace_->layout().height) {
    auto& raw = *state_->planes_[0U]->state_;
    if (raw.external_storage != state_->workspace_) {
      auto destination = state_->workspace_->ProducerPlane(state_->context_, width, height);
      // A late alias cutover preserves the old authoritative plane before
      // releasing it. Already borrowed raw pointers cannot reach this lock.
      if (raw.plane.valid() && !initialize && raw.plane.descriptor.width == width &&
          raw.plane.descriptor.height == height) {
        if (raw.source.typed())
          raw.source.convert(raw.plane, destination, stream.native_handle());
        else
          state_->context_.state_->backend->CopySameDevice(
              state_->context_.state_->owned.handle, stream.native_handle(), destination,
              state_->context_.state_->owned.handle, raw.plane);
        stream.Synchronize();
      }
      if (raw.plane.data != 0U && !raw.external_storage && !raw.borrowed) {
        if (raw.reusable_plane.data != 0U)
          state_->context_.state_->backend->FreePlane(state_->context_.state_->owned.handle,
                                                      raw.reusable_plane.data);
        raw.reusable_plane = raw.plane;
      }
      raw.source = {};
      raw.borrowed = false;
      raw.external_storage = state_->workspace_;
      state_->ReplaceWorkspace(state_->raw_workspace_, state_->workspace_);
      raw.external_bytes = state_->workspace_->allocation_bytes();
      destination.allocation.owner = raw.allocation_owner;
      raw.plane = destination;
      raw.capacity_width = state_->workspace_->layout().width;
      raw.capacity_height = state_->workspace_->layout().height;
    }
  }
  auto& raw_plane = *state_->planes_[0U]->state_;
  if (source.typed()) {
    // Each product owns a physical read independent of every DeviceFrameLease
    // alias. Only the primary reader created here is eligible for promotion.
    if (source.read) {
      auto* pool = source.read->owner;
      auto lease = pool->Acquire(source.read->lease.grant().ticket);
      if (!lease)
        throw std::runtime_error("retained source ticket expired");
      state_->private_read_ =
          DmaImageRead::Retain<DmaImageRead>(pool, std::move(lease), source.read->address);
      source.read = state_->private_read_;
    }
    if (source.probe.record)
      source.probe.revision = revision;
    const auto clean = source.clean();
    raw_plane.Bind(clean, std::move(source));
  } else {
    raw_plane.EnsurePlane(ImagePlaneKind::Clean, width, height);
    raw_plane.source = std::move(source);
  }
  ImagePlaneView semantic;
  if (state_->plane_count_ == 2U) {
    if (raw_plane.source.layer) {
      state_->planes_[1U]->state_->Bind(raw_plane.source.semantic, {},
                                        std::move(raw_plane.source.layer));
      raw_plane.source.semantic = {};
    } else
      state_->planes_[1U]->state_->EnsurePlane(ImagePlaneKind::Semantic, width, height);
    semantic = state_->planes_[1U]->state_->plane;
  }
  if (initialize) {
    for (std::size_t index = 0U; index != state_->plane_count_; ++index)
      state_->context_.state_->backend->ClearPlane(state_->context_.state_->owned.handle,
                                                   stream.native_handle(),
                                                   state_->planes_[index]->state_->plane);
  }
  submit(state_->planes_[0U]->state_->plane, semantic, stream.native_handle());
  state_->context_.state_->backend->RecordEvent(state_->context_.state_->owned.handle,
                                                stream.native_handle(), state_->completion_);
  state_->generation_sequence_ = std::max(state_->generation_sequence_, revision);
  state_->generation_ = revision;
}

std::array<ImageCopyPath, 2U> ImageProductBuffer::CopyFrom(ImageStream& stream,
                                                           BorrowedImageProductReadView source,
                                                           MissingPlaneSubmit initialize_missing,
                                                           const bool preserve_clean) {
  return CopyFromAs(stream, std::move(source), std::move(initialize_missing), 0U, preserve_clean);
}

std::array<ImageCopyPath, 2U> ImageProductBuffer::CopyFromAs(
    ImageStream& stream, BorrowedImageProductReadView source, MissingPlaneSubmit initialize_missing,
    const std::uint64_t revision, const bool preserve_clean,
    const ImagePlanePreservation preservation, const ImageWorkspaceCoverage* display_coverage) {
  if (!source.valid() || (source.plane_count() < state_->plane_count_ && !initialize_missing))
    throw std::invalid_argument("source image product lacks a receiver plane");
  if (source.lease_->product == state_)
    throw std::invalid_argument("an image product cannot copy from itself");
  if (stream.context_.state_ != state_->context_.state_)
    throw std::invalid_argument("image stream does not belong to the product context");
  if (state_->context_.state_->backend != source.lease_->product->context_.state_->backend)
    throw std::invalid_argument("source and receiver use different image backends");
  std::unique_lock transaction(state_->transaction_);
  if (preserve_clean) {
    const auto& retained = state_->planes_[0U]->state_->plane.descriptor;
    const auto& incoming = source.planes_[0U].plane().descriptor;
    if (state_->generation_ == 0U || retained.width != incoming.width ||
        retained.height != incoming.height)
      throw std::invalid_argument("preserved clean input requires completed matching geometry");
  }
  std::uint64_t next_generation = revision;
  if (revision == 0U)
    next_generation = state_->BeginWrite(stream);
  else
    static_cast<void>(state_->BeginWrite(stream));
  std::array<ImageCopyPath, 2U> paths{};
  const auto plane_locks = state_->LockPlanes();
  const auto& source_product = *source.lease_->product;
  const auto& context = *state_->context_.state_;
  ReceiverTransfer transfer{*context.backend,
                            stream,
                            state_->context_,
                            context.owned.handle,
                            source_product.context_.state_->owned.handle,
                            source_product.context_.device()};
  transfer.Select(source.planes_[0].source(), "typed cross-device image publication unavailable");
  transfer.Await(source_product.completion_);
  // Initialize receiver-only storage before enqueueing any borrowed-source
  // reads, so an initializer exception cannot release a source still in use.
  for (std::size_t index = source.plane_count(); index < state_->plane_count_; ++index) {
    auto& receiver = *state_->planes_[index]->state_;
    const auto& extent = source.planes_[0U].plane().descriptor;
    receiver.EnsurePlane(ImagePlaneKind::Semantic, extent.width, extent.height);
    stream.ClearPlane(receiver.plane);
    initialize_missing(receiver.plane, stream.native_handle());
  }
  try {
    const auto copied_planes = preservation == ImagePlanePreservation::Clean
                                   ? 1U
                                   : std::min(state_->plane_count_, source.plane_count());
    for (std::size_t index = preserve_clean ? 1U : 0U; index < copied_planes; ++index) {
      auto& receiver = *state_->planes_[index]->state_;
      const ImagePlaneView source_plane = source.planes_[index].plane();
      // Clean-only inputs consume the original pitch and exact frame lease.
      // Semantic storage is independent even when the receiver has two planes.
      const auto* binding = source.planes_[index].source();
      if (binding && index == 0 && !revision && !display_coverage) {
        if (!binding->valid() || !binding->pool()->current_context())
          throw std::runtime_error("typed clean input cannot access the selected context");
        auto retained = *binding;
        retained.release_observer.reset();
        retained.qualification.reset();
        retained.probe = {};
        receiver.Bind(source_plane, std::move(retained));
        paths[index] = ImageCopyPath::Retained;
        continue;
      }
      receiver.EnsurePlane(source_plane.descriptor.kind, source_plane.descriptor.width,
                           source_plane.descriptor.height);
      paths[index] = transfer.Copy(receiver, source_plane, binding, display_coverage);
    }
    transfer.Complete(state_->completion_);
    state_->generation_sequence_ = std::max(state_->generation_sequence_, next_generation);
    state_->generation_ = next_generation;
    return paths;
  } catch (...) {
    transfer.Rethrow("product", source, state_->unsettled_source_);
  }
}

BorrowedImageProductReadView ImageProductBuffer::CopyDisplayFrom(
    ImageStream& stream, BorrowedImageProductReadView source,
    const ImageWorkspaceCoverage coverage) {
  static_cast<void>(
      CopyFromAs(stream, std::move(source), {}, 0U, false, ImagePlanePreservation::All, &coverage));
  return Borrow();
}

BorrowedImageProductReadView ImageProductBuffer::Borrow() const {
  BorrowedImageProductReadView result{
    std::make_shared<BorrowedImageProductReadView::Lease>(state_)};
  if (state_->pending_edit_)
    return {};
  result.count_ = state_->plane_count_;
  for (std::size_t index = 0U; index != state_->plane_count_; ++index)
    result.planes_[index] = BorrowedImageReadView{std::make_unique<BorrowedImageReadView::Lease>(
        state_->planes_[index]->state_, state_->completion_, result.lease_,
        result.lease_->generation, &result.lease_->lock, state_->availability_sink_)};
  if (!result.valid())
    return {};
  return result;
}

void ImageProductBuffer::AdoptExternalPlane(std::shared_ptr<void> custody, std::size_t bytes,
                                            ImagePlaneView plane) {
  std::unique_lock transaction(state_->transaction_);
  state_->AwaitReceiverReads();
  const auto locks = state_->LockPlanes();
  auto& raw = *state_->planes_[0U]->state_;
  if (state_->plane_count_ != 1U || raw.plane.valid() || !custody || !plane.valid())
    throw std::invalid_argument("external plane adoption requires empty clean storage");
  plane.allocation.owner = raw.allocation_owner;
  raw.external_storage = std::move(custody);
  raw.external_bytes = bytes;
  raw.plane = plane;
  raw.capacity_width = plane.allocation.width;
  raw.capacity_height = plane.allocation.height;
}

bool ImageProductBuffer::DetachWorkspace(ImageStream& stream,
                                         const std::shared_ptr<ImageWorkspace>& workspace) {
  std::unique_lock transaction(state_->transaction_, std::try_to_lock);
  if (!transaction.owns_lock())
    return false;
  if (state_->workspace_ != workspace && state_->raw_workspace_ != workspace)
    return true;
  if (state_->pending_edit_) {
    state_->cancelling_edit_ = true;
    state_->edit_->cancel.request_stop();
    return false;
  }
  if (state_->receiver_reads_.load(std::memory_order_acquire) != 0U || state_->workspace_reserved_)
    return false;
  if (workspace->FinalizationPending())
    return false;
  state_->DetachDisplay(stream, workspace);
  return true;
}

bool ImageProductBuffer::ConfigureWorkspace(std::shared_ptr<ImageWorkspace> workspace,
                                            ImageWorkspaceFinalize finalize) {
  if (!workspace || !workspace->admitted() || !finalize)
    throw std::invalid_argument("workspace configuration is incomplete");
  std::unique_lock transaction(state_->transaction_, std::try_to_lock);
  if (!transaction.owns_lock() || state_->receiver_reads_.load(std::memory_order_acquire) != 0U)
    return false;
  if (state_->pending_edit_ || (state_->workspace_ && state_->workspace_->FinalizationPending()))
    return false;
  const bool reserved_replacement = workspace != state_->workspace_ && state_->workspace_reserved_;
  if (reserved_replacement) {
    if (!workspace->ReserveWrite())
      return false;
  }
  try {
    workspace->Attach(state_->planes_[0U]->state_->allocation_owner, state_->retirement_);
  } catch (...) {
    if (reserved_replacement)
      workspace->CancelWrite();
    throw;
  }
  if (reserved_replacement && state_->workspace_ != state_->workspace_reserved_ &&
      state_->workspace_)
    state_->workspace_->CancelWrite();
  // Retained raw plane custody is unchanged until the next exclusive write.
  state_->ReplaceWorkspace(state_->workspace_, std::move(workspace));
  state_->workspace_->SetAvailabilitySink(state_->availability_sink_);
  state_->finalize_ = std::move(finalize);
  // Dropping the replaced owner can reveal failed physical cleanup even
  // though the new workspace and source execution are healthy.
  state_->workspace_->CheckOwner();
  return true;
}

std::exception_ptr ImageProductBuffer::EditRefusal() const noexcept {
  return state_->edit_refusal_;
}

void ImageProductBuffer::FinalizeWorkspace(ImageWorkspaceCoverage coverage, bool candidate) {
  CompleteWorkspace();
  {
    std::shared_lock transaction(state_->transaction_);
    if (state_->pending_edit_)
      return;
    state_->damage_.Record({state_->planes_[0U]->state_->allocation_owner, state_->generation_},
                           coverage);
    if (!state_->workspace_ ||
        state_->workspace_->Contains(
            {state_->planes_[0U]->state_->allocation_owner, state_->generation_}))
      return;
  }
  if (coverage.full_image) {
    // The transaction excludes new borrows. Binding aliases count against
    // private_read_, while independent leases are excluded by TryEdit.
    std::unique_lock transaction(state_->transaction_, std::try_to_lock);
    const TransferTrace trace;
    if (trace.enabled() && transaction.owns_lock()) {
      const auto locks = state_->LockPlanes();
      LogEditAdmission(trace, state_->planes_[0]->state_->source, state_->private_read_.use_count(),
                       state_->receiver_reads_.load(std::memory_order_relaxed), "candidate", false);
    }
    if (transaction.owns_lock() && !state_->edit_refusal_ && state_->workspace_ &&
        state_->workspace_->admitted() && state_->workspace_->layout().direct_sampling &&
        state_->private_read_ && state_->private_read_.use_count() == 2 &&
        !state_->receiver_reads_.load(std::memory_order_acquire)) {
      const auto locks = state_->LockPlanes();
      auto& raw = *state_->planes_[0]->state_;
      auto& binding = raw.source;
      const auto& layout = state_->workspace_->layout();
      ImageSourceBinding::SamplingRange range{};
      if (binding.read == state_->private_read_ && !binding.transparent && binding.compose &&
          binding.sampleable(&range) && binding.pool()->backing().uuid == layout.device_uuid &&
          binding.view.shape.width <= layout.width && binding.view.shape.height <= layout.height) {
        state_->context_.Bind();
        if (!state_->edit_) {
          auto worker =
              std::make_shared<State::EditCompletion>(state_->context_, state_->retirement_);
          std::thread([worker] { worker->Run(); }).detach();
          state_->edit_ = std::move(worker);
        }
        auto& work = *state_->edit_;
        if (work.phase.load() == State::EditCompletion::Phase::Idle && work.history.Reset()) {
          auto operation = DmaImageRead::Retain<State::DisplayEdit>(state_->edit_);
          work.cancel = std::stop_source{};
          work.committed = false;
          work.failure = {};
          bool started = false;
          try {
            started = work.history.Begin(*state_->private_read_, range.crop, state_->completion_,
                                         binding.observe_transfer, binding.probe);
          } catch (...) {
            if (!work.history.rolled_back())
              throw;
            state_->edit_refusal_ = std::current_exception();
            if (candidate)
              return;
          }
          if (trace.enabled())
            LogEditAdmission(trace, binding, state_->private_read_.use_count(),
                             state_->receiver_reads_.load(std::memory_order_relaxed), "history",
                             started);
          if (started) {
            state_->candidate_edit_ = candidate;
            work.reader = state_->private_read_;
            work.semantic = state_->planes_[1]->state_->plane;
            work.compose = binding.compose;
            work.wake = state_->availability_sink_;
            work.owner = state_;
            if (work.retirement)
              work.retirement->Acquire();
            operation->started = true;
            state_->pending_edit_ = std::move(operation);
            state_->edit_pending_.store(true, std::memory_order_release);
            state_->cancelling_edit_ = false;
            work.Signal(State::EditCompletion::Phase::Draw);
            return;
          }
        }
      }
    }
  }
  auto source = Borrow();
  if (!source.valid() || !state_->workspace_ ||
      state_->workspace_->Contains(
          {source.plane(0U).plane().allocation.owner, source.plane(0U).revision()}))
    return;
  const auto extent = source.plane(0U).plane().descriptor;
  if (extent.width > state_->workspace_->layout().width ||
      extent.height > state_->workspace_->layout().height)
    return;
  coverage = state_->damage_.Since(
      state_->workspace_->Content(),
      {source.plane(0U).plane().allocation.owner, source.plane(0U).revision()},
      state_->workspace_->identity());
  state_->workspace_->Finalize(std::move(source), coverage, state_->finalize_, state_->display_);
  CancelWorkspaceWrite();
}

void ImageProductBuffer::CompleteEdit(bool wait) {
  if (!state_->edit_pending_.load(std::memory_order_acquire))
    return;
  std::unique_lock transaction(state_->transaction_, std::defer_lock);
  if (wait)
    transaction.lock();
  else if (!transaction.try_lock())
    return;
  const auto operation = state_->pending_edit_;
  if (!operation)
    return;
  auto& work = *operation->completion;
  /// Names worker states used to distinguish a pending draw from an available result.
  using Phase = State::EditCompletion::Phase;
  if (wait)
    work.phase.wait(Phase::Draw, std::memory_order_acquire);
  if (work.phase.load(std::memory_order_acquire) != Phase::Display)
    return;
  auto& raw = *state_->planes_[0]->state_;
  auto& binding = raw.source;
  state_->pending_edit_.reset();
  state_->edit_pending_.store(false, std::memory_order_release);
  if (work.failure) {
    if (!work.history.rolled_back() || !work.reader || !work.reader->lease.ready())
      std::rethrow_exception(work.failure);
    state_->edit_refusal_ = std::exchange(work.failure, {});
    // A previously selected product can still use its immutable clean input.
    // An unpublished candidate must report the refusal before selection.
    const bool fallback =
        !state_->candidate_edit_ && !state_->cancelling_edit_ && !work.cancel.stop_requested();
    transaction.unlock();
    if (fallback)
      FinalizeWorkspace();
    return;
  }
  if (!work.committed)
    return;
  const bool current = !state_->retire_edit_.load(std::memory_order_acquire) &&
                       !state_->cancelling_edit_ && state_->workspace_ &&
                       state_->workspace_->admitted() && binding.read == work.reader &&
                       !work.cancel.stop_requested();
  if (current) {
    state_->display_ = binding;
    state_->display_.read = {operation, work.reader.get()};
    state_->display_.transparent = true;
  }
  binding.preimage = work.history.Original();
  binding.read.reset();
  raw.plane = binding.clean();
  raw.plane.allocation.owner = raw.allocation_owner;
  state_->private_read_.reset();
  transaction.unlock();
  if (current) {
    try {
      FinalizeWorkspace();
    } catch (const std::bad_alloc&) {
      state_->edit_refusal_ = std::current_exception();
    } catch (const std::length_error&) {
      state_->edit_refusal_ = std::current_exception();
    } catch (const CudaError& error) {
      if (error.status() != cudaErrorMemoryAllocation)
        throw;
      state_->edit_refusal_ = std::current_exception();
    }
  }
}

bool ImageProductBuffer::EditPending() const noexcept {
  return state_->edit_pending_.load(std::memory_order_acquire);
}

void ImageProductBuffer::RetireEdit() noexcept {
  state_->retire_edit_.store(true, std::memory_order_release);
  ImageSourceBinding previous;
  std::unique_lock transaction(state_->transaction_, std::try_to_lock);
  if (!transaction.owns_lock())
    return;
  state_->retire_edit_.store(false, std::memory_order_release);
  if (state_->pending_edit_) {
    state_->cancelling_edit_ = true;
    state_->edit_->cancel.request_stop();
  }
  previous = std::move(state_->display_);
  const auto workspace = state_->workspace_;
  const ImageWorkspaceContent content{state_->planes_[0]->state_->allocation_owner,
                                      state_->generation_};
  transaction.unlock();
  if (previous.read && workspace)
    workspace->RetireSample(content);
}

void ImageProductBuffer::CompleteWorkspace() {
  if (state_->edit_ && state_->edit_->phase.load() == State::EditCompletion::Phase::Closed &&
      state_->edit_->failure)
    std::rethrow_exception(state_->edit_->failure);
  if (state_->retire_edit_.load(std::memory_order_acquire))
    RetireEdit();
  CompleteEdit(false);
  if (state_->workspace_)
    state_->workspace_->Complete();
  if (state_->discard_requested_.load())
    DiscardSource();
}

BorrowedImageWorkspace ImageProductBuffer::BorrowWorkspace() const {
  std::shared_lock transaction(state_->transaction_, std::try_to_lock);
  if (!transaction.owns_lock() || state_->generation_ == 0U || !state_->workspace_ ||
      !state_->workspace_->Contains(
          {state_->planes_[0U]->state_->allocation_owner, state_->generation_}))
    return {};
  BorrowedImageProductReadView source{
    std::make_shared<BorrowedImageProductReadView::Lease>(state_, std::move(transaction))};
  source.count_ = state_->plane_count_;
  for (std::size_t index = 0U; index != state_->plane_count_; ++index) {
    source.planes_[index] = BorrowedImageReadView{std::make_unique<BorrowedImageReadView::Lease>(
        state_->planes_[index]->state_, state_->completion_, source.lease_,
        source.lease_->generation, &source.lease_->lock, state_->availability_sink_, true)};
    if (!source.planes_[index].lease_->lock.owns_lock())
      return {};
  }
  if (!source.valid())
    return {};
  return BorrowedImageWorkspace(std::move(source), state_->workspace_);
}

ImageWorkspaceObservation ImageProductBuffer::ObserveWorkspace() const {
  std::shared_lock lock(state_->transaction_, std::try_to_lock);
  if (!lock.owns_lock() || state_->generation_ == 0U)
    return {};
  return {state_->planes_[0U]->state_->allocation_owner, state_->generation_, state_->workspace_,
          state_->planes_[0U]->state_->source.pool()};
}

ImageStreamSettlement ImageProductBuffer::SettleWorkspace() noexcept {
  try {
    CompleteEdit(true);
  } catch (...) {
    return {.completion_reached = false, .failure = std::current_exception()};
  }
  return state_->workspace_ ? state_->workspace_->Settle()
                            : ImageStreamSettlement{.completion_reached = true};
}

ImageProductLayout ImageProductBuffer::layout() const noexcept {
  return state_->layout_;
}

std::uint32_t ImageProductBuffer::capacity_width() const noexcept {
  return state_->planes_[0U]->capacity_width();
}

std::uint32_t ImageProductBuffer::capacity_height() const noexcept {
  return state_->planes_[0U]->capacity_height();
}

std::size_t ImageProductBuffer::staging_capacity_bytes() const noexcept {
  std::size_t result = 0U;
  for (std::size_t index = 0U; index != state_->plane_count_; ++index)
    result = std::max(result, state_->planes_[index]->staging_capacity_bytes());
  return result;
}

ImageStorageFootprint ImageProductBuffer::StorageFootprint() const noexcept {
  std::shared_lock transaction(state_->transaction_);
  ImageStorageFootprint result;
  for (std::size_t index = 0U; index != state_->plane_count_; ++index) {
    const auto& plane = *state_->planes_[index]->state_;
    std::shared_lock lock(plane.access);
    if (plane.external_storage) {
      if (plane.external_storage != state_->workspace_)
        result.device_bytes += plane.external_bytes;
    } else if (plane.plane.data != 0U && !plane.source.typed())
      result.device_bytes += plane.plane.descriptor.pitch_bytes * plane.capacity_height;
    result.pinned_bytes += plane.staging_bytes;
    if (plane.reusable_plane.data != 0U)
      result.device_bytes +=
          plane.reusable_plane.descriptor.pitch_bytes * plane.reusable_plane.allocation.height;
  }
  if (state_->edit_) {
    result.preimage_reserved_bytes = state_->edit_->history.reserved_bytes();
    result.patch_resident_bytes = state_->edit_->history.patch_bytes();
    result.device_bytes += result.patch_resident_bytes;
  }
  if (state_->workspace_) {
    const auto workspace = state_->workspace_->StorageFootprint();
    result.device_bytes += workspace.device_bytes;
    result.pinned_bytes += workspace.pinned_bytes;
  }
  return result;
}

std::uint64_t ImageProductBuffer::revision() const noexcept {
  std::shared_lock transaction(state_->transaction_);
  return state_->generation_;
}

bool ImageProductBuffer::writable() const {
  if (terminal())
    throw std::runtime_error("image product storage is quarantined");
  std::unique_lock transaction(state_->transaction_, std::try_to_lock);
  if (!transaction.owns_lock())
    return false;
  if (state_->pending_edit_ || state_->receiver_reads_.load(std::memory_order_acquire) != 0U)
    return false;
  // A cross-device copy may release the raw read before final display work
  // settles. Keep its workspace attached to this completion-draining owner.
  if (state_->workspace_ && state_->workspace_->FinalizationPending())
    return false;
  if (state_->unsettled_source_)
    throw std::runtime_error("image product retains an unsettled source");
  std::array<std::unique_lock<std::shared_mutex>, 2U> locks;
  for (std::size_t index = 0U; index != state_->plane_count_; ++index) {
    locks[index] = std::unique_lock{state_->planes_[index]->state_->access, std::try_to_lock};
    if (!locks[index].owns_lock())
      return false;
    if (state_->planes_[index]->state_->unavailable.load(std::memory_order_acquire))
      throw std::runtime_error("image product storage is quarantined");
  }
  return true;
}

bool ImageProductBuffer::ReserveWorkspaceWrite() {
  std::unique_lock transaction(state_->transaction_, std::try_to_lock);
  if (!transaction.owns_lock())
    return false;
  if (state_->workspace_reserved_)
    return false;
  if (state_->workspace_ && !state_->workspace_->WriteAvailable())
    return true;
  if (state_->raw_workspace_ && !state_->raw_workspace_->WriteAvailable())
    return true;
  return state_->ReservePhysicalWork();
}

void ImageProductBuffer::DiscardSource() noexcept {
  state_->discard_requested_.store(true);
  try {
    std::unique_lock transaction(state_->transaction_, std::try_to_lock);
    if (!transaction.owns_lock() || state_->pending_edit_ || state_->display_.read || terminal() ||
        state_->unsettled_source_ || state_->receiver_reads_.load(std::memory_order_acquire) ||
        (state_->workspace_ && state_->workspace_->FinalizationPending()))
      return;
    const auto locks = state_->LockPlanes();
    state_->discard_requested_.store(false);
    if (!state_->planes_[0]->state_->source.typed())
      return;
    for (auto& plane : state_->planes_)
      if (plane)
        plane->state_->ReleaseBorrowed();
    state_->private_read_.reset();
    state_->generation_ = 0;
  } catch (...) {
    if (state_->private_read_)
      state_->private_read_->lease.Quarantine();
  }
}

void ImageProductBuffer::CancelWorkspaceWrite() noexcept {
  std::unique_lock transaction(state_->transaction_);
  if (!state_->workspace_reserved_)
    return;
  state_->workspace_reserved_->CancelWrite();
  if (state_->workspace_ != state_->workspace_reserved_ && state_->workspace_)
    state_->workspace_->CancelWrite();
  state_->ReplaceWorkspace(state_->workspace_reserved_);
}

bool ImageProductBuffer::terminal() const noexcept {
  for (std::size_t index = 0U; index != state_->plane_count_; ++index)
    if (state_->planes_[index]->state_->unavailable.load(std::memory_order_acquire))
      return true;
  return false;
}

bool ImageProductBuffer::Owns(const BorrowedImageProductReadView& source) const noexcept {
  return source.lease_ && source.lease_->product == state_;
}

void ImageProductBuffer::SetAvailabilitySink(std::shared_ptr<const std::function<void()>> sink) {
  std::unique_lock transaction(state_->transaction_);
  state_->availability_sink_ = std::move(sink);
  if (state_->workspace_)
    state_->workspace_->SetAvailabilitySink(state_->availability_sink_);
  if (state_->raw_workspace_ && state_->raw_workspace_ != state_->workspace_)
    state_->raw_workspace_->SetAvailabilitySink(state_->availability_sink_);
}
}  // namespace mmltk::frameworks::gpu
