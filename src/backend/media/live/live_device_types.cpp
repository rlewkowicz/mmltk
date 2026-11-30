#include "detail/live_device_types.h"
#include "detail/live_physical_retirement.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include "src/frameworks/gpu/memory/pinned_host_buffer.h"
import mmltk.common.logging.mmltk_logging;
namespace mmltk::backend::media::live {
void LiveCudaReleaseStatus::detach() noexcept {
 std::lock_guard lock(mutex_);
 owner_ = {};
}
void LiveCudaReleaseStatus::record(cudaError_t failure) noexcept {
 if (failure == cudaSuccess) return;
 cudaError_t expected = cudaSuccess;
 if (!failure_.compare_exchange_strong(expected, failure, std::memory_order_acq_rel)) return;
 std::lock_guard lock(mutex_);
 if (owner_.record_failure)
  owner_.record_failure(owner_.context, failure);
 else
  common::logging::report_fatal("retained Live GPU allocation", "CUDA release failed", static_cast<int>(failure));
}
LiveRetainedCudaStorage::~LiveRetainedCudaStorage() noexcept {
 auto& handles = *handles_;
 if (!handles.stream && !handles.event && handles.allocation.empty()) return;
 gpu::CudaDeviceScope scope(gpu::CudaDeviceOwner{device_, status_.get(), [](void* context, cudaError_t failure) noexcept { static_cast<LiveCudaReleaseStatus*>(context)->record(failure); }});
 auto failure = scope.status();
 if (scope) {
  const auto remember = [&](cudaError_t status) {
   if (failure == cudaSuccess && status != cudaSuccess) {
    failure = status;
    status_->record(failure);
   }
  };
  remember(release_live_cuda_handle(handles.event, cudaEventDestroy));
  remember(release_live_cuda_handle(handles.stream, cudaStreamDestroy));
  remember(handles.allocation.ReleaseAll(cudaFree).failure);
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
 if (release_ && device_.record_failure) release_->record(status);
}
gpu::ResourceOwnerCommandScope LivePhysicalCudaContext::EnterCommand() const noexcept { return command_.authorized() ? command_.EnterWorker() : command_.EnterMandatedOwnerThread(); }
LiveCudaCommandScope::LiveCudaCommandScope(const LivePhysicalCudaContext& context) noexcept
    : context_(&context),
      command_(context.EnterCommand()),
      nested_(command_ && detail::active_live_cuda_context.worker == context.command_.worker_identity() && detail::active_live_cuda_context.owner == context.device_.context &&
              detail::active_live_cuda_context.device == context.device_.device),
      device_(command_ && !nested_ ? gpu::CudaDeviceOwner{context.device(), this, [](void* owner, cudaError_t failure) noexcept {
               auto& scope = *static_cast<LiveCudaCommandScope*>(owner);
               // FinalizeStatus returns the first restoration error even if the
               // retry reports a different terminal error to the resource worker.
               if (!scope.finalizing_) static_cast<void>(scope.Record(failure));
              }} : gpu::CudaDeviceOwner{}, context.api_) {
 if (!command_ || (!nested_ && !device_)) {
  static_cast<void>(Record(device_.status() == cudaSuccess ? cudaErrorNotPermitted : device_.status()));
 } else if (!nested_) {
  detail::active_live_cuda_context = {context.command_.worker_identity(), context.device_.context, context.device_.device};
  owns_active_context_ = true;
 }
}
LiveCudaCommandScope::~LiveCudaCommandScope() noexcept {
 finalizing_ = true;
 const cudaError_t status = nested_ ? first_status_ : device_.FinalizeStatus(first_status_);
 if (owns_active_context_) detail::active_live_cuda_context = {};
 static_cast<void>(Record(status));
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
bool LiveCudaCommandScope::TryPrepareSettledPinned(gpu::PinnedHostBuffer& buffer, std::size_t bytes) {
 try {
  return buffer.try_ensure_settled_bytes(bytes);
 } catch (const gpu::CudaError& error) {
  static_cast<void>(Record(error.status()));
  return false;
 }
}
void synchronize_live_cuda_stream(LiveCudaCommandScope& scope, const cudaStream_t stream) noexcept {
 if (stream != nullptr) static_cast<void>(scope.Record(cudaStreamSynchronize(stream)));
}
void destroy_live_cuda_event(LiveCudaCommandScope& scope, cudaEvent_t& event) noexcept { static_cast<void>(scope.Record(release_live_cuda_handle(event, cudaEventDestroy))); }
void destroy_live_cuda_stream(LiveCudaCommandScope& scope, cudaStream_t& stream) noexcept { static_cast<void>(scope.Record(release_live_cuda_handle(stream, cudaStreamDestroy))); }
void free_live_cuda_allocation(LiveCudaCommandScope& scope, CUdeviceptr& allocation) noexcept {
 static_cast<void>(scope.Record(release_live_cuda_handle(allocation, [](CUdeviceptr address) { return cudaFree(reinterpret_cast<void*>(address)); })));
}
}  // namespace mmltk::backend::media::live
