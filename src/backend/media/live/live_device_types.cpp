#include "detail/live_device_types.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
void LiveCudaReleaseStatus::detach() noexcept {
 std::lock_guard lock(mutex_);
 owner_ = {};
}
void LiveCudaReleaseStatus::record(cudaError_t failure) noexcept {
 if (failure == cudaSuccess) return;
 std::lock_guard lock(mutex_);
 if (failure_ != cudaSuccess) return;
 failure_ = failure;
 if (owner_.record_failure) owner_.record_failure(owner_.context, failure);
 else common::logging::report_fatal("retained Live GPU allocation", "CUDA release failed", static_cast<int>(failure));
}
LiveRetainedCudaStorage::~LiveRetainedCudaStorage() noexcept {
 auto& handles = *handles_;
 if (!handles.stream && !handles.event && handles.allocation.empty()) return;
 gpu::CudaDeviceScope scope(gpu::CudaDeviceOwner{device_, status_.get(), [](void* context, cudaError_t failure) noexcept { static_cast<LiveCudaReleaseStatus*>(context)->record(failure); }});
 auto failure = scope.status();
 if (scope) {
  if (handles.event && (failure = cudaEventDestroy(handles.event)) == cudaSuccess) handles.event = nullptr;
  if (failure == cudaSuccess && handles.stream && (failure = cudaStreamDestroy(handles.stream)) == cudaSuccess) handles.stream = nullptr;
  if (failure == cudaSuccess) failure = handles.allocation.ReleaseAll([](void* address) { return cudaFree(address); }).failure;
 }
 failure = scope.FinalizeStatus(failure);
 if (failure != cudaSuccess) {
  status_->record(failure);
  std::move(custody_).Install(gpu::TerminalCudaCustody::Share(std::move(handles_)), failure);
 }
}

thread_local detail::ActiveLiveCudaContext detail::active_live_cuda_context{};
LivePhysicalCudaContext::LivePhysicalCudaContext(gpu::ResourceOwnerCommandBinding command, gpu::CudaDeviceOwner device, gpu::CudaDeviceApi api, std::shared_ptr<LiveCudaReleaseStatus> release)
    : command_(std::move(command)), device_(device), api_(api), release_(release ? std::move(release) : std::make_shared<LiveCudaReleaseStatus>(device)) {}
bool LivePhysicalCudaContext::valid() const noexcept { return command_.valid() && device_.device >= 0 && device_.record_failure != nullptr && api_.get != nullptr && api_.set != nullptr; }
int LivePhysicalCudaContext::device() const noexcept { return device_.device; }
LiveCudaCommandScope LivePhysicalCudaContext::scope() const noexcept { return LiveCudaCommandScope{*this}; }
void LivePhysicalCudaContext::Record(const cudaError_t status) const noexcept {
 if (status != cudaSuccess && device_.record_failure != nullptr) device_.record_failure(device_.context, status);
}
gpu::ResourceOwnerCommandScope LivePhysicalCudaContext::EnterCommand() const noexcept { return command_.authorized() ? command_.EnterWorker() : command_.EnterMandatedOwnerThread(); }
LiveCudaCommandScope::LiveCudaCommandScope(const LivePhysicalCudaContext& context) noexcept
    : context_(&context),
      command_(context.EnterCommand()),
      device_(command_ && !(detail::active_live_cuda_context.worker == context.command_.worker_identity() && detail::active_live_cuda_context.owner == context.device_.context &&
                            detail::active_live_cuda_context.device == context.device_.device)
               ? context.device_
               : gpu::CudaDeviceOwner{},
       context.api_),
      nested_(command_ && detail::active_live_cuda_context.worker == context.command_.worker_identity() && detail::active_live_cuda_context.owner == context.device_.context &&
              detail::active_live_cuda_context.device == context.device_.device) {
 if (!command_ || (!nested_ && !device_)) {
  first_status_ = device_.status() == cudaSuccess ? cudaErrorNotPermitted : device_.status();
  context.Record(first_status_);
 } else if (!nested_) {
  detail::active_live_cuda_context = {context.command_.worker_identity(), context.device_.context, context.device_.device};
  owns_active_context_ = true;
 }
}
LiveCudaCommandScope::~LiveCudaCommandScope() noexcept {
 const cudaError_t status = nested_ ? first_status_ : device_.FinalizeStatus(first_status_);
 if (owns_active_context_) detail::active_live_cuda_context = {};
 if (context_ != nullptr) context_->Record(status);
}
LiveCudaCommandScope::operator bool() const noexcept { return static_cast<bool>(command_) && (nested_ || static_cast<bool>(device_)) && first_status_ == cudaSuccess; }
cudaError_t LiveCudaCommandScope::Record(const cudaError_t status) noexcept {
 if (status != cudaSuccess && first_status_ == cudaSuccess) {
  first_status_ = status;
  if (context_ != nullptr) context_->Record(status);
 }
 return status;
}
cudaError_t LiveCudaCommandScope::Record(const std::int32_t status) noexcept { return Record(static_cast<cudaError_t>(status)); }
cudaError_t LiveCudaCommandScope::Allocation(const cudaError_t status) {
 if (context_->permit_capacity_refusal_ && status == cudaErrorMemoryAllocation) throw std::bad_alloc{};
 return Record(status);
}
void LiveCudaCommandScope::PreparePinned(gpu::PinnedHostBuffer& buffer, std::size_t bytes) {
 if (context_->permit_capacity_refusal_) {
  if (!buffer.try_ensure_bytes(bytes)) throw std::bad_alloc{};
 } else
  buffer.ensure_bytes(bytes);
}
void synchronize_live_cuda_stream(LiveCudaCommandScope& scope, const cudaStream_t stream) noexcept {
 if (stream != nullptr) static_cast<void>(scope.Record(cudaStreamSynchronize(stream)));
}
void destroy_live_cuda_event(LiveCudaCommandScope& scope, cudaEvent_t& event) noexcept {
 if (event == nullptr) return;
 static_cast<void>(scope.Record(cudaEventDestroy(event)));
 event = nullptr;
}
void destroy_live_cuda_stream(LiveCudaCommandScope& scope, cudaStream_t& stream) noexcept {
 if (stream == nullptr) return;
 static_cast<void>(scope.Record(cudaStreamDestroy(stream)));
 stream = nullptr;
}
void free_live_cuda_allocation(LiveCudaCommandScope& scope, CUdeviceptr& allocation) noexcept {
 if (allocation == 0U) return;
 static_cast<void>(scope.Record(cudaFree(reinterpret_cast<void*>(allocation))));
 allocation = 0U;
}
}  // namespace mmltk::backend::media::live
