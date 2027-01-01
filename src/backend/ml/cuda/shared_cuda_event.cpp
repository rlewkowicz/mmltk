#include "shared_cuda_event.h"
#include <cuda_runtime_api.h>
#include "pch_std.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_authority.h"
#include "detail/shared_cuda_event_runtime.inc"

namespace mmltk::backend::ml::cuda {
CudaEventPool::Lease::Lease(std::shared_ptr<State> state, const Ticket ticket) noexcept
    : state_(std::move(state)), ticket_(ticket) {
}

CudaEventPool::Lease::~Lease() noexcept {
  if (state_)
    state_->abandon(ticket_);
}

CudaEventPool::Lease& CudaEventPool::Lease::operator=(Lease&& other) noexcept {
  if (this == &other)
    return *this;
  if (state_)
    state_->abandon(ticket_);
  state_ = std::move(other.state_);
  ticket_ = other.ticket_;
  return *this;
}

void CudaEventPool::Lease::wait(const std::uintptr_t stream, const char* context) const {
  if (!state_)
    throw std::logic_error("cannot wait on a retired CUDA event lease");
  state_->wait(ticket_, reinterpret_cast<cudaStream_t>(stream), context);
}

void CudaEventPool::Lease::retire() {
  if (!state_)
    throw std::logic_error("CUDA event lease was already retired");
  state_->retire(ticket_);
  state_.reset();
}

CudaEventPool::Lease::operator bool() const noexcept {
  return static_cast<bool>(state_);
}

CudaEventPool::CudaEventPool(const int device, const std::size_t capacity)
    : state_(std::make_shared<State>(
          device, capacity, mmltk::frameworks::gpu::ReserveTerminalCudaLease(retirement_.owner))) {
  state_->initialize();
}

CudaEventPool::~CudaEventPool() noexcept {
  state_->close(false);
}

std::optional<CudaEventPool::Lease> CudaEventPool::record(const std::uintptr_t stream,
                                                          const char* context) {
  auto state = state_;
  const auto ticket = state->record(reinterpret_cast<cudaStream_t>(stream), context);
  if (!ticket)
    return std::nullopt;
  return Lease(std::move(state), *ticket);
}

int CudaEventPool::device() const noexcept {
  return state_->device();
}

std::size_t CudaEventPool::capacity() const noexcept {
  return state_->capacity();
}
}  // namespace mmltk::backend::ml::cuda
