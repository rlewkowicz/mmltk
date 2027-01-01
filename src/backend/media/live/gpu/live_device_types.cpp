#include "live_device_types.h"
#include "live_physical_retirement.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <spdlog/spdlog.h>
#include <stdexcept>
import mmltk.common.logging.mmltk_logging;

namespace mmltk::backend::media::live {
std::shared_ptr<const gpu::DeviceContext> LiveCudaReleaseStatus::retain_context(int device) {
  std::lock_guard lock(mutex_);
  if (!context_)
    context_ = std::make_shared<gpu::DeviceContext>(device, gpu::cuda_image_copy_backend(),
                                                    gpu::DeviceContextMode::PrimaryInterop);
  if (context_->device() != device)
    throw std::invalid_argument("Live retained CUDA device mismatch");
  return context_;
}

void LiveCudaReleaseStatus::detach() noexcept {
  std::lock_guard lock(mutex_);
  owner_ = {};
}

void LiveCudaReleaseStatus::record(cudaError_t failure) noexcept {
  if (failure == cudaSuccess)
    return;
  cudaError_t expected = cudaSuccess;
  if (!failure_.compare_exchange_strong(expected, failure, std::memory_order_acq_rel))
    return;
  std::lock_guard lock(mutex_);
  if (owner_.record_failure)
    owner_.record_failure(owner_.context, failure);
  else
    common::logging::report_fatal("retained Live GPU allocation", "CUDA release failed",
                                  static_cast<int>(failure));
}

LiveRetainedCudaStorage::LiveRetainedCudaStorage(int device,
                                                 std::shared_ptr<LiveCudaReleaseStatus> status)
    : status_(std::move(status)),
      handles_(std::make_shared<Handles>(status_->retain_context(device))) {
}

LiveRetainedCudaStorage::~LiveRetainedCudaStorage() noexcept {
  auto& handles = *handles_;
  if (!handles.stream && !handles.event && handles.allocation.empty())
    return;
  // Escaped products can be released on a presentation or shutdown thread
  // whose current CUDA context is unrelated to the allocation's primary context.
  gpu::CudaContextScope scope({nullptr, nullptr});
  cudaError_t failure = cudaSuccess;
  const auto remember = [&](cudaError_t status, const char* operation) {
    if (status == cudaSuccess)
      return;
    common::logging::observe("live", spdlog::level::debug, [&](auto& log) {
      log.debug(
          R"({{"event":"live.retained.release_failed","operation":"{}","status":{},"device":{}}})",
          operation, static_cast<int>(status), handles.context->device());
    });
    if (failure == cudaSuccess) {
      failure = status;
      status_->record(failure);
    }
  };
  remember(static_cast<cudaError_t>(scope.status()), "capture caller context");
  if (scope)
    remember(static_cast<cudaError_t>(cuCtxSetCurrent(handles.context->native_context())),
             "select owner context");
  if (failure == cudaSuccess) {
    remember(release_live_cuda_handle(handles.event, cudaEventDestroy), "destroy event");
    remember(release_live_cuda_handle(handles.stream, cudaStreamDestroy), "destroy stream");
    remember(handles.allocation.ReleaseAll(cudaFree).failure, "free allocation");
  }
  remember(static_cast<cudaError_t>(scope.Finalize()), "restore caller context");
  if (failure != cudaSuccess) {
    std::move(retirement_.lease)
        .Install(gpu::TerminalCudaCustody::Share(std::move(handles_)), failure);
  }
}

thread_local detail::ActiveLiveCudaContext detail::active_live_cuda_context{};

LivePhysicalCudaContext::LivePhysicalCudaContext(gpu::ResourceOwnerCommandBinding command,
                                                 gpu::CudaDeviceOwner device,
                                                 gpu::CudaDeviceApi api,
                                                 std::shared_ptr<LiveCudaReleaseStatus> release)
    : command_(std::move(command)),
      device_(device),
      api_(api),
      release_(release ? std::move(release) : std::make_shared<LiveCudaReleaseStatus>(device)) {
}

bool LivePhysicalCudaContext::valid() const noexcept {
  return command_.valid() && device_.device >= 0 && device_.record_failure != nullptr &&
         api_.get != nullptr && api_.set != nullptr;
}

int LivePhysicalCudaContext::device() const noexcept {
  return device_.device;
}

LiveCudaCommandScope LivePhysicalCudaContext::scope() const noexcept {
  return LiveCudaCommandScope{*this};
}

void LivePhysicalCudaContext::Record(const cudaError_t status) const noexcept {
  if (release_ && device_.record_failure)
    release_->record(status);
}

gpu::ResourceOwnerCommandScope LivePhysicalCudaContext::EnterCommand() const noexcept {
  return command_.authorized() ? command_.EnterWorker() : command_.EnterMandatedOwnerThread();
}

LiveCudaCommandScope::LiveCudaCommandScope(const LivePhysicalCudaContext& context) noexcept
    : context_(&context),
      command_(context.EnterCommand()),
      nested_(command_ &&
              detail::active_live_cuda_context.worker == context.command_.worker_identity() &&
              detail::active_live_cuda_context.owner == context.device_.context &&
              detail::active_live_cuda_context.device == context.device_.device),
      device_(command_ && !nested_
                  ? gpu::CudaDeviceOwner{context.device(), this,
                                         [](void* owner, cudaError_t failure) noexcept {
                                           auto& scope = *static_cast<LiveCudaCommandScope*>(owner);
                                           // FinalizeStatus returns the first restoration error even if the
                                           // retry reports a different terminal error to the resource worker.
                                           if (!scope.finalizing_)
                                             static_cast<void>(scope.Record(failure));
                                         }}
                  : gpu::CudaDeviceOwner{},
              context.api_) {
  if (!command_ || (!nested_ && !device_)) {
    static_cast<void>(
        Record(device_.status() == cudaSuccess ? cudaErrorNotPermitted : device_.status()));
  } else if (!nested_) {
    detail::active_live_cuda_context = {context.command_.worker_identity(), context.device_.context,
                                        context.device_.device};
    owns_active_context_ = true;
  }
}

LiveCudaCommandScope::~LiveCudaCommandScope() noexcept {
  finalizing_ = true;
  const cudaError_t status = nested_ ? first_status_ : device_.FinalizeStatus(first_status_);
  if (owns_active_context_)
    detail::active_live_cuda_context = {};
  static_cast<void>(Record(status));
}

LiveCudaCommandScope::operator bool() const noexcept {
  return static_cast<bool>(command_) && (nested_ || static_cast<bool>(device_)) &&
         first_status_ == cudaSuccess;
}

cudaError_t LiveCudaCommandScope::Record(const cudaError_t status) noexcept {
  if (status != cudaSuccess && first_status_ == cudaSuccess) {
    first_status_ = status;
    if (context_ != nullptr)
      context_->Record(status);
  }
  return status;
}

cudaError_t LiveCudaCommandScope::Record(const std::int32_t status) noexcept {
  return Record(static_cast<cudaError_t>(status));
}

cudaError_t LiveCudaCommandScope::Allocation(const cudaError_t status) {
  if (context_->permit_capacity_refusal_ && status == cudaErrorMemoryAllocation)
    throw std::bad_alloc{};
  return Record(status);
}

cudaError_t LiveCudaCommandScope::RecordReplacement(const gpu::CudaReleaseReceipt receipt) {
  return receipt.allocation_failed() ? Allocation(receipt.failure) : Record(receipt.failure);
}

bool LiveCudaCommandScope::TryPrepareSettledPinned(gpu::PinnedHostBuffer& buffer,
                                                   std::size_t bytes) {
  try {
    return buffer.try_ensure_settled_bytes(bytes);
  } catch (const gpu::CudaError& error) {
    static_cast<void>(Record(error.status()));
    return false;
  }
}

void LiveRgbaTarget::Create(LiveCudaCommandScope& scope, const char* stream_error,
                            const char* event_error) {
  if (scope.Allocation(cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking)) != cudaSuccess)
    throw std::runtime_error(stream_error);
  if (scope.Allocation(cudaEventCreateWithFlags(&ready, cudaEventDisableTiming)) != cudaSuccess)
    throw std::runtime_error(event_error);
}

bool LiveRgbaTarget::Allocate(LiveCudaCommandScope& scope, std::uint32_t width,
                              std::uint32_t height) {
  return rgba || scope.Allocation(cudaMallocPitch(reinterpret_cast<void**>(&rgba), &pitch,
                                                  std::size_t{width} * 4U, height)) == cudaSuccess;
}

void LiveRgbaTarget::ReleaseSettled(LiveCudaCommandScope& scope) noexcept {
  destroy_live_cuda_event(scope, ready);
  destroy_live_cuda_stream(scope, stream);
  free_live_cuda_allocation(scope, rgba);
}

void synchronize_live_cuda_stream(LiveCudaCommandScope& scope, const cudaStream_t stream) noexcept {
  if (stream != nullptr)
    static_cast<void>(scope.Record(cudaStreamSynchronize(stream)));
}

void destroy_live_cuda_event(LiveCudaCommandScope& scope, cudaEvent_t& event) noexcept {
  static_cast<void>(scope.Record(release_live_cuda_handle(event, cudaEventDestroy)));
}

void destroy_live_cuda_stream(LiveCudaCommandScope& scope, cudaStream_t& stream) noexcept {
  static_cast<void>(scope.Record(release_live_cuda_handle(stream, cudaStreamDestroy)));
}

void free_live_cuda_allocation(LiveCudaCommandScope& scope, CUdeviceptr& allocation) noexcept {
  static_cast<void>(scope.Record(release_live_cuda_handle(
      allocation, [](CUdeviceptr address) { return cudaFree(reinterpret_cast<void*>(address)); })));
}
}  // namespace mmltk::backend::media::live
