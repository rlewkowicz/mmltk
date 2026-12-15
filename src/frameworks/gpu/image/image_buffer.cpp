// Synchronous pinned staging must not join another worker's legacy stream,
// especially while TensorRT builds or captures a graph in the source context.
#define CUDA_API_PER_THREAD_DEFAULT_STREAM
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
#include "src/frameworks/gpu/memory/virtual_device_allocation.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <mutex>
#include <thread>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <utility>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>
#include "src/common/io/noexcept_io.h"
#include "src/common/io/scoped_fd.h"
#include "src/common/system/execution_policy.h"
namespace mmltk::frameworks::gpu {
[[nodiscard]] std::uint64_t next_image_allocation_identity() {
 static std::atomic<std::uint64_t> next{1U};
 auto value = next.load(std::memory_order_relaxed);
 do {
  if (value == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("image allocation identity exhausted");
 } while (!next.compare_exchange_weak(value, value + 1U, std::memory_order_relaxed));
 return value;
}
namespace {
class TransferTrace final {
public:
 TransferTrace() {
  const auto* path = std::getenv("MMLTK_NUMA_TRANSFER_TRACE_FILE");
  if (path && *path) descriptor_.reset(::open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600));
 }
 [[nodiscard]] bool enabled() const noexcept { return descriptor_.get() >= 0; }
 void Write(const char* record, const int size, const std::size_t capacity) const noexcept {
  if (size > 0 && static_cast<std::size_t>(size) < capacity) mmltk::common::io::write_all_noexcept(descriptor_.get(), {record, static_cast<std::size_t>(size)});
 }

private:
 mmltk::common::io::ScopedFd descriptor_;
};
void LogContext(const char* operation, const void* owner, std::uintptr_t context, int device, DeviceContextMode mode) noexcept {
 const TransferTrace trace;
 if (!trace.enabled()) return;
 CUcontext current = nullptr;
 const auto status = cuCtxGetCurrent(&current);
 char record[384];
 const int size = std::snprintf(record, sizeof(record),
  "{\"event\":\"image_context\",\"operation\":\"%s\",\"owner\":%llu,\"context\":%llu,"
  "\"current\":%llu,\"current_status\":%d,\"device\":%d,\"mode\":\"%s\",\"thread\":%d}\n",
  operation, static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(owner)), static_cast<unsigned long long>(context),
  static_cast<unsigned long long>(reinterpret_cast<std::uintptr_t>(current)), static_cast<int>(status), device, mode == DeviceContextMode::PrimaryInterop ? "primary" : "isolated",
  static_cast<int>(::gettid()));
 trace.Write(record, size, sizeof(record));
}
void LogStaging(const DeviceContext& receiver, int source_device, std::size_t bytes) noexcept {
 const TransferTrace trace;
 if (!trace.enabled()) return;
 const auto* execution = receiver.execution();
 char record[256];
 const int size = std::snprintf(record, sizeof(record),
  "{\"event\":\"image_host_staging\",\"source_device\":%d,\"receiver_device\":%d,\"node\":%d,\"bytes\":%zu,"
  "\"completion\":\"source-event,synchronous-d2h,receiver-stream\"}\n",
  source_device, receiver.device(), execution ? execution->placement.numa_node : -1, bytes);
 trace.Write(record, size, sizeof(record));
}
void CheckCuda(const char* operation, const CUresult result) {
 if (result == CUDA_SUCCESS) return;
 const char* detail = nullptr;
 static_cast<void>(cuGetErrorString(result, &detail));
 throw std::runtime_error(std::string{operation} + ": " + (detail == nullptr ? "unknown CUDA error" : detail));
}
[[nodiscard]] std::exception_ptr CudaFailure(const char* operation, const CUresult result) noexcept {
 if (result == CUDA_SUCCESS) return {};
 try {
  CheckCuda(operation, result);
 } catch (...) { return std::current_exception(); }
 return {};
}
[[noreturn]] void ThrowExecutionFailure(const ImageCopyBackend::StreamSettlement& settled, std::exception_ptr initiating = {}) {
 throw ImageStreamExecutionFailure(combine_image_failures(std::move(initiating), settled.failure));
}
void SettleReceiver(ImageStream& stream, bool& completed) {
 const auto settled = stream.Settle();
 completed = settled.completion_reached;
 if (!settled.completion_reached || settled.failure) ThrowExecutionFailure(settled);
}
void LogCopyFailure(const DeviceContext& receiver, const char* boundary, const bool completion_reached) noexcept {
 const TransferTrace trace;
 if (!trace.enabled()) return;
 char record[256];
 const int size = std::snprintf(record, sizeof(record), "{\"event\":\"image_copy_failure\",\"boundary\":\"%s\",\"receiver_device\":%d,\"completion_reached\":%s}\n", boundary, receiver.device(),
  completion_reached ? "true" : "false");
 trace.Write(record, size, sizeof(record));
}
template <typename ReadView>
ImageCopyBackend::StreamSettlement RetainUnsettledRead(ImageStream& stream, ReadView& source, std::optional<ReadView>& retained) noexcept {
 const auto settled = stream.Settle();
 if (!settled.completion_reached) {
  source.Quarantine();
  retained.emplace(std::move(source));
 }
 return settled;
}
[[nodiscard]] constexpr bool CompletionBoundaryReached(const CUresult result) noexcept {
 switch (result) {
  case CUDA_ERROR_DEINITIALIZED:
  case CUDA_ERROR_NOT_INITIALIZED:
  case CUDA_ERROR_INVALID_CONTEXT:
  case CUDA_ERROR_INVALID_HANDLE: return false;
  default: return true;
 }
}
class NativeImageCopyBackend final : public ImageCopyBackend {
public:
 [[nodiscard]] CreatedContext CreateContext(const int device, const DeviceContextMode mode) override {
  CheckCuda("initialize CUDA", cuInit(0U));
  CUdevice selected = 0;
  CheckCuda("select CUDA device", cuDeviceGet(&selected, device));
  CUcontext context = nullptr;
  if (mode == DeviceContextMode::PrimaryInterop)
   CheckCuda("retain CUDA primary context", cuDevicePrimaryCtxRetain(&context, selected));
  else {
   CheckCuda("create CUDA context", cuCtxCreate(&context, nullptr, CU_CTX_SCHED_AUTO, selected));
   try {
    // Creation pushes a stack entry, while every ordinary bind
    // replaces the top. Balance the push before leaving the new
    // owner current so later retirement cannot expose stale owners.
    CUcontext created = nullptr;
    CheckCuda("detach new CUDA context", cuCtxPopCurrent(&created));
    CheckCuda("bind new CUDA context", cuCtxSetCurrent(context));
   } catch (...) {
    static_cast<void>(cuCtxDestroy(context));
    throw;
   }
  }
  return {.handle = reinterpret_cast<std::uintptr_t>(context), .native = context};
 }
 void DestroyContext(const int device, const DeviceContextMode mode, const std::uintptr_t context) noexcept override {
  if (context == 0U) return;
  if (mode == DeviceContextMode::Isolated) {
   static_cast<void>(cuCtxDestroy(reinterpret_cast<CUcontext>(context)));
   return;
  }
  // A primary retain owns a reference without pushing a thread stack entry.
  CUdevice selected = 0;
  if (cuDeviceGet(&selected, device) == CUDA_SUCCESS) static_cast<void>(cuDevicePrimaryCtxRelease(selected));
 }
 void BindContext(const std::uintptr_t context) override { CheckCuda("bind CUDA context", cuCtxSetCurrent(reinterpret_cast<CUcontext>(context))); }
 [[nodiscard]] std::uintptr_t CreateStream(const std::uintptr_t context) override {
  BindContext(context);
  CUstream stream = nullptr;
  CheckCuda("create CUDA stream", cuStreamCreate(&stream, CU_STREAM_NON_BLOCKING));
  return reinterpret_cast<std::uintptr_t>(stream);
 }
 void DestroyStream(const std::uintptr_t context, const std::uintptr_t stream) noexcept override {
  // CLEANUP-IGNORE: A nullable handle and context binding precede distinct CUDA stream, event, and allocation destruction contracts.
  if (stream == 0U) return;
  static_cast<void>(cuCtxSetCurrent(reinterpret_cast<CUcontext>(context)));
  static_cast<void>(cuStreamDestroy(reinterpret_cast<CUstream>(stream)));
 }
 [[nodiscard]] std::uintptr_t CreateEvent(const std::uintptr_t context) override {
  BindContext(context);
  CUevent event = nullptr;
  // CLEANUP-IGNORE: CUDA events and streams have distinct driver types, flags, and destruction obligations.
  CheckCuda("create CUDA event", cuEventCreate(&event, CU_EVENT_DISABLE_TIMING));
  return reinterpret_cast<std::uintptr_t>(event);
 }
 void DestroyEvent(const std::uintptr_t context, const std::uintptr_t event) noexcept override {
  // CLEANUP-IGNORE: A nullable handle and context binding precede distinct CUDA stream, event, and allocation destruction contracts.
  if (event == 0U) return;
  static_cast<void>(cuCtxSetCurrent(reinterpret_cast<CUcontext>(context)));
  static_cast<void>(cuEventDestroy(reinterpret_cast<CUevent>(event)));
 }
 [[nodiscard]] ImagePlaneView AllocatePlane(const std::uintptr_t context, const ImagePlaneKind kind, const std::uint32_t width, const std::uint32_t height) override {
  BindContext(context);
  CUdeviceptr data = 0U;
  std::size_t pitch = 0U;
  CheckCuda("allocate CUDA image plane", cuMemAllocPitch(&data, &pitch, static_cast<std::size_t>(width) * 4U, height, 16U));
  return {
   .data = data,
   // CLEANUP-IGNORE: The real device allocator and the test backend separately construct the canonical plane descriptor for their own storage.
   .descriptor = {
    .kind = kind,
    .format = ImageFormat::Rgba8,
    .width = width,
    .height = height,
    .pitch_bytes = pitch,
   },
  };
 }
 void FreePlane(const std::uintptr_t context, const CUdeviceptr data) noexcept override {
  // CLEANUP-IGNORE: A nullable handle and context binding precede distinct CUDA stream, event, and allocation destruction contracts.
  if (data == 0U) return;
  static_cast<void>(cuCtxSetCurrent(reinterpret_cast<CUcontext>(context)));
  static_cast<void>(cuMemFree(data));
 }
 void ClearPlane(const std::uintptr_t context, const std::uintptr_t stream, const ImagePlaneView& plane) override {
  BindContext(context);
  CheckCuda("clear CUDA image plane", cuMemsetD2D8Async(plane.data, plane.descriptor.pitch_bytes, 0U, plane.descriptor.row_bytes(), plane.descriptor.height, reinterpret_cast<CUstream>(stream)));
 }
 [[nodiscard]] std::shared_ptr<void> AllocatePinned(const std::uintptr_t receiver_context, const mmltk::common::system::ExecutionPlacement* placement, const std::size_t bytes) override {
  if (!placement) throw std::invalid_argument("image staging requires receiver placement");
  auto storage = std::make_shared<PinnedHostBuffer>(reinterpret_cast<CUcontext>(receiver_context), *placement, true);
  storage->ensure_bytes(bytes);
  return std::shared_ptr<void>(storage, storage->data());
 }
 [[nodiscard]] bool CanAccessPeer(const int receiver, const int source) override {
  CUdevice receiver_device = 0;
  CUdevice source_device = 0;
  int accessible = 0;
  CheckCuda("select receiver CUDA device", cuDeviceGet(&receiver_device, receiver));
  CheckCuda("select source CUDA device", cuDeviceGet(&source_device, source));
  CheckCuda("query CUDA peer access", cuDeviceCanAccessPeer(&accessible, receiver_device, source_device));
  return accessible != 0;
 }
 void WaitEvent(const std::uintptr_t receiver_context, const std::uintptr_t receiver_stream, const std::uintptr_t source_event) override {
  BindContext(receiver_context);
  CheckCuda("wait for source image", cuStreamWaitEvent(reinterpret_cast<CUstream>(receiver_stream), reinterpret_cast<CUevent>(source_event), 0U));
 }
 void CopySameDevice(const std::uintptr_t context, const std::uintptr_t stream, const ImagePlaneView& destination, const std::uintptr_t source_context, const ImagePlaneView& source) override {
  CopyDevice(context, stream, destination, source_context, source, "copy same-device image");
 }
 void CopyPeer(const std::uintptr_t receiver_context, const std::uintptr_t receiver_stream, const int, const ImagePlaneView& destination, const std::uintptr_t source_context, const int,
  const ImagePlaneView& source) override {
  CopyDevice(receiver_context, receiver_stream, destination, source_context, source, "copy peer image");
 }
 void CopyDeviceToHost(const std::uintptr_t source_context, const ImagePlaneView& source, void* const destination, const std::size_t destination_pitch) override {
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
  CheckCuda("stage source image", cuMemcpy2D(&copy));
 }
 void CopyHostToDevice(
  const std::uintptr_t receiver_context, const std::uintptr_t receiver_stream, const void* const source, const std::size_t source_pitch, const ImagePlaneView& destination) override {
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
  CheckCuda("copy staged image", cuMemcpy2DAsync(&copy, reinterpret_cast<CUstream>(receiver_stream)));
 }
 void RecordEvent(const std::uintptr_t context, const std::uintptr_t stream, const std::uintptr_t event) override {
  BindContext(context);
  CheckCuda("record image completion", cuEventRecord(reinterpret_cast<CUevent>(event), reinterpret_cast<CUstream>(stream)));
 }
 void SynchronizeEvent(const std::uintptr_t context, const std::uintptr_t event) override {
  BindContext(context);
  CheckCuda("synchronize image event", cuEventSynchronize(reinterpret_cast<CUevent>(event)));
 }
 void NotifyStream(std::uintptr_t context, std::uintptr_t stream, StreamNotification& notification) override {
  BindContext(context);
  CheckCuda("enqueue image completion notification",
   cuStreamAddCallback(reinterpret_cast<CUstream>(stream), [](CUstream, CUresult status, void* value) { static_cast<StreamNotification*>(value)->Notify(status); }, &notification, 0U));
 }
 StreamSettlement SettleStream(const std::uintptr_t context, const std::uintptr_t stream) noexcept override {
  const auto bound = cuCtxSetCurrent(reinterpret_cast<CUcontext>(context));
  if (bound != CUDA_SUCCESS) return {.failure = CudaFailure("bind CUDA context for stream settlement", bound)};
  const auto settled = cuStreamSynchronize(reinterpret_cast<CUstream>(stream));
  return {
   .completion_reached = CompletionBoundaryReached(settled),
   .failure = CudaFailure("synchronize image stream", settled),
  };
 }

private:
 void CopyDevice(const std::uintptr_t receiver_context, const std::uintptr_t receiver_stream, const ImagePlaneView& destination, const std::uintptr_t source_context, const ImagePlaneView& source,
  const char* const operation) {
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
  CheckCuda(operation, cuMemcpy3DPeerAsync(&copy, reinterpret_cast<CUstream>(receiver_stream)));
 }
};
}  // namespace
std::shared_ptr<ImageCopyBackend> cuda_image_copy_backend() {
 static std::shared_ptr<ImageCopyBackend> backend = std::make_shared<NativeImageCopyBackend>();
 return backend;
}
std::optional<DeviceExecution> ImageCopyBackend::ResolveExecution(int device, int numa_node) { return resolve_device_execution(device, mmltk::common::system::NumaTopology::Capture(), numa_node); }
struct DeviceContext::State final {
 State(const int selected, std::shared_ptr<ImageCopyBackend> implementation, const DeviceContextMode selected_mode, int numa_node, std::optional<DeviceExecution> selected_execution)
     : device(selected), mode(selected_mode), backend(std::move(implementation)) {
  if (device < 0 || !backend) throw std::invalid_argument("image device context is unavailable");
  execution = selected_execution ? std::move(selected_execution) : backend->ResolveExecution(device, numa_node);
  std::optional<mmltk::common::system::ScopedExecutionPolicy> policy;
  if (execution) {
   if (execution->device != device) throw std::invalid_argument("image context placement device mismatch");
   policy.emplace(mmltk::common::system::ExecutionPolicyRequest{execution->placement.cpus, {}, 0, execution->placement.numa_node, -10, false});
  }
  owned = backend->CreateContext(device, mode);
  if (owned.handle == 0U) throw std::runtime_error("image device context creation returned no context");
  LogContext("created", this, owned.handle, device, mode);
 }
 ~State() {
  LogContext("destroy", this, owned.handle, device, mode);
  backend->DestroyContext(device, mode, owned.handle);
 }
 int device = -1;
 DeviceContextMode mode = DeviceContextMode::Isolated;
 std::shared_ptr<ImageCopyBackend> backend;
 ImageCopyBackend::CreatedContext owned{};
 std::optional<DeviceExecution> execution;
};
DeviceContext::DeviceContext(const int device, std::shared_ptr<ImageCopyBackend> backend, const DeviceContextMode mode, int numa_node, std::optional<DeviceExecution> execution)
    : state_(std::make_shared<State>(device, std::move(backend), mode, numa_node, std::move(execution))) {}
DeviceContext::~DeviceContext() = default;
int DeviceContext::device() const noexcept { return state_->device; }
const DeviceExecution* DeviceContext::execution() const noexcept { return state_->execution ? &*state_->execution : nullptr; }
bool DeviceContext::SharesCudaContext(const DeviceContext& other) const noexcept {
 return state_ && other.state_ && state_->owned.native && state_->owned.native == other.state_->owned.native && state_->device == other.state_->device;
}
void DeviceContext::Bind() const {
 LogContext("bind", state_.get(), state_->owned.handle, state_->device, state_->mode);
 state_->backend->BindContext(state_->owned.handle);
}
std::uintptr_t DeviceContext::CreateEvent() const {
 const auto event = state_->backend->CreateEvent(state_->owned.handle);
 if (event == 0U) throw std::runtime_error("image completion event creation returned no event");
 return event;
}
void DeviceContext::ValidateSelection(int device, const std::shared_ptr<ImageCopyBackend>& backend, DeviceContextMode mode, int numa_node, const std::optional<DeviceExecution>& execution) const {
 if (state_->device != device || state_->mode != mode || (backend && backend != state_->backend) || (execution && (!state_->execution || *execution != *state_->execution)) ||
     (numa_node >= 0 && (!state_->execution || state_->execution->placement.numa_node != numa_node)))
  throw std::invalid_argument("adopted image context does not match selected ownership");
}
DeviceContext DeviceContext::OnDevice(int device, std::optional<DeviceExecution> execution) const {
 if (execution && execution->device != device) throw std::invalid_argument("display execution device mismatch");
 if (device == this->device()) return *this;
 return DeviceContext(device, state_->backend, DeviceContextMode::PrimaryInterop, -1, std::move(execution));
}
void DeviceContext::DestroyEvent(std::uintptr_t event) const noexcept {
 if (event != 0U) state_->backend->DestroyEvent(state_->owned.handle, event);
}
void ImageCopyBackend::StreamNotification::Notify(CUresult status) noexcept {
 std::scoped_lock lock(return_mutex_);
 status_.store(status, std::memory_order_release);
 try {
  wake_();
 } catch (...) {}
 completed_ = true;
 returned_.notify_all();
}
struct ImageStream::NotificationState final {
 explicit NotificationState(DeviceContext retained) : context(std::move(retained)) {}
 DeviceContext context;
 ImageCopyBackend::StreamNotification callback;
 bool armed = false;
 TerminalCudaRetirementOwner terminal{1U};
 TerminalCudaRetirementLease retention = ReserveTerminalCudaLease(terminal);
};
void ImageStream::Record(std::uintptr_t event) { context_.state_->backend->RecordEvent(context_.state_->owned.handle, stream_, event); }
void ImageStream::Notify(std::function<void()> wake) {
 if (!wake) throw std::invalid_argument("image completion notification is empty");
 if (!notification_) notification_ = std::make_shared<NotificationState>(context_);
 if (notification_->armed) throw std::logic_error("image completion notification is awaiting settlement");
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
void ImageStream::AwaitEvent(std::uintptr_t event) { context_.state_->backend->WaitEvent(context_.state_->owned.handle, stream_, event); }
ImageStream::ImageStream(DeviceContext context) : context_(std::move(context)) {
 stream_ = context_.state_->backend->CreateStream(context_.state_->owned.handle);
 if (stream_ == 0U) throw std::runtime_error("image stream creation returned no stream");
}
ImageStream::~ImageStream() { Close(); }
void ImageStream::Close() noexcept {
 if (notification_ && notification_->armed && !Settle().completion_reached) {
  // The existing stream boundary retains the callback and its context
  // when even terminal CUDA completion cannot establish safe release.
  auto retained = std::move(notification_);
  auto retention = std::move(retained->retention);
  std::move(retention).Install(TerminalCudaCustody::Share(std::move(retained)), cudaErrorUnknown);
  stream_ = 0U;
  return;
 }
 if (stream_ != 0U) context_.state_->backend->DestroyStream(context_.state_->owned.handle, stream_);
 stream_ = 0U;
 notification_.reset();
}
ImageStream::ImageStream(ImageStream&& other) noexcept
    : context_(std::move(other.context_)), stream_(std::exchange(other.stream_, 0U)), settlement_failure_(std::move(other.settlement_failure_)), notification_(std::move(other.notification_)) {}
ImageStream& ImageStream::operator=(ImageStream&& other) noexcept {
 if (this == &other) return *this;
 Close();
 context_ = std::move(other.context_);
 stream_ = std::exchange(other.stream_, 0U);
 settlement_failure_ = std::move(other.settlement_failure_);
 notification_ = std::move(other.notification_);
 return *this;
}
void ImageStream::Synchronize() {
 const auto settled = Settle();
 if (!settled.completion_reached || settled.failure) ThrowExecutionFailure(settled);
}
void ImageStream::ClearPlane(const ImagePlaneView& plane) { context_.state_->backend->ClearPlane(context_.state_->owned.handle, stream_, plane); }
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
  settled.failure = combine_image_failures(CudaFailure("image stream completion notification", status), settled.failure);
  if (settled.completion_reached) {
   notification_->armed = false;
   callback.wake_ = {};
  }
 }
 if ((!settled.completion_reached || settled.failure) && !is_image_execution_failure(settled.failure)) {
  try {
   throw ImageStreamExecutionFailure(settled.failure);
  } catch (...) { settled.failure = std::current_exception(); }
 }
 settlement_failure_ = combine_image_failures(settlement_failure_, settled.failure);
 return {.completion_reached = settled.completion_reached, .failure = settlement_failure_};
}
void ImageStream::RethrowAfterSettlement(std::exception_ptr submission) {
 const auto settled = Settle();
 if (!settled.completion_reached || settled.failure) ThrowExecutionFailure(settled, submission);
 std::rethrow_exception(submission);
}
namespace {
std::uint64_t transfer_stamp() noexcept {
 return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
}
ImageTransferTimer::~ImageTransferTimer() {
 if (begin_) static_cast<void>(cudaEventDestroy(begin_));
 if (end_) static_cast<void>(cudaEventDestroy(end_));
}
void ImageTransferTimer::Begin(ImageTransferProbe probe,ImagePixelTransfer kind,std::uint64_t read,std::uint64_t write,std::uintptr_t stream,
 std::uint32_t reserved_root,std::uint32_t secondary_resident) noexcept {
 if (!probe.record) return;
 if (probe_.record) Complete(false);
 probe_=probe;
 sample_={probe.revision,transfer_stamp(),0,0,read,write,kind,reserved_root,secondary_resident};
 const unsigned prior=unsigned(begin_!=nullptr)+unsigned(end_!=nullptr);
 timed_=false;
 started_=(begin_ || cudaEventCreate(&begin_)==cudaSuccess) && (end_ || cudaEventCreate(&end_)==cudaSuccess) &&
  cudaEventRecord(begin_,reinterpret_cast<cudaStream_t>(stream))==cudaSuccess;
 sample_.events_created=unsigned(begin_!=nullptr)+unsigned(end_!=nullptr)-prior;
}
void ImageTransferTimer::End(std::uintptr_t stream) noexcept {
 if (probe_.record && started_) timed_=cudaEventRecord(end_,reinterpret_cast<cudaStream_t>(stream))==cudaSuccess;
}
void ImageTransferTimer::Complete(bool settled) noexcept {
 if (!probe_.record) return;
 if (settled) {
  sample_.completed=transfer_stamp();
  float ms{};
  if (timed_ && cudaEventElapsedTime(&ms,begin_,end_)==cudaSuccess && ms>0)
   sample_.gpu_ns=static_cast<std::uint64_t>(ms*1'000'000.0);
 }
 probe_.record(probe_,sample_);
 probe_={};
}
struct ImagePixelHistory::State {
 struct Storage final {
  std::shared_ptr<VirtualDeviceAllocation> device=std::make_shared<VirtualDeviceAllocation>();
  TerminalCudaRetirementOwner retirement{1};
  TerminalCudaRetirementLease custody=ReserveTerminalCudaLease(retirement);
  ~Storage() {
   if (device && device->Release()!=CUDA_SUCCESS)
    std::move(custody).Install(TerminalCudaCustody::Share(std::move(device)),cudaErrorUnknown);
  }
 };
 struct Patch {
  ImageRegion damage, coverage;
  CUdeviceptr source{}, saved{};
  std::size_t pitch{}, offset{};
  [[nodiscard]] std::size_t row() const noexcept {return std::size_t(coverage.width)*3;}
 };
 explicit State(DeviceContext owner,std::size_t limit,std::size_t patches):context(std::move(owner)),budget(limit),patch_limit(patches){}
 DeviceContext context;
 const std::size_t budget,patch_limit;
 std::size_t granularity{};
 std::atomic_size_t secondary{};
 std::atomic<std::weak_ptr<const ImagePreimage>> retained_root;
 std::shared_ptr<Storage> storage;
 std::shared_ptr<DmaImageRead> clean;
 bool writing_clean{};
 std::optional<ImageStream> stream;
 TerminalCudaRetirementOwner retirement{1};
 TerminalCudaRetirementLease custody=ReserveTerminalCudaLease(retirement);
 std::shared_ptr<ImagePreimage> first;
 std::weak_ptr<const ImagePreimage> borrowed;
 std::array<Patch,64> patches{};
 std::size_t count{},used{};
 DmaTicket expected{};
 DmaImageRead* active{};
 Observe observe{};
 ImageTransferProbe probe{};
 ImageTransferTimer timer;
 void Settle() {
  try {stream->Synchronize();}
  catch (...) {timer.Complete(false);throw;}
  timer.Complete(true);
 }
 Snapshot status=Snapshot::Unavailable;
 bool cancel=false;
 bool terminal=false;
 bool rolled_back=false;

 void Transfer(const Patch& patch,bool restore,ImageRegion region) {
  const auto y=region.y-patch.coverage.y;
  const auto x=(region.x-patch.coverage.x)*3U;
  const auto device=patch.source+y*patch.pitch+x;
  const auto backup=patch.saved+y*patch.row()+x;
  const auto bytes=std::size_t(region.width)*3;
  const auto kind=restore?ImagePixelTransfer::Restore:ImagePixelTransfer::Snapshot;
  if (probe.record) timer.Begin(probe,kind,bytes*region.height,bytes*region.height,stream->native_handle(),
    clean ? clean->lease.grant().request.padded_bytes : 0,static_cast<std::uint32_t>(secondary.load()));
  if (observe) observe(kind,bytes,region.height,stream->native_handle(),true);
  const auto result=cudaMemcpy2DAsync(reinterpret_cast<void*>(restore ? device : backup),restore ? patch.pitch : patch.row(),
   reinterpret_cast<const void*>(restore ? backup : device),restore ? patch.row() : patch.pitch,bytes,region.height,
   cudaMemcpyDeviceToDevice,reinterpret_cast<cudaStream_t>(stream->native_handle()));
  ensure_cuda_ok(result,restore?"restore image patch":"snapshot image patch");
  if (probe.record) timer.End(stream->native_handle());
  if (observe) observe(kind,bytes,region.height,stream->native_handle(),false);
 }
 void RestoreClean(ImageRegion region) {
  for (std::size_t i=count;i>0;--i) {
   const auto& patch=patches[i-1];
   const auto old=patch.coverage;
   const auto x=std::max(old.x,region.x), y=std::max(old.y,region.y);
   const auto right=std::min(old.x+old.width,region.x+region.width);
   const auto bottom=std::min(old.y+old.height,region.y+region.height);
   if (x<right && y<bottom) Transfer(patch,true,{x,y,right-x,bottom-y});
  }
 }
 static constexpr DmaCompletion completed{.original=true,.visible=true,.valid_payload=true};
 void Poison() noexcept {
  if (terminal) return;
  terminal=true;
  status=Snapshot::Failed;
  if (active) {
   active->lease.Quarantine();
   active=nullptr;
  }
  if (clean && writing_clean) clean->lease.Quarantine();
  if (storage) std::move(custody).Install(TerminalCudaCustody::Share(std::move(storage)),cudaErrorUnknown);
 }
 void Rollback(bool dirty) {
  if (!active) return;
  try {
   if (stream) Settle();
   if (dirty) {
    Transfer(patches[count],true,patches[count].coverage);
    Settle();
   }
   if (writing_clean) {
    clean->lease.Complete({.original=true,.visible=true,.valid_payload=false});
    clean.reset();
    writing_clean=false;
   }
   if (!count) {first.reset();clean.reset();}
   active->lease.RestoreEdit(completed);
   active=nullptr;
  } catch (...) { Poison(); throw; }
 }
 [[noreturn]] void Fail(bool dirty) {
  auto cause=std::current_exception();
  timer.Complete(false);
  status=Snapshot::Failed;
  const bool owned=active!=nullptr;
  try { Rollback(dirty); }
  catch (...) {throw ImageStreamExecutionFailure(combine_image_failures(cause,std::current_exception()));}
  if (owned && !terminal && !is_image_execution_failure(cause) && !find_image_failure<CudaContextFailure>(cause)) {
   rolled_back=true;
   if (auto cuda=find_image_failure<CudaError>(cause)) {
    try {std::rethrow_exception(cuda);} catch (const CudaError& error) {rolled_back=!error.shared_failure();}
   }
  }
  std::rethrow_exception(cause);
 }
};
bool ImagePixelHistory::rolled_back() const noexcept {return state_->rolled_back;}
ImagePixelHistory::ImagePixelHistory(DeviceContext owner,std::size_t bytes,std::size_t patch_limit) {
 if (!bytes || bytes>kDmaSlotBytes) throw std::invalid_argument("invalid image preimage budget");
 state_=std::make_unique<State>(std::move(owner),bytes,patch_limit);
}
ImagePixelHistory::~ImagePixelHistory() noexcept {
 if (state_->count && state_->first) state_->first->pool->Quarantine();
 if (state_->active) {
  try { state_->Rollback(false); }
  catch (...) { state_->Poison(); }
 }
}
bool ImagePixelHistory::Reset() noexcept {
 auto& s=*state_;
 if (s.terminal || s.active || s.count!=0 || !s.borrowed.expired() || s.first.use_count()>1) return false;
 s.first.reset();
 s.clean.reset();
 s.count=s.used=0;
 s.expected={};
 s.status=Snapshot::Unavailable;
 return true;
}
ImagePixelHistory::Snapshot ImagePixelHistory::status() const noexcept {return state_->status;}
std::size_t ImagePixelHistory::reserved_bytes() const noexcept {
 const auto retained=state_->retained_root.load().lock();
 if (!retained) return 0;
 const auto& d=retained->saved.descriptor;
 return (d.pitch_bytes*d.height+4095U)&~std::size_t{4095U};
}
std::size_t ImagePixelHistory::patch_bytes() const noexcept {return state_->secondary.load();}
std::size_t ImagePixelHistory::resident_bytes() const noexcept {return patch_bytes()+reserved_bytes();}
std::shared_ptr<const ImagePreimage> ImagePixelHistory::Original() const noexcept {
 return state_->count ? state_->first : nullptr;
}
bool ImagePixelHistory::Begin(DmaImageRead& image,ImageRegion damage,std::uintptr_t source_ready,Observe observer,ImageTransferProbe probe) {
 auto& s=*state_;
 s.rolled_back=false;
 if (s.active || s.terminal || (!s.count && (!s.borrowed.expired() || s.first.use_count()>1))) return false;
 s.status=Snapshot::Unavailable;
 if (!image || !image.owner->current_context() || !s.context.SharesCudaContext(image.owner->context()) ||
     s.count==s.patches.size() || !damage.valid()) return false;
 const auto grant=image.lease.grant();
 const auto& root=grant.request.view;
 const auto bytes=grant.request.key.useful_bytes;
 if ((s.count && grant.ticket!=s.expected) || root.shape.layout!=SourceLayout::Packed ||
     (root.shape.channels!=SourceChannels::Bgr && root.shape.channels!=SourceChannels::Rgb) || root.shape.element!=SourceElement::U8 || !root.crop(damage,bytes)) return false;
 auto area=damage;
 if (s.count) {
  const auto old=s.patches[s.count-1].damage;
  const auto x=std::min(area.x,old.x),y=std::min(area.y,old.y);
  area={x,y,std::max(area.x+area.width,old.x+old.width)-x,std::max(area.y+area.height,old.y+old.height)-y};
 }
 const auto crop=root.crop(area,bytes);
 const auto length=std::size_t(area.width)*area.height*3;
 const auto root_bytes=std::size_t(root.shape.width)*root.shape.height*3;
 const auto padded=(root_bytes+4095U)&~std::size_t{4095U};
 if (!crop || padded>s.budget) return false;
 const auto remaining=s.budget-padded;
 const auto capacity=std::min(remaining,s.patch_limit);
 if (s.count && (s.used<padded || s.used-padded>capacity || length>capacity-(s.used-padded))) return false;
 // The old root and all of its borrowers have retired before replacement.
 if (!s.count && s.storage && s.storage->device->resident_bytes()>remaining) {
  CheckCuda("retire incompatible patch allocation",s.storage->device->Release());
  s.storage.reset();
  s.secondary=0;
 }
 if (!image.lease.TryEdit()) return false;
 s.active=&image;
 s.cancel=false;
 s.observe=observer;
 s.probe=probe;
 try {
  if (!s.stream) s.stream.emplace(s.context);
  if (s.count && s.secondary.load()<s.used-padded+length) {
   // Existing secondary pixels cannot move during a patch chain.
   if (s.used!=padded) {s.Rollback(false);return false;}
   if (!s.granularity) {
    CUmemAllocationProp properties{};
    properties.type=CU_MEM_ALLOCATION_TYPE_PINNED;
    properties.location={CU_MEM_LOCATION_TYPE_DEVICE,s.context.device()};
    ensure_cuda_driver_ok(cuMemGetAllocationGranularity(&s.granularity,&properties,CU_MEM_ALLOC_GRANULARITY_MINIMUM),"query patch allocation granularity");
   }
   const auto available=s.granularity ? remaining/s.granularity*s.granularity : 0;
   if (available<length) {s.Rollback(false);return false;}
   if (s.storage) {
    ensure_cuda_driver_ok(s.storage->device->Release(),"resize patch allocation");
    s.storage.reset();
    s.secondary=0;
   }
   auto storage=std::make_shared<State::Storage>();
   const auto allocation=storage->device->Allocate(s.context.device(),std::min(available,capacity));
   if (allocation==CUDA_ERROR_OUT_OF_MEMORY) {s.Rollback(false);return false;}
   ensure_cuda_driver_ok(allocation,"reserve bounded image preimages");
   const auto resident=storage->device->resident_bytes();
   if (resident>remaining || resident<length) {s.Rollback(false);return false;}
   s.storage=std::move(storage);
   s.secondary=resident;
  }
  auto& patch=s.patches[s.count];
  if (!s.count) {
   s.first.reset();
   const auto row=root.shape.width*3U;
   const auto packed=row*root.shape.height;
   auto request=grant.request;
   request.producer=DmaProducer::Cuda;
   request.producer_epoch=0;
   request.cache=false;
   request.view={root.shape,0,packed};
   request.view.shape.row_bytes=row;
   request.key.useful_bytes=packed;
   request.alignment=4096;
   request.padded_bytes=(packed+4095U)&~4095U;
   {
    s.clean.reset();
    auto lease=image.owner->Reserve(request);
    if (!lease) {s.Rollback(false); return false;}
    s.clean=DmaImageRead::Retain<DmaImageRead>(image.owner,std::move(lease),0);
   }
   const auto backup=s.clean->lease.TrySubmitDeferred();
   if (!backup) {
    s.clean.reset();
    s.Rollback(false);
    return false;
   }
   s.writing_clean=true;
   s.clean->address=backup->address;
   const ImageRegion full{0,0,root.shape.width,root.shape.height};
   patch={damage,full,image.address+root.offset,backup->address,root.shape.row_bytes,0};
   const auto format=root.shape.channels==SourceChannels::Rgb ? ImageFormat::Rgb8 : ImageFormat::Bgr8;
   s.first.reset(new ImagePreimage{s.clean,image.owner,grant,root,
    {patch.saved,{ImagePlaneKind::Clean,format,full.width,full.height,row,0,packed},
     {next_image_allocation_identity(),full.width,full.height,0}}});
   s.retained_root.store(s.first);
  } else patch={damage,area,image.address+crop->offset,s.storage->device->data()+s.used-padded,root.shape.row_bytes,s.used};
  const auto access=image.lease.TrySubmitDeferred();
  if (!access) {s.Rollback(false); return false;}
  if (access->address!=image.address) throw std::invalid_argument("image edit does not match the exact source address");
  if (source_ready) s.stream->AwaitEvent(source_ready);
  s.Transfer(patch,false,patch.coverage);
  s.status=Snapshot::Pending;
  return true;
 } catch (...) { s.Fail(false); }
}
bool ImagePixelHistory::Finish(DmaImageRead& image,const Draw& draw,std::stop_token cancel) {
 auto& s=*state_;
 if (s.active!=&image || s.status!=Snapshot::Pending) throw std::logic_error("image edit has no pending snapshot");
 auto& patch=s.patches[s.count];
 bool dirty=false;
 try {
  // A failed backup can never be followed by a destructive submission.
  s.Settle();
  if (s.writing_clean) {
   s.clean->lease=s.clean->lease.PublishAndRead({.original=true,.visible=true,.valid_payload=true,.provenance=s.first->original.ticket});
   s.writing_clean=false;
  }
  if (s.cancel || cancel.stop_requested()) {
   s.Rollback(false);
   s.status=s.count?Snapshot::Ready:Snapshot::Unavailable;
   return false;
  }
  if (!draw) throw std::invalid_argument("missing image edit operation");
  dirty=true;
  s.RestoreClean(patch.coverage);
  const auto draw_area=s.count ? patch.coverage : patch.damage;
  const auto address=patch.source+(draw_area.y-patch.coverage.y)*patch.pitch+(draw_area.x-patch.coverage.x)*3U;
  const ImagePlaneView target{address,{ImagePlaneKind::Clean,s.first->saved.descriptor.format,draw_area.width,draw_area.height,patch.pitch},
   {image.lease.grant().ticket.generation,draw_area.width,draw_area.height,image.lease.grant().ticket.epoch}};
  if (s.probe.record) {
   const auto pixels=std::uint64_t{draw_area.width}*draw_area.height;
   s.timer.Begin(s.probe,ImagePixelTransfer::InPlace,7*pixels,3*pixels,s.stream->native_handle(),
    s.clean->lease.grant().request.padded_bytes,static_cast<std::uint32_t>(s.secondary.load()));
  }
  if (s.observe) s.observe(ImagePixelTransfer::InPlace,draw_area.width*3UL,draw_area.height,s.stream->native_handle(),true);
  draw(target,s.stream->native_handle());
  if (s.observe) s.observe(ImagePixelTransfer::InPlace,draw_area.width*3UL,draw_area.height,s.stream->native_handle(),false);
  if (s.probe.record) s.timer.End(s.stream->native_handle());
  s.Settle();
  if (cancel.stop_requested()) {
   s.Rollback(true);
   s.status=s.count?Snapshot::Ready:Snapshot::Unavailable;
   return false;
  }
  image.lease=image.lease.PublishAndRead({.original=true,.visible=true,.valid_payload=true,.presentation_only=true,.provenance=s.first->original.ticket,.clean=s.clean->lease.grant().ticket});
  s.expected=image.lease.grant().ticket;
  s.used+=s.count ? draw_area.width*3UL*draw_area.height : s.clean->lease.grant().request.padded_bytes;
  ++s.count;
  s.active=nullptr;
  s.status=Snapshot::Ready;
  return true;
 } catch (...) { s.Fail(dirty); }
}
bool ImagePixelHistory::Undo(DmaImageRead& image) {
 auto& s=*state_;
 if (s.active) {
  if (s.active!=&image || s.status!=Snapshot::Pending) return false;
  s.cancel=true;
  return true;
 }
 if (!s.count || !image || !image.owner->current_context() || image.lease.grant().ticket!=s.expected ||
    s.terminal || !image.lease.TryEdit()) return false;
 s.active=&image;
 try {
  const auto& patch=s.patches[s.count-1];
  // Restoration has no asynchronous handoff. The retained owner settles
  // this stream before returning the ticket even when callbacks are full.
  const auto access=image.lease.Submit();
  if (access.address!=image.address) throw std::invalid_argument("undo source address changed");
  s.Transfer(patch,true,patch.coverage);
  s.Settle();
  image.lease=image.lease.PublishAndRead({.original=true,.visible=true,.valid_payload=true,.presentation_only=s.count>1,.provenance=s.first->original.ticket,.clean=s.count>1 ? s.clean->lease.grant().ticket : DmaTicket{}});
  s.expected=image.lease.grant().ticket;
  s.used=patch.offset;
  --s.count;
  if (!s.count) {s.borrowed=s.first;s.first.reset();s.clean.reset();}
  s.active=nullptr;
  s.status=s.count?Snapshot::Ready:Snapshot::Unavailable;
  return true;
 } catch (...) { s.Poison(); throw; }
}
DeviceDmaPool* ImageSourceBinding::pool() const noexcept {
 return read ? read->owner : preimage ? preimage->pool : nullptr;
}
std::uint32_t ImageSourceBinding::extent_bytes() const noexcept {
 return read ? read->lease.grant().request.key.useful_bytes : preimage ? preimage->original.request.key.useful_bytes : 0;
}
ImagePlaneView ImageSourceBinding::clean() const noexcept {
 if (preimage) {
  const auto& old=preimage->crop;
  if (!view.fits(extent_bytes())) return {};
  if (read || !convert || !preimage->storage || !pool() || !preimage->saved.valid() ||
      view.shape.origin_x<old.shape.origin_x || view.shape.origin_y<old.shape.origin_y) return {};
  const ImageRegion relative{view.shape.origin_x-old.shape.origin_x,view.shape.origin_y-old.shape.origin_y,view.shape.width,view.shape.height};
  if (old.crop(relative,extent_bytes())!=view) return {};
  auto result=preimage->saved;
  const auto delta=relative.y*result.descriptor.pitch_bytes+relative.x*3U;
  result.data+=delta;
  if (result.descriptor.available_bytes) result.descriptor.available_bytes-=delta;
  result.descriptor.requested_order=requested_order;
  result.descriptor.width=relative.width;
  result.descriptor.height=relative.height;
  return result;
 }
 if (!read || !*read || !convert) return {};
 const auto& grant=read->lease.grant();
 const auto& root=grant.request.view;
 const auto& shape=view.shape;
 if (shape.origin_x<root.shape.origin_x || shape.origin_y<root.shape.origin_y || shape.element!=SourceElement::U8 ||
    (shape.layout!=SourceLayout::Packed && shape.layout!=SourceLayout::Planar)) return {};
 const auto expected=root.crop({shape.origin_x-root.shape.origin_x,shape.origin_y-root.shape.origin_y,shape.width,shape.height},grant.request.key.useful_bytes);
 if (!expected || *expected!=view) return {};
 const auto format=shape.layout==SourceLayout::Packed ? (shape.channels==SourceChannels::Bgr ? ImageFormat::Bgr8 : ImageFormat::Rgb8) :
  (shape.channels==SourceChannels::Bgr ? ImageFormat::PlanarBgr : ImageFormat::PlanarRgb);
 return {read->address+view.offset,{ImagePlaneKind::Clean,format,shape.width,shape.height,shape.row_bytes,shape.plane_bytes,view.bytes,requested_order},
  {grant.ticket.generation,shape.width,shape.height,grant.ticket.epoch}};
}
bool ImageSourceBinding::valid() const noexcept {
 const auto pixels=clean();
 if (!pixels.valid()) return false;
 if (!layer) return !semantic.data;
 return semantic.valid() && semantic.data!=pixels.data && semantic.descriptor.kind==ImagePlaneKind::Semantic &&
  semantic.descriptor.width==pixels.descriptor.width && semantic.descriptor.height==pixels.descriptor.height;
}
struct ImageBuffer::State final {
 explicit State(DeviceContext selected) : context(std::move(selected)) {
  completion = context.state_->backend->CreateEvent(context.state_->owned.handle);
  if (completion == 0U) throw std::runtime_error("image completion event creation returned no event");
 }
 ~State() {
  std::unique_lock lock(access);
  if (plane.data != 0U && !external_storage && !source.typed()) context.state_->backend->FreePlane(context.state_->owned.handle, plane.data);
  if (reusable_plane.data != 0U) context.state_->backend->FreePlane(context.state_->owned.handle, reusable_plane.data);
  staging_owner.reset();
  context.state_->backend->DestroyEvent(context.state_->owned.handle, completion);
 }
 [[nodiscard]] std::uint64_t BeginWrite() {
  if (unsettled_source) throw std::runtime_error("image receiver retains an unsettled source");
  if (revision == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("image revision exhausted");
  const auto next = revision + 1U;
  revision = 0U;
  return next;
 }
 void Bind(ImagePlaneView image,ImageSourceBinding read={},std::shared_ptr<void> layer={}) {
  if (unavailable.load(std::memory_order_acquire) || !image.valid() || (!read.typed() && !layer)) throw std::runtime_error("invalid external image plane");
  if (plane.data && !source.typed() && !external_storage) context.state_->backend->FreePlane(context.state_->owned.handle,plane.data);
  source=std::move(read);
  external_storage=std::move(layer);
  borrowed=true;
  image.allocation.owner=allocation_owner;
  plane=image;
  capacity_width=image.descriptor.width;
  capacity_height=image.descriptor.height;
  external_bytes=external_storage ? image.descriptor.pitch_bytes*capacity_height : 0;
 }
 void ReleaseBorrowed() noexcept {
  if (borrowed) {
   plane={};
   source={};
   external_storage.reset();
   borrowed=false;
   external_bytes=capacity_width=capacity_height=0;
  }
 }
 void EnsurePlane(const ImagePlaneKind kind, const std::uint32_t width, const std::uint32_t height) {
  if (unavailable.load(std::memory_order_acquire)) throw std::runtime_error("image storage is quarantined");
  ReleaseBorrowed();
  source={};
  if (plane.data != 0U && capacity_width >= width && capacity_height >= height && plane.descriptor.kind == kind) {
   plane.descriptor.width = width;
   plane.descriptor.height = height;
   return;
  }
  const std::uint32_t next_width = std::max(capacity_width, width);
  const std::uint32_t next_height = std::max(capacity_height, height);
  const auto identity = next_image_allocation_identity();
  ImagePlaneView candidate = context.state_->backend->AllocatePlane(context.state_->owned.handle, kind, next_width, next_height);
  if (!candidate.valid()) throw std::runtime_error("image plane allocation returned an invalid plane");
  candidate.allocation = {identity, next_width, next_height, allocation_owner};
  if (plane.data != 0U && !external_storage) context.state_->backend->FreePlane(context.state_->owned.handle, plane.data);
  external_storage.reset();
  external_bytes = 0U;
  plane = candidate;
  capacity_width = next_width;
  capacity_height = next_height;
  plane.descriptor.width = width;
  plane.descriptor.height = height;
 }
 void EnsureStaging(const std::size_t bytes) {
  if (staging_bytes >= bytes) return;
  const auto* execution = context.execution();
  auto candidate = context.state_->backend->AllocatePinned(context.state_->owned.handle, execution ? &execution->placement : nullptr, bytes);
  if (candidate == nullptr) throw std::runtime_error("pinned staging allocation returned no memory");
  staging_owner.reset();
  staging_owner = std::move(candidate);
  staging = staging_owner.get();
  staging_bytes = bytes;
 }
 DeviceContext context;
 const std::uint64_t allocation_owner = next_image_allocation_identity();
 mutable std::shared_mutex access;
 std::atomic_bool unavailable{false};
 ImagePlaneView plane{};
 ImagePlaneView reusable_plane{};
 ImageSourceBinding source{};
 bool borrowed{};
 std::shared_ptr<void> external_storage;
 std::shared_ptr<void> unsettled_external_storage;
 std::size_t external_bytes = 0U;
 std::shared_ptr<void> staging_owner;
 void* staging = nullptr;
 std::size_t staging_bytes = 0U;
 std::uint32_t capacity_width = 0U;
 std::uint32_t capacity_height = 0U;
 std::uintptr_t completion = 0U;
 std::uint64_t revision = 0U;
 std::optional<BorrowedImageReadView> unsettled_source;
};
struct BorrowedImageReadView::Lease final {
 explicit Lease(std::shared_ptr<ImageBuffer::State> owner, const std::uintptr_t product_completion = 0U, std::shared_ptr<void> shared_product_lease = {}, const std::uint64_t product_generation = 0U,
  std::shared_lock<std::shared_mutex>* shared_product_lock = nullptr, std::shared_ptr<const std::function<void()>> availability_callback = {}, bool nonblocking = false)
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
 ~Lease() {
  if (lock.owns_lock()) {
   lock.unlock();
   state.reset();
  }
 }
 std::shared_ptr<ImageBuffer::State> state;
 std::uintptr_t completion = 0U;
 std::shared_ptr<void> product_lease;
 std::shared_lock<std::shared_mutex>* product_lock = nullptr;
 std::shared_lock<std::shared_mutex> lock;
 std::uint64_t revision = 0U;
 std::shared_ptr<const std::function<void()>> availability;
};
BorrowedImageReadView::BorrowedImageReadView() noexcept = default;
BorrowedImageReadView::~BorrowedImageReadView() = default;
BorrowedImageReadView::BorrowedImageReadView(std::unique_ptr<Lease> lease) noexcept : lease_(std::move(lease)) {}
BorrowedImageReadView::BorrowedImageReadView(BorrowedImageReadView&&) noexcept = default;
BorrowedImageReadView& BorrowedImageReadView::operator=(BorrowedImageReadView&&) noexcept = default;
bool BorrowedImageReadView::valid() const noexcept { return lease_ && !lease_->state->unavailable.load(std::memory_order_acquire) && lease_->state->plane.valid() && lease_->revision != 0U; }
int BorrowedImageReadView::device() const noexcept { return valid() ? lease_->state->context.device() : -1; }
bool BorrowedImageReadView::UsesContext(const DeviceContext& context) const noexcept { return valid() && lease_->state->context == context; }
DeviceContext BorrowedImageReadView::context() const {
 if (!valid()) throw std::invalid_argument("image read context is unavailable");
 return lease_->state->context;
}
std::uint64_t BorrowedImageReadView::revision() const noexcept { return valid() ? lease_->revision : 0U; }
ImagePlaneView BorrowedImageReadView::plane() const noexcept { return valid() ? lease_->state->plane : ImagePlaneView{}; }
const ImageSourceBinding* BorrowedImageReadView::source() const noexcept {
 return valid() && lease_->state->source.typed() ? &lease_->state->source : nullptr;
}
const ImageSourceBinding& BorrowedImageReadView::binding() const {
 if (!valid()) throw std::invalid_argument("image binding expired");
 return lease_->state->source;
}
void BorrowedImageReadView::Quarantine() noexcept {
 if (auto* binding=source()) binding->pool()->Quarantine();
 if (!lease_) return;
 lease_->state->unavailable.store(true, std::memory_order_release);
 if (lease_->lock.owns_lock()) lease_->lock.unlock();
 if (lease_->product_lock && lease_->product_lock->owns_lock()) lease_->product_lock->unlock();
 if (lease_->availability) {
  try {
   (*lease_->availability)();
  } catch (...) {}
 }
}
ImageBuffer::ImageBuffer(DeviceContext context) : state_(std::make_shared<State>(std::move(context))) {}
ImageBuffer::~ImageBuffer() {
 if (!state_) return;
 std::unique_lock retirement(state_->access);
}
ImageBuffer::ImageBuffer(ImageBuffer&&) noexcept = default;
ImageBuffer& ImageBuffer::operator=(ImageBuffer&& other) noexcept {
 if (this != &other) {
  auto retired = std::move(state_);
  if (retired) { std::unique_lock retirement(retired->access); }
  state_ = std::move(other.state_);
 }
 return *this;
}
void ImageBuffer::Write(ImageStream& stream, const ImagePlaneKind kind, const std::uint32_t width, const std::uint32_t height, const std::function<void(ImagePlaneView, std::uintptr_t)>& submit) {
 if (width == 0U || height == 0U || !submit) throw std::invalid_argument("image write request is invalid");
 if (stream.context_.state_ != state_->context.state_) throw std::invalid_argument("image stream does not belong to the buffer context");
 std::unique_lock lock(state_->access);
 const auto next_revision = state_->BeginWrite();
 state_->EnsurePlane(kind, width, height);
 submit(state_->plane, stream.stream_);
 state_->context.state_->backend->RecordEvent(state_->context.state_->owned.handle, stream.stream_, state_->completion);
 state_->revision = next_revision;
}
ImageCopyPath ImageBuffer::CopyFrom(ImageStream& stream, BorrowedImageReadView source) {
 if (!source.valid()) throw std::invalid_argument("borrowed source image is unavailable");
 if (source.lease_->state == state_) throw std::invalid_argument("an image buffer cannot copy from itself");
 if (stream.context_.state_ != state_->context.state_) throw std::invalid_argument("image stream does not belong to the receiver context");
 if (state_->context.state_->backend != source.lease_->state->context.state_->backend) throw std::invalid_argument("source and receiver use different image backends");
 std::unique_lock lock(state_->access);
 const auto next_revision = state_->BeginWrite();
 const ImagePlaneView source_plane = source.plane();
 state_->EnsurePlane(source_plane.descriptor.kind, source_plane.descriptor.width, source_plane.descriptor.height);
 auto& backend = *state_->context.state_->backend;
 bool reads_submitted = false;
 bool receiver_completed = false;
 try {
  const int receiver_device = state_->context.device();
  const int source_device = source.device();
  ImageCopyPath path = ImageCopyPath::SameDevice;
  const bool same_device = receiver_device == source_device;
  if (const auto* binding=source.source()) {
   if (!same_device || !binding->valid() || !binding->pool()->current_context())
    throw std::runtime_error("typed image consumer requires the admitted local context");
   backend.WaitEvent(state_->context.state_->owned.handle,stream.stream_,source.lease_->completion);
   reads_submitted=true;
   binding->convert(source_plane,state_->plane,stream.stream_);
   path=ImageCopyPath::Conversion;
  } else if (same_device || backend.CanAccessPeer(receiver_device, source_device)) {
   backend.WaitEvent(state_->context.state_->owned.handle, stream.stream_, source.lease_->completion);
   reads_submitted = true;
   if (same_device) {
    backend.CopySameDevice(state_->context.state_->owned.handle, stream.stream_, state_->plane, source.lease_->state->context.state_->owned.handle, source_plane);
   } else {
    backend.CopyPeer(state_->context.state_->owned.handle, stream.stream_, receiver_device, state_->plane, source.lease_->state->context.state_->owned.handle, source_device, source_plane);
    path = ImageCopyPath::Peer;
   }
  } else {
   const std::size_t row_bytes = source_plane.descriptor.row_bytes();
   if (source_plane.descriptor.height > std::numeric_limits<std::size_t>::max() / row_bytes) throw std::overflow_error("staged image byte size exceeds addressable memory");
   state_->EnsureStaging(row_bytes * source_plane.descriptor.height);
   LogStaging(state_->context, source_device, row_bytes * source_plane.descriptor.height);
   source.lease_->state->context.state_->backend->SynchronizeEvent(source.lease_->state->context.state_->owned.handle, source.lease_->completion);
   reads_submitted = true;
   backend.CopyDeviceToHost(source.lease_->state->context.state_->owned.handle, source_plane, state_->staging, row_bytes);
   backend.CopyHostToDevice(state_->context.state_->owned.handle, stream.stream_, state_->staging, row_bytes, state_->plane);
   path = ImageCopyPath::PinnedStaging;
  }
  backend.RecordEvent(state_->context.state_->owned.handle, stream.stream_, state_->completion);
  SettleReceiver(stream, receiver_completed);
  state_->revision = next_revision;
  return path;
 } catch (...) {
  if (reads_submitted && !receiver_completed) {
   const auto settled = RetainUnsettledRead(stream, source, state_->unsettled_source);
   receiver_completed = settled.completion_reached;
   if (!receiver_completed || settled.failure) {
    LogCopyFailure(state_->context, "scalar", receiver_completed);
    ThrowExecutionFailure(settled, std::current_exception());
   }
  }
  LogCopyFailure(state_->context, "scalar", !reads_submitted || receiver_completed);
  throw;
 }
}
BorrowedImageReadView ImageBuffer::Borrow() const {
 auto lease = std::make_unique<BorrowedImageReadView::Lease>(state_);
 if (lease->state->unavailable.load(std::memory_order_acquire) || !lease->state->plane.valid() || lease->state->revision == 0U) return {};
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
void ImageProductRetirement::SetRetirementSink(std::shared_ptr<const std::function<void()>> sink) noexcept {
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
  if (retired_ && (live_ == 0U || unsafe_)) sink = sink_;
 }
 if (sink) {
  try {
   (*sink)();
  } catch (...) {}
 }
}
struct ImageProductBuffer::State final {
 // One reusable execution owner per editing product slot. It retains its
 // context until shutdown AND the last independent physical read.
 struct EditCompletion {
  enum class Phase {Idle, Draw, Display, Restore, Closed};
  DeviceContext context;
  std::shared_ptr<ImageProductRetirement> retirement;
  std::shared_ptr<const std::function<void()>> wake;
  std::shared_ptr<DmaImageRead> reader;
  std::shared_ptr<State> owner;
  ImagePixelHistory history;
  ImagePlaneView semantic;
  decltype(ImageSourceBinding::compose) compose{};
  std::stop_source cancel;
  std::atomic<Phase> phase{Phase::Idle};
  std::atomic_bool closing{};
  TerminalCudaRetirementOwner terminal{1};
  TerminalCudaRetirementLease unsafe=ReserveTerminalCudaLease(terminal);
  std::exception_ptr failure;
  bool committed{};
  explicit EditCompletion(DeviceContext selected,std::shared_ptr<ImageProductRetirement> products)
   :context(std::move(selected)),retirement(std::move(products)),history(context,kDmaSlotBytes) {}
  void Signal(Phase next) noexcept {
   phase.store(next,std::memory_order_release);
   phase.notify_all();
  }
  void Wake() noexcept {
   try { if (wake) (*wake)(); } catch (...) {}
  }
  void Close() noexcept {
   closing.store(true);
   auto idle=Phase::Idle;
   if (phase.compare_exchange_strong(idle,Phase::Closed)) phase.notify_all();
  }
  void Run() noexcept {
   for (;;) {
    const auto current=phase.load(std::memory_order_acquire);
    if (current==Phase::Closed) return;
    if (current==Phase::Idle || current==Phase::Display) {
     phase.wait(current,std::memory_order_acquire);
     continue;
    }
    if (current==Phase::Draw) {
     try {
      context.Bind();
      committed=history.Finish(*reader,[this](ImagePlaneView target,std::uintptr_t stream) {
       compose(target,semantic,target,stream);
      },cancel.get_token());
     } catch (...) {
      failure=std::current_exception();
      if (history.status()==ImagePixelHistory::Snapshot::Pending) {
       reader->lease.Quarantine();
       // Retain the pending source together with the stream if context binding failed.
       std::move(unsafe).Install(TerminalCudaCustody::Share(std::shared_ptr{owner}),cudaErrorUnknown);
      }
     }
     Signal(Phase::Display);
     Wake();
     owner.reset();
     continue;
    }
    ImageStreamSettlement result{.completion_reached=true};
    try {
     if (committed) {
      context.Bind();
      auto& pool=*reader->owner;
      for (;;) {
       const auto observed=pool.progress();
       if (history.Undo(*reader)) break;
       if (!pool.available() || !pool.WaitProgress(observed)) throw std::runtime_error("image restoration lost physical source custody");
      }
     }
    } catch (...) {
     result={.completion_reached=false,.failure=std::current_exception()};
     reader->lease.Quarantine();
    }
    if (failure && history.status()==ImagePixelHistory::Snapshot::Pending) {
     result={.completion_reached=false,.failure=failure};
    } else reader.reset();
    if (retirement) retirement->Released(result);
    if (!result.completion_reached) {
     failure=result.failure;
     Signal(Phase::Closed);
     Wake();
     return;
    }
    Wake();
    Signal(Phase::Idle);
    if (closing.load()) Close();
   }
  }
 };
 struct DisplayEdit {
  std::shared_ptr<EditCompletion> completion;
  bool started{};
  explicit DisplayEdit(std::shared_ptr<EditCompletion> value):completion(std::move(value)) {}
  ~DisplayEdit() noexcept {
   if (started) completion->Signal(EditCompletion::Phase::Restore);
  }
 };
 State(DeviceContext selected, const ImageProductLayout selected_layout, std::shared_ptr<ImageProductRetirement> retirement)
     : context_(std::move(selected)), layout_(selected_layout), plane_count_(selected_layout == ImageProductLayout::CleanAndSemantic ? 2U : 1U), retirement_(std::move(retirement)) {
  planes_[0U] = std::make_unique<ImageBuffer>(context_);
  if (plane_count_ == 2U) planes_[1U] = std::make_unique<ImageBuffer>(context_);
  completion_ = context_.state_->backend->CreateEvent(context_.state_->owned.handle);
  if (completion_ == 0U) throw std::runtime_error("image product completion event creation returned no event");
  if (retirement_) retirement_->Acquire();
 }
 ~State() {
  ImageStreamSettlement settled{.completion_reached = true};
  std::array workspaces{std::move(workspace_), std::move(raw_workspace_), std::move(workspace_reserved_)};
  std::array<ImageWorkspace::Retirement, 3U> observations;
  const auto owner = planes_[0U]->state_->allocation_owner;
  for (std::size_t index = 0U; index < workspaces.size(); ++index) {
   auto& workspace = workspaces[index];
   if (!workspace) continue;
   for (std::size_t next = index + 1U; next < workspaces.size(); ++next)
    if (workspaces[next] == workspace) workspaces[next].reset();
   observations[index] = workspace->ObserveRetirement();
   const auto result = workspace->Settle();
   settled.completion_reached = settled.completion_reached && result.completion_reached;
   settled.failure = combine_image_failures(settled.failure, result.failure);
   workspace->Detach(owner);
  }
  for (auto& workspace:workspaces)
   if (workspace && display_.read) workspace->RetireSample({owner,generation_});
  if (edit_) edit_->Close();
  pending_edit_.reset();
  display_={};
  for (auto& plane : planes_) plane.reset();
  context_.state_->backend->DestroyEvent(context_.state_->owned.handle, completion_);
  for (auto& workspace : workspaces) workspace.reset();
  for (const auto& observation : observations) {
   const auto result = observation.TakeResult();
   if (!result.complete || !result.claimed) continue;
   settled.completion_reached = settled.completion_reached && result.settlement.completion_reached;
   settled.failure = combine_image_failures(settled.failure, result.settlement.failure);
  }
  if (retirement_) retirement_->Released(settled);
 }
 void ReplaceWorkspace(std::shared_ptr<ImageWorkspace>& slot, std::shared_ptr<ImageWorkspace> replacement = {}) {
  auto prior = std::exchange(slot, std::move(replacement));
  if (prior && prior != workspace_ && prior != raw_workspace_ && prior != workspace_reserved_) prior->Detach(planes_[0U]->state_->allocation_owner);
 }
 void DetachDisplay(ImageStream& stream, const std::shared_ptr<ImageWorkspace>& workspace) {
  const auto locks = LockPlanes();
  auto& raw = *planes_[0U]->state_;
  if (raw.external_storage == workspace) {
   const auto prior = raw.plane;
   auto next = raw.reusable_plane;
   const bool reused = next.valid() && next.allocation.width >= raw.capacity_width && next.allocation.height >= raw.capacity_height;
   if (!reused) next = context_.state_->backend->AllocatePlane(context_.state_->owned.handle, prior.descriptor.kind, raw.capacity_width, raw.capacity_height);
   if (!next.valid()) throw std::runtime_error("detached raw product allocation is invalid");
   next.descriptor.width = prior.descriptor.width;
   next.descriptor.height = prior.descriptor.height;
   if (!reused) next.allocation = {next_image_allocation_identity(), raw.capacity_width, raw.capacity_height, raw.allocation_owner};
   try {
    context_.state_->backend->CopySameDevice(context_.state_->owned.handle, stream.native_handle(), next, context_.state_->owned.handle, prior);
    stream.Synchronize();
   } catch (...) {
    const auto failure = std::current_exception();
    const auto settled = stream.Settle();
    if (!settled.completion_reached) {
     raw.unsettled_external_storage = std::move(raw.external_storage);
     raw.plane = next;
     if (reused) raw.reusable_plane = {};
     raw.external_bytes = 0U;
     raw.unavailable.store(true, std::memory_order_release);
    } else if (!reused) {
     context_.state_->backend->FreePlane(context_.state_->owned.handle, next.data);
    }
    stream.RethrowAfterSettlement(failure);
   }
   raw.plane = next;
   if (!reused && raw.reusable_plane.data != 0U) context_.state_->backend->FreePlane(context_.state_->owned.handle, raw.reusable_plane.data);
   raw.reusable_plane = {};
   raw.capacity_width = next.allocation.width;
   raw.capacity_height = next.allocation.height;
   raw.external_storage.reset();
   raw.external_bytes = 0U;
  }
  workspace->Detach(raw.allocation_owner);
  if (raw_workspace_ == workspace) raw_workspace_.reset();
  if (workspace_ == workspace) {
   workspace_.reset();
   finalize_ = {};
  }
 }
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
  if (unsettled_source_) throw std::runtime_error("image product retains an unsettled source");
  if (generation_sequence_ == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("image product generation exhausted");
  if (!ReservePhysicalWork()) throw std::runtime_error("image product workspace is acquired");
  // Raw producer callbacks receive the allocation and pitch. Their writes
  // need not preserve any previously copied texel outside the logical image.
  if (raw_workspace_) raw_workspace_->InvalidatePadding();
  if (workspace_) {
   workspace_->InvalidateWrite();
   if (workspace_reserved_ != workspace_) workspace_reserved_->InvalidateWrite();
  }
  generation_ = 0U;
  edit_refusal_={};
  // Detached workspaces and their physical aliases share DisplayEdit.
  // The last return restores the exact source, even after slot reuse.
  private_read_.reset();
  discard_requested_.store(false);
  display_={};
  retire_edit_.store(false,std::memory_order_release);
  return generation_sequence_ + 1U;
 }
 void AwaitReceiverReads() const noexcept {
  auto readers = receiver_reads_.load(std::memory_order_acquire);
  while (readers != 0U) {
   receiver_reads_.wait(readers, std::memory_order_acquire);
   readers = receiver_reads_.load(std::memory_order_acquire);
  }
 }
 bool ReservePhysicalWork() {
  if (workspace_reserved_) return true;
  if (raw_workspace_ && planes_[0U]->state_->external_storage != raw_workspace_) ReplaceWorkspace(raw_workspace_);
  const auto first = raw_workspace_ ? raw_workspace_ : workspace_;
  if (!first) return true;
  if (!first->ReserveWrite()) return false;
  if (workspace_ && workspace_ != first && !workspace_->ReserveWrite()) {
   first->CancelWrite();
   return false;
  }
  workspace_reserved_ = first;
  return true;
 }
 [[nodiscard]] std::array<std::unique_lock<std::shared_mutex>, 2U> LockPlanes() {
  std::array<std::unique_lock<std::shared_mutex>, 2U> locks;
  for (std::size_t index = 0U; index != plane_count_; ++index) {
   locks[index] = std::unique_lock{planes_[index]->state_->access};
   if (planes_[index]->state_->unavailable.load(std::memory_order_acquire)) throw std::runtime_error("image product storage is quarantined");
  }
  return locks;
 }
 DeviceContext context_;
 std::shared_ptr<ImageWorkspace> workspace_;
 std::shared_ptr<ImageWorkspace> workspace_reserved_;
 std::shared_ptr<ImageWorkspace> raw_workspace_;
 ImageWorkspaceFinalize finalize_;
 ImageWorkspaceDamage damage_;
 std::atomic_bool edit_pending_{};
 std::shared_ptr<DmaImageRead> private_read_;
 ImageSourceBinding display_;
 std::shared_ptr<EditCompletion> edit_;
 std::shared_ptr<DisplayEdit> pending_edit_;
 bool cancelling_edit_{},candidate_edit_{};
 std::exception_ptr edit_refusal_;
 std::atomic_bool discard_requested_{};
 std::atomic_bool retire_edit_{};
 ImageProductLayout layout_;
 std::array<std::unique_ptr<ImageBuffer>, 2U> planes_{};
 std::size_t plane_count_;
 std::shared_ptr<ImageProductRetirement> retirement_;
 std::uintptr_t completion_ = 0U;
 mutable std::shared_mutex transaction_;
 std::atomic<std::uint32_t> receiver_reads_{0U};
 std::uint64_t generation_ = 0U;
 std::uint64_t generation_sequence_ = 0U;
 std::optional<BorrowedImageProductReadView> unsettled_source_;
 std::shared_ptr<const std::function<void()>> availability_sink_;
};
struct BorrowedImageProductReadView::Lease final {
 explicit Lease(std::shared_ptr<ImageProductBuffer::State> owner) : product(std::move(owner)), lock(product->transaction_), generation(product->generation_) {}
 Lease(std::shared_ptr<ImageProductBuffer::State> owner, std::shared_lock<std::shared_mutex> acquired) : product(std::move(owner)), lock(std::move(acquired)), generation(product->generation_) {}
 ~Lease() {
  if (completion_access || !lock.owns_lock()) return;
  const auto availability = product->availability_sink_;
  if (lock.owns_lock()) lock.unlock();
  product.reset();
  if (availability) {
   try {
    (*availability)();
   } catch (...) {}
  }
 }
 // CLEANUP-IGNORE: Product leases lock a transaction; plane leases lock individual buffer storage and retain
 // completion facts.
 std::shared_ptr<ImageProductBuffer::State> product;
 std::shared_lock<std::shared_mutex> lock;
 std::uint64_t generation = 0U;
 bool completion_access = false;
};
void ImageStream::Await(const BorrowedImageProductReadView& source) {
 if (!source.valid()) throw std::invalid_argument("cannot await an invalid image product");
 const auto& product = *source.lease_->product;
 if (context_.state_->backend != product.context_.state_->backend) throw std::invalid_argument("source and receiver use different image backends");
 context_.state_->backend->WaitEvent(context_.state_->owned.handle, stream_, product.completion_);
}
// CLEANUP-IGNORE: Product read special members retain a shared transaction lease; scalar reads own one plane lease.
BorrowedImageProductReadView::BorrowedImageProductReadView() noexcept = default;
BorrowedImageProductReadView::~BorrowedImageProductReadView() = default;
BorrowedImageProductReadView::BorrowedImageProductReadView(std::shared_ptr<Lease> lease) noexcept : lease_(std::move(lease)) {}
BorrowedImageProductReadView::BorrowedImageProductReadView(BorrowedImageProductReadView&&) noexcept = default;
BorrowedImageProductReadView& BorrowedImageProductReadView::operator=(BorrowedImageProductReadView&&) noexcept = default;
bool BorrowedImageProductReadView::valid() const noexcept {
 if (!lease_ || lease_->completion_access || lease_->generation == 0U || count_ == 0U) return false;
 for (std::size_t index = 0U; index != count_; ++index)
  if (!planes_[index].valid()) return false;
 return true;
}
std::size_t BorrowedImageProductReadView::plane_count() const noexcept { return count_; }
const BorrowedImageReadView& BorrowedImageProductReadView::plane(const std::size_t index) const {
 if (index >= count_) throw std::out_of_range("image product plane index is invalid");
 return planes_[index];
}
BorrowedImageReadView BorrowedImageProductReadView::TakePlane(const std::size_t index) && {
 if (index >= count_) throw std::out_of_range("image product plane index is invalid");
 return std::move(planes_[index]);
}
void BorrowedImageProductReadView::Quarantine() noexcept {
 for (std::size_t index = 0U; index != count_; ++index) planes_[index].Quarantine();
}
ImageProductReadCompletion::ImageProductReadCompletion(BorrowedImageProductReadView&& source) : source_(std::move(source)) {
 if (!source_.valid()) throw std::invalid_argument("receiver completion requires an intact product borrow");
 auto& lease = *source_.lease_;
 available_ = lease.product->availability_sink_;
 lease.product->receiver_reads_.fetch_add(1U, std::memory_order_acq_rel);
 lease.completion_access = true;
 pending_.store(true, std::memory_order_release);
 // These shared_mutex locks belong to this thread. The callback releases
 // only the counted access established before unlocking them.
 for (std::size_t index = 0U; index != source_.count_; ++index) source_.planes_[index].lease_->lock.unlock();
 lease.lock.unlock();
}
ImageProductReadCompletion::~ImageProductReadCompletion() {
 if (pending()) std::terminate();
}
bool ImageProductReadCompletion::pending() const noexcept { return pending_.load(std::memory_order_acquire); }
void ImageProductReadCompletion::Complete() noexcept {
 if (!pending_.exchange(false, std::memory_order_acq_rel)) return;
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
  } catch (...) {}
 }
}
void ImageProductReadCompletion::Quarantine() noexcept {
 if (!pending_.exchange(false, std::memory_order_acq_rel)) return;
 source_.Quarantine();
 ReleaseAccess();
}
ImageProductBuffer::ImageProductBuffer(DeviceContext context, const ImageProductLayout layout, std::shared_ptr<ImageProductRetirement> retirement)
    : state_(std::make_shared<State>(std::move(context), layout, std::move(retirement))) {}
ImageProductBuffer::~ImageProductBuffer() {
 if (deferred_release_) return;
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
void ImageProductBuffer::Publish(ImageStream& stream, const std::uint32_t width, const std::uint32_t height, ProductSubmit submit) {
 std::uint64_t next_generation = 0U;
 {
  std::shared_lock transaction(state_->transaction_);
  if (state_->generation_sequence_ == std::numeric_limits<std::uint64_t>::max()) throw std::overflow_error("image product generation exhausted");
  next_generation = state_->generation_sequence_ + 1U;
 }
 PublishAs(stream, width, height, next_generation, false, std::move(submit));
}
void ImageProductBuffer::MarkTransparent(std::uint64_t generation) {
 std::unique_lock transaction(state_->transaction_);
 if (!generation || state_->generation_!=generation) throw std::logic_error("transparency proof requires the selected submission");
 auto& plane=*state_->planes_[0U]->state_;
 std::unique_lock access(plane.access);
 plane.source.transparent=true;
}
void ImageProductBuffer::PublishAs(ImageStream& stream, const std::uint32_t width, const std::uint32_t height, const std::uint64_t revision, const bool initialize, ProductSubmit submit,ImageSourceBinding source) {
 if (width == 0U || height == 0U || !submit) throw std::invalid_argument("image product submit is empty");
 if (revision == 0U) throw std::invalid_argument("image product revision is invalid");
 if (stream.context_.state_ != state_->context_.state_) throw std::invalid_argument("image stream does not belong to the product context");
 std::unique_lock transaction(state_->transaction_);
 static_cast<void>(state_->BeginWrite(stream));
 const auto plane_locks = state_->LockPlanes();
 if (source.typed() && (initialize || state_->plane_count_!=2U || !source.valid() || !source.pool()->current_context() ||
     source.view.shape.width!=width || source.view.shape.height!=height))
  throw std::invalid_argument("typed clean plane does not match the retained product");
 if (state_->workspace_ && state_->workspace_->admitted() && state_->plane_count_ == 1U && state_->workspace_->layout().device == state_->context_.device() &&
     width <= state_->workspace_->layout().width && height <= state_->workspace_->layout().height) {
  auto& raw = *state_->planes_[0U]->state_;
  if (raw.external_storage != state_->workspace_) {
   auto destination = state_->workspace_->ProducerPlane(state_->context_, width, height);
   // A late alias cutover preserves the old authoritative plane before
   // releasing it. Already borrowed raw pointers cannot reach this lock.
   if (raw.plane.valid() && !initialize && raw.plane.descriptor.width == width && raw.plane.descriptor.height == height) {
    if (raw.source.typed()) raw.source.convert(raw.plane,destination,stream.native_handle());
    else state_->context_.state_->backend->CopySameDevice(state_->context_.state_->owned.handle, stream.native_handle(), destination, state_->context_.state_->owned.handle, raw.plane);
    stream.Synchronize();
   }
   if (raw.plane.data != 0U && !raw.external_storage && !raw.borrowed) {
    if (raw.reusable_plane.data != 0U) state_->context_.state_->backend->FreePlane(state_->context_.state_->owned.handle, raw.reusable_plane.data);
    raw.reusable_plane = raw.plane;
   }
   raw.source={};
   raw.borrowed=false;
   raw.external_storage = state_->workspace_;
   state_->ReplaceWorkspace(state_->raw_workspace_, state_->workspace_);
   raw.external_bytes = state_->workspace_->allocation_bytes();
   destination.allocation.owner = raw.allocation_owner;
   raw.plane = destination;
   raw.capacity_width = state_->workspace_->layout().width;
   raw.capacity_height = state_->workspace_->layout().height;
  }
 }
 auto& raw_plane=*state_->planes_[0U]->state_;
 if (source.typed()) {
  // Each product owns a physical read independent of every DeviceFrameLease
  // alias. Only the primary reader created here is eligible for promotion.
  if (source.read) {
   auto* pool=source.read->owner;
   auto lease=pool->Acquire(source.read->lease.grant().ticket);
   if (!lease) throw std::runtime_error("retained source ticket expired");
   state_->private_read_=DmaImageRead::Retain<DmaImageRead>(pool,std::move(lease),source.read->address);
   source.read=state_->private_read_;
  }
  if (source.probe.record) source.probe.revision=revision;
  const auto clean=source.clean();
  raw_plane.Bind(clean,std::move(source));
 } else {
  raw_plane.EnsurePlane(ImagePlaneKind::Clean,width,height);
  raw_plane.source=std::move(source);
 }
 ImagePlaneView semantic;
 if (state_->plane_count_ == 2U) {
  if (raw_plane.source.layer) {
   state_->planes_[1U]->state_->Bind(raw_plane.source.semantic,{},std::move(raw_plane.source.layer));
   raw_plane.source.semantic={};
  } else state_->planes_[1U]->state_->EnsurePlane(ImagePlaneKind::Semantic, width, height);
  semantic = state_->planes_[1U]->state_->plane;
 }
 if (initialize) {
  for (std::size_t index = 0U; index != state_->plane_count_; ++index)
   state_->context_.state_->backend->ClearPlane(state_->context_.state_->owned.handle, stream.native_handle(), state_->planes_[index]->state_->plane);
 }
 submit(state_->planes_[0U]->state_->plane, semantic, stream.native_handle());
 state_->context_.state_->backend->RecordEvent(state_->context_.state_->owned.handle, stream.native_handle(), state_->completion_);
 state_->generation_sequence_ = std::max(state_->generation_sequence_, revision);
 state_->generation_ = revision;
}
std::array<ImageCopyPath, 2U> ImageProductBuffer::CopyFrom(ImageStream& stream, BorrowedImageProductReadView source, MissingPlaneSubmit initialize_missing, const bool preserve_clean) {
 return CopyFromAs(stream, std::move(source), std::move(initialize_missing), 0U, preserve_clean);
}
std::array<ImageCopyPath, 2U> ImageProductBuffer::CopyFromAs(ImageStream& stream, BorrowedImageProductReadView source, MissingPlaneSubmit initialize_missing, const std::uint64_t revision,
 const bool preserve_clean, const ImagePlanePreservation preservation, const ImageWorkspaceCoverage* display_coverage) {
 if (!source.valid() || (source.plane_count() < state_->plane_count_ && !initialize_missing)) throw std::invalid_argument("source image product lacks a receiver plane");
 if (source.lease_->product == state_) throw std::invalid_argument("an image product cannot copy from itself");
 if (stream.context_.state_ != state_->context_.state_) throw std::invalid_argument("image stream does not belong to the product context");
 if (state_->context_.state_->backend != source.lease_->product->context_.state_->backend) throw std::invalid_argument("source and receiver use different image backends");
 std::unique_lock transaction(state_->transaction_);
 if (preserve_clean) {
  const auto& retained = state_->planes_[0U]->state_->plane.descriptor;
  const auto& incoming = source.planes_[0U].plane().descriptor;
  if (state_->generation_ == 0U || retained.width != incoming.width || retained.height != incoming.height) throw std::invalid_argument("preserved clean input requires completed matching geometry");
 }
 std::uint64_t next_generation = revision;
 if (revision == 0U)
  next_generation = state_->BeginWrite(stream);
 else
  static_cast<void>(state_->BeginWrite(stream));
 std::array<ImageCopyPath, 2U> paths{};
 const auto plane_locks = state_->LockPlanes();
 auto& backend = *state_->context_.state_->backend;
 const auto& source_product = *source.lease_->product;
 const int receiver_device = state_->context_.device();
 const int source_device = source_product.context_.device();
 if (source.planes_[0].source() && receiver_device!=source_device)
  throw std::runtime_error("typed cross-device image publication unavailable");
 const bool staged = receiver_device != source_device && !backend.CanAccessPeer(receiver_device, source_device);
 if (staged)
  backend.SynchronizeEvent(source_product.context_.state_->owned.handle, source_product.completion_);
 else
  backend.WaitEvent(state_->context_.state_->owned.handle, stream.native_handle(), source_product.completion_);
 // Initialize receiver-only storage before enqueueing any borrowed-source
 // reads, so an initializer exception cannot release a source still in use.
 for (std::size_t index = source.plane_count(); index < state_->plane_count_; ++index) {
  auto& receiver = *state_->planes_[index]->state_;
  const auto& extent = source.planes_[0U].plane().descriptor;
  receiver.EnsurePlane(ImagePlaneKind::Semantic, extent.width, extent.height);
  backend.ClearPlane(state_->context_.state_->owned.handle, stream.native_handle(), receiver.plane);
  initialize_missing(receiver.plane, stream.native_handle());
 }
 bool reads_submitted = false;
 bool receiver_completed = false;
 try {
  const auto copied_planes = preservation == ImagePlanePreservation::Clean ? 1U : std::min(state_->plane_count_, source.plane_count());
  for (std::size_t index = preserve_clean ? 1U : 0U; index < copied_planes; ++index) {
   auto& receiver = *state_->planes_[index]->state_;
   const ImagePlaneView source_plane = source.planes_[index].plane();
   // Clean-only inputs consume the original pitch and exact frame lease.
   // Semantic storage is independent even when the receiver has two planes.
   const auto* binding=source.planes_[index].source();
   if (binding && index==0 && !revision && !display_coverage) {
    if (!binding->valid() || !binding->pool()->current_context())
     throw std::runtime_error("typed clean input cannot access the selected context");
    auto retained=*binding;
    retained.release_observer.reset();
    retained.probe={};
    receiver.Bind(source_plane,std::move(retained));
    paths[index]=ImageCopyPath::Retained;
    continue;
   }
   receiver.EnsurePlane(source_plane.descriptor.kind, source_plane.descriptor.width, source_plane.descriptor.height);
   if (binding) {
    if (!binding->valid() || !binding->pool()->current_context())
     throw std::runtime_error("typed conversion cannot access the selected context");
    reads_submitted=true;
    binding->convert(source_plane,receiver.plane,stream.native_handle());
    paths[index]=ImageCopyPath::Conversion;
    continue;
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
     if (right <= left || bottom <= top) continue;
     const auto crop = [&](ImagePlaneView plane) {
      const auto row = static_cast<std::size_t>(top);
      const auto column = static_cast<std::size_t>(left) * 4U;
      if (row > (std::numeric_limits<std::size_t>::max() - column) / plane.descriptor.pitch_bytes) throw std::overflow_error("display transfer offset exceeds addressable memory");
      const auto offset = row * plane.descriptor.pitch_bytes + column;
      if (offset > std::numeric_limits<CUdeviceptr>::max() - plane.data) throw std::overflow_error("display transfer address exceeds addressable memory");
      plane.data += offset;
      plane.descriptor.width = static_cast<std::uint32_t>(right - left);
      plane.descriptor.height = static_cast<std::uint32_t>(bottom - top);
      return plane;
     };
     copy(crop(receiver.plane), crop(source_plane));
    }
   };
   if (staged) {
    std::size_t bytes = 0U;
    visit([&](const auto&, const ImagePlaneView& plane) {
     const auto row_bytes = plane.descriptor.row_bytes();
     if (plane.descriptor.height > (std::numeric_limits<std::size_t>::max() - bytes) / row_bytes) throw std::overflow_error("staged image byte size exceeds addressable memory");
     bytes += row_bytes * plane.descriptor.height;
    });
    if (bytes != 0U) {
     receiver.EnsureStaging(bytes);
     LogStaging(state_->context_, source_device, bytes);
    }
   }
   std::size_t staging_offset = 0U;
   visit([&](const ImagePlaneView& destination, const ImagePlaneView& input) {
    reads_submitted = true;
    if (receiver_device == source_device) {
     backend.CopySameDevice(state_->context_.state_->owned.handle, stream.native_handle(), destination, source_product.context_.state_->owned.handle, input);
     paths[index] = ImageCopyPath::SameDevice;
    } else if (!staged) {
     backend.CopyPeer(state_->context_.state_->owned.handle, stream.native_handle(), receiver_device, destination, source_product.context_.state_->owned.handle, source_device, input);
     paths[index] = ImageCopyPath::Peer;
    } else {
     const auto row_bytes = input.descriptor.row_bytes();
     auto* staging = static_cast<std::byte*>(receiver.staging) + staging_offset;
     backend.CopyDeviceToHost(source_product.context_.state_->owned.handle, input, staging, row_bytes);
     backend.CopyHostToDevice(state_->context_.state_->owned.handle, stream.native_handle(), staging, row_bytes, destination);
     staging_offset += row_bytes * input.descriptor.height;
     paths[index] = ImageCopyPath::PinnedStaging;
    }
   });
  }
  backend.RecordEvent(state_->context_.state_->owned.handle, stream.native_handle(), state_->completion_);
  SettleReceiver(stream, receiver_completed);
  state_->generation_sequence_ = std::max(state_->generation_sequence_, next_generation);
  state_->generation_ = next_generation;
  return paths;
 } catch (...) {
  if (reads_submitted && !receiver_completed) {
   const auto settled = RetainUnsettledRead(stream, source, state_->unsettled_source_);
   receiver_completed = settled.completion_reached;
   if (!receiver_completed || settled.failure) {
    LogCopyFailure(state_->context_, "product", receiver_completed);
    ThrowExecutionFailure(settled, std::current_exception());
   }
  }
  LogCopyFailure(state_->context_, "product", !reads_submitted || receiver_completed);
  throw;
 }
}
BorrowedImageProductReadView ImageProductBuffer::CopyDisplayFrom(ImageStream& stream, BorrowedImageProductReadView source, const ImageWorkspaceCoverage coverage) {
 static_cast<void>(CopyFromAs(stream, std::move(source), {}, 0U, false, ImagePlanePreservation::All, &coverage));
 return Borrow();
}
BorrowedImageProductReadView ImageProductBuffer::Borrow() const {
 BorrowedImageProductReadView result{std::make_shared<BorrowedImageProductReadView::Lease>(state_)};
 if (state_->pending_edit_) return {};
 result.count_ = state_->plane_count_;
 for (std::size_t index = 0U; index != state_->plane_count_; ++index)
  result.planes_[index] = BorrowedImageReadView{std::make_unique<BorrowedImageReadView::Lease>(
   state_->planes_[index]->state_, state_->completion_, result.lease_, result.lease_->generation, &result.lease_->lock, state_->availability_sink_)};
 if (!result.valid()) return {};
 return result;
}
void ImageProductBuffer::AdoptExternalPlane(std::shared_ptr<void> custody, std::size_t bytes, ImagePlaneView plane) {
 std::unique_lock transaction(state_->transaction_);
 state_->AwaitReceiverReads();
 const auto locks = state_->LockPlanes();
 auto& raw = *state_->planes_[0U]->state_;
 if (state_->plane_count_ != 1U || raw.plane.valid() || !custody || !plane.valid()) throw std::invalid_argument("external plane adoption requires empty clean storage");
 plane.allocation.owner = raw.allocation_owner;
 raw.external_storage = std::move(custody);
 raw.external_bytes = bytes;
 raw.plane = plane;
 raw.capacity_width = plane.allocation.width;
 raw.capacity_height = plane.allocation.height;
}
bool ImageProductBuffer::DetachWorkspace(ImageStream& stream, const std::shared_ptr<ImageWorkspace>& workspace) {
 std::unique_lock transaction(state_->transaction_, std::try_to_lock);
 if (!transaction.owns_lock()) return false;
 if (state_->workspace_ != workspace && state_->raw_workspace_ != workspace) return true;
 if (state_->pending_edit_) {state_->cancelling_edit_=true; state_->edit_->cancel.request_stop(); return false;}
 if (state_->receiver_reads_.load(std::memory_order_acquire) != 0U || state_->workspace_reserved_) return false;
 if (workspace->FinalizationPending()) return false;
 state_->DetachDisplay(stream, workspace);
 return true;
}
bool ImageProductBuffer::ConfigureWorkspace(std::shared_ptr<ImageWorkspace> workspace, ImageWorkspaceFinalize finalize) {
 if (!workspace || !workspace->admitted() || !finalize) throw std::invalid_argument("workspace configuration is incomplete");
 std::unique_lock transaction(state_->transaction_, std::try_to_lock);
 if (!transaction.owns_lock() || state_->receiver_reads_.load(std::memory_order_acquire) != 0U) return false;
 if (state_->pending_edit_ || (state_->workspace_ && state_->workspace_->FinalizationPending())) return false;
 const bool reserved_replacement = workspace != state_->workspace_ && state_->workspace_reserved_;
 if (reserved_replacement) {
  if (!workspace->ReserveWrite()) return false;
 }
 try {
  workspace->Attach(state_->planes_[0U]->state_->allocation_owner, state_->retirement_);
 } catch (...) {
  if (reserved_replacement) workspace->CancelWrite();
  throw;
 }
 if (reserved_replacement && state_->workspace_ != state_->workspace_reserved_ && state_->workspace_) state_->workspace_->CancelWrite();
 // Retained raw plane custody is unchanged until the next exclusive write.
 state_->ReplaceWorkspace(state_->workspace_, std::move(workspace));
 state_->workspace_->SetAvailabilitySink(state_->availability_sink_);
 state_->finalize_ = std::move(finalize);
 // Dropping the replaced owner can reveal failed physical cleanup even
 // though the new workspace and source execution are healthy.
 state_->workspace_->CheckOwner();
 return true;
}
std::exception_ptr ImageProductBuffer::EditRefusal() const noexcept {return state_->edit_refusal_;}
void ImageProductBuffer::FinalizeWorkspace(ImageWorkspaceCoverage coverage,bool candidate) {
 CompleteWorkspace();
 {
  std::shared_lock transaction(state_->transaction_);
  if (state_->pending_edit_) return;
  state_->damage_.Record({state_->planes_[0U]->state_->allocation_owner, state_->generation_}, coverage);
  if (!state_->workspace_ || state_->workspace_->Contains({state_->planes_[0U]->state_->allocation_owner, state_->generation_})) return;
 }
 if (coverage.full_image) {
  // The transaction excludes new borrows. Binding aliases count against
  // private_read_, while independent leases are excluded by TryEdit.
  std::unique_lock transaction(state_->transaction_,std::try_to_lock);
  if (transaction.owns_lock() && !state_->edit_refusal_ && state_->workspace_ && state_->workspace_->admitted() &&
      state_->workspace_->layout().direct_sampling && state_->private_read_ &&
      state_->private_read_.use_count()==2 &&
      !state_->receiver_reads_.load(std::memory_order_acquire)) {
   const auto locks=state_->LockPlanes();
   auto& raw=*state_->planes_[0]->state_;
   auto& binding=raw.source;
   const auto& layout=state_->workspace_->layout();
   if (binding.read==state_->private_read_ && !binding.transparent && binding.compose && binding.sampleable() &&
       binding.pool()->backing().uuid==layout.device_uuid && binding.view.shape.width<=layout.width && binding.view.shape.height<=layout.height) {
    state_->context_.Bind();
    const auto& shape=binding.view.shape;
    const auto& root=binding.read->lease.grant().request.view.shape;
    const ImageRegion crop{shape.origin_x-root.origin_x,shape.origin_y-root.origin_y,shape.width,shape.height};
    if (!state_->edit_) {
     auto worker=std::make_shared<State::EditCompletion>(state_->context_,state_->retirement_);
     std::thread([worker]{worker->Run();}).detach();
     state_->edit_=std::move(worker);
    }
    auto& work=*state_->edit_;
    if (work.phase.load()==State::EditCompletion::Phase::Idle && work.history.Reset()) {
     auto operation=DmaImageRead::Retain<State::DisplayEdit>(state_->edit_);
     work.cancel=std::stop_source{};
     work.committed=false;
     work.failure={};
     bool started=false;
     try {
      started=work.history.Begin(*state_->private_read_,crop,state_->completion_,binding.observe_transfer,binding.probe);
     } catch (...) {
      if (!work.history.rolled_back()) throw;
      state_->edit_refusal_=std::current_exception();
      if (candidate) return;
     }
     if (started) {
      state_->candidate_edit_=candidate;
      work.reader=state_->private_read_;
      work.semantic=state_->planes_[1]->state_->plane;
      work.compose=binding.compose;
      work.wake=state_->availability_sink_;
      work.owner=state_;
      if (work.retirement) work.retirement->Acquire();
      operation->started=true;
      state_->pending_edit_=std::move(operation);
      state_->edit_pending_.store(true,std::memory_order_release);
      state_->cancelling_edit_=false;
      work.Signal(State::EditCompletion::Phase::Draw);
      return;
     }
    }
   }
  }
 }
 auto source = Borrow();
 if (!source.valid() || !state_->workspace_ || state_->workspace_->Contains({source.plane(0U).plane().allocation.owner, source.plane(0U).revision()})) return;
 const auto extent = source.plane(0U).plane().descriptor;
 if (extent.width > state_->workspace_->layout().width || extent.height > state_->workspace_->layout().height) return;
 coverage = state_->damage_.Since(state_->workspace_->Content(), {source.plane(0U).plane().allocation.owner, source.plane(0U).revision()}, state_->workspace_->identity());
 state_->workspace_->Finalize(std::move(source), coverage, state_->finalize_,state_->display_);
 CancelWorkspaceWrite();
}
void ImageProductBuffer::CompleteEdit(bool wait) {
 if (!state_->edit_pending_.load(std::memory_order_acquire)) return;
 std::unique_lock transaction(state_->transaction_,std::defer_lock);
 if (wait) transaction.lock();
 else if (!transaction.try_lock()) return;
 const auto operation=state_->pending_edit_;
 if (!operation) return;
 auto& work=*operation->completion;
 using Phase=State::EditCompletion::Phase;
 if (wait) work.phase.wait(Phase::Draw,std::memory_order_acquire);
 if (work.phase.load(std::memory_order_acquire)!=Phase::Display) return;
 auto& raw=*state_->planes_[0]->state_;
 auto& binding=raw.source;
 state_->pending_edit_.reset();
 state_->edit_pending_.store(false,std::memory_order_release);
 if (work.failure) {
  if (!work.history.rolled_back() || !work.reader || !work.reader->lease.ready()) std::rethrow_exception(work.failure);
  state_->edit_refusal_=std::exchange(work.failure,{});
  // A previously selected product can still use its immutable clean input.
  // An unpublished candidate must report the refusal before selection.
  const bool fallback=!state_->candidate_edit_ && !state_->cancelling_edit_ && !work.cancel.stop_requested();
  transaction.unlock();
  if (fallback) FinalizeWorkspace();
  return;
 }
 if (!work.committed) return;
 const bool current=!state_->retire_edit_.load(std::memory_order_acquire) && !state_->cancelling_edit_ &&
  state_->workspace_ && state_->workspace_->admitted() && binding.read==work.reader && !work.cancel.stop_requested();
 if (current) {
  state_->display_=binding;
  state_->display_.read={operation,work.reader.get()};
  state_->display_.transparent=true;
 }
 binding.preimage=work.history.Original();
 binding.read.reset();
 raw.plane=binding.clean();
 raw.plane.allocation.owner=raw.allocation_owner;
 state_->private_read_.reset();
 transaction.unlock();
 if (current) {
  try {FinalizeWorkspace();}
  catch (const std::bad_alloc&) {state_->edit_refusal_=std::current_exception();}
  catch (const std::length_error&) {state_->edit_refusal_=std::current_exception();}
  catch (const CudaError& error) {
   if (error.status()!=cudaErrorMemoryAllocation) throw;
   state_->edit_refusal_=std::current_exception();
  }
 }
}
bool ImageProductBuffer::EditPending() const noexcept {return state_->edit_pending_.load(std::memory_order_acquire);}
void ImageProductBuffer::RetireEdit() noexcept {
 state_->retire_edit_.store(true,std::memory_order_release);
 ImageSourceBinding previous;
 std::unique_lock transaction(state_->transaction_,std::try_to_lock);
 if (!transaction.owns_lock()) return;
 state_->retire_edit_.store(false,std::memory_order_release);
 if (state_->pending_edit_) {
  state_->cancelling_edit_=true;
  state_->edit_->cancel.request_stop();
 }
 previous=std::move(state_->display_);
 const auto workspace=state_->workspace_;
 const ImageWorkspaceContent content{state_->planes_[0]->state_->allocation_owner,state_->generation_};
 transaction.unlock();
 if (previous.read && workspace) workspace->RetireSample(content);
}
void ImageProductBuffer::CompleteWorkspace() {
 if (state_->edit_ && state_->edit_->phase.load()==State::EditCompletion::Phase::Closed && state_->edit_->failure) std::rethrow_exception(state_->edit_->failure);
 if (state_->retire_edit_.load(std::memory_order_acquire)) RetireEdit();
 CompleteEdit(false);
 if (state_->workspace_) state_->workspace_->Complete();
 if (state_->discard_requested_.load()) DiscardSource();
}
BorrowedImageWorkspace ImageProductBuffer::BorrowWorkspace() const {
 std::shared_lock transaction(state_->transaction_, std::try_to_lock);
 if (!transaction.owns_lock() || state_->generation_ == 0U || !state_->workspace_ || !state_->workspace_->Contains({state_->planes_[0U]->state_->allocation_owner, state_->generation_})) return {};
 BorrowedImageProductReadView source{std::make_shared<BorrowedImageProductReadView::Lease>(state_, std::move(transaction))};
 source.count_ = state_->plane_count_;
 for (std::size_t index = 0U; index != state_->plane_count_; ++index) {
  source.planes_[index] = BorrowedImageReadView{std::make_unique<BorrowedImageReadView::Lease>(
   state_->planes_[index]->state_, state_->completion_, source.lease_, source.lease_->generation, &source.lease_->lock, state_->availability_sink_, true)};
  if (!source.planes_[index].lease_->lock.owns_lock()) return {};
 }
 if (!source.valid()) return {};
 return BorrowedImageWorkspace(std::move(source), state_->workspace_);
}
ImageWorkspaceObservation ImageProductBuffer::ObserveWorkspace() const {
 std::shared_lock lock(state_->transaction_, std::try_to_lock);
 if (!lock.owns_lock() || state_->generation_ == 0U) return {};
 return {state_->planes_[0U]->state_->allocation_owner, state_->generation_, state_->workspace_,state_->planes_[0U]->state_->source.pool()};
}
ImageStreamSettlement ImageProductBuffer::SettleWorkspace() noexcept {
 try {CompleteEdit(true);}
 catch (...) {return {.completion_reached=false,.failure=std::current_exception()};}
 return state_->workspace_ ? state_->workspace_->Settle() : ImageStreamSettlement{.completion_reached = true};
}
ImageProductLayout ImageProductBuffer::layout() const noexcept { return state_->layout_; }
std::uint32_t ImageProductBuffer::capacity_width() const noexcept { return state_->planes_[0U]->capacity_width(); }
std::uint32_t ImageProductBuffer::capacity_height() const noexcept { return state_->planes_[0U]->capacity_height(); }
std::size_t ImageProductBuffer::staging_capacity_bytes() const noexcept {
 std::size_t result = 0U;
 for (std::size_t index = 0U; index != state_->plane_count_; ++index) result = std::max(result, state_->planes_[index]->staging_capacity_bytes());
 return result;
}
ImageStorageFootprint ImageProductBuffer::StorageFootprint() const noexcept {
 std::shared_lock transaction(state_->transaction_);
 ImageStorageFootprint result;
 for (std::size_t index = 0U; index != state_->plane_count_; ++index) {
  const auto& plane = *state_->planes_[index]->state_;
  std::shared_lock lock(plane.access);
  if (plane.external_storage) {
   if (plane.external_storage != state_->workspace_) result.device_bytes += plane.external_bytes;
  } else if (plane.plane.data != 0U && !plane.source.typed())
   result.device_bytes += plane.plane.descriptor.pitch_bytes * plane.capacity_height;
  result.pinned_bytes += plane.staging_bytes;
  if (plane.reusable_plane.data != 0U) result.device_bytes += plane.reusable_plane.descriptor.pitch_bytes * plane.reusable_plane.allocation.height;
 }
 if (state_->edit_) {
  result.preimage_reserved_bytes=state_->edit_->history.reserved_bytes();
  result.patch_resident_bytes=state_->edit_->history.patch_bytes();
  result.device_bytes+=result.patch_resident_bytes;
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
 if (terminal()) throw std::runtime_error("image product storage is quarantined");
 std::unique_lock transaction(state_->transaction_, std::try_to_lock);
 if (!transaction.owns_lock()) return false;
 if (state_->pending_edit_ || state_->receiver_reads_.load(std::memory_order_acquire) != 0U) return false;
 // A cross-device copy may release the raw read before final display work
 // settles. Keep its workspace attached to this completion-draining owner.
 if (state_->workspace_ && state_->workspace_->FinalizationPending()) return false;
 if (state_->unsettled_source_) throw std::runtime_error("image product retains an unsettled source");
 std::array<std::unique_lock<std::shared_mutex>, 2U> locks;
 for (std::size_t index = 0U; index != state_->plane_count_; ++index) {
  locks[index] = std::unique_lock{state_->planes_[index]->state_->access, std::try_to_lock};
  if (!locks[index].owns_lock()) return false;
  if (state_->planes_[index]->state_->unavailable.load(std::memory_order_acquire)) throw std::runtime_error("image product storage is quarantined");
 }
 return true;
}
bool ImageProductBuffer::ReserveWorkspaceWrite() {
 std::unique_lock transaction(state_->transaction_, std::try_to_lock);
 if (!transaction.owns_lock()) return false;
 if (state_->workspace_reserved_) return false;
 if (state_->workspace_ && !state_->workspace_->WriteAvailable()) return true;
 if (state_->raw_workspace_ && !state_->raw_workspace_->WriteAvailable()) return true;
 return state_->ReservePhysicalWork();
}
void ImageProductBuffer::DiscardSource() noexcept {
 state_->discard_requested_.store(true);
 try {
  std::unique_lock transaction(state_->transaction_,std::try_to_lock);
  if (!transaction.owns_lock() || state_->pending_edit_ || state_->display_.read || terminal() ||
      state_->unsettled_source_ || state_->receiver_reads_.load(std::memory_order_acquire) ||
      (state_->workspace_ && state_->workspace_->FinalizationPending())) return;
  const auto locks=state_->LockPlanes();
  state_->discard_requested_.store(false);
  if (!state_->planes_[0]->state_->source.typed()) return;
  for (auto& plane:state_->planes_) if (plane) plane->state_->ReleaseBorrowed();
  state_->private_read_.reset();
  state_->generation_=0;
 } catch (...) {
  if (state_->private_read_) state_->private_read_->lease.Quarantine();
 }
}
void ImageProductBuffer::CancelWorkspaceWrite() noexcept {
 std::unique_lock transaction(state_->transaction_);
 if (!state_->workspace_reserved_) return;
 state_->workspace_reserved_->CancelWrite();
 if (state_->workspace_ != state_->workspace_reserved_ && state_->workspace_) state_->workspace_->CancelWrite();
 state_->ReplaceWorkspace(state_->workspace_reserved_);
}
bool ImageProductBuffer::terminal() const noexcept {
 for (std::size_t index = 0U; index != state_->plane_count_; ++index)
  if (state_->planes_[index]->state_->unavailable.load(std::memory_order_acquire)) return true;
 return false;
}
bool ImageProductBuffer::Owns(const BorrowedImageProductReadView& source) const noexcept { return source.lease_ && source.lease_->product == state_; }
void ImageProductBuffer::SetAvailabilitySink(std::shared_ptr<const std::function<void()>> sink) {
 std::unique_lock transaction(state_->transaction_);
 state_->availability_sink_ = std::move(sink);
 if (state_->workspace_) state_->workspace_->SetAvailabilitySink(state_->availability_sink_);
 if (state_->raw_workspace_ && state_->raw_workspace_ != state_->workspace_) state_->raw_workspace_->SetAvailabilitySink(state_->availability_sink_);
}
}  // namespace mmltk::frameworks::gpu
