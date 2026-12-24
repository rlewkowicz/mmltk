#pragma once
#include <cuda.h>
#include <cstddef>
#include <memory>
#include "src/frameworks/gpu/cuda/cuda_context_scope.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/common/system/numa_topology.h"
namespace mmltk::frameworks::gpu {
// Callback state must outlive the buffer and every escaped tensor view.
struct PinnedHostBufferOperations final {
 CudaContextApi context{};
 CUresult (*synchronize)(void*) = [](void*) { return cuCtxSynchronize(); };
 CUresult (*unregister)(void*, void*) = [](void*, void* address) { return cuMemHostUnregister(address); };
};
// Ordinary growth and destruction settle the owning context. The caller can
// release or grow settled storage after all borrowers of these pages complete.
class PinnedHostBuffer final {
public:
 using Operations = PinnedHostBufferOperations;
 using Register = CUresult (*)(void*, std::size_t, unsigned);
 PinnedHostBuffer(CUcontext, const mmltk::common::system::ExecutionPlacement&, bool portable = false, Register registration = &cuMemHostRegister,
  std::shared_ptr<TerminalCudaRetirementOwner> retirement = {}, Operations operations = {});
 [[nodiscard]] static std::unique_ptr<PinnedHostBuffer> ForCurrentDevice(
  bool portable = true, std::shared_ptr<TerminalCudaRetirementOwner> retirement = {}, Operations operations = {}, Register registration = &cuMemHostRegister);
 ~PinnedHostBuffer() noexcept;
 PinnedHostBuffer(const PinnedHostBuffer&) = delete;
 PinnedHostBuffer& operator=(const PinnedHostBuffer&) = delete;
 void ensure_bytes(std::size_t);
 void lock_resident_pages();
 // A transactional reservation can decline host capacity once its context is restored.
 [[nodiscard]] bool try_ensure_bytes(std::size_t);
 // Release settled pages before allocating a larger buffer. Capacity refusal
 // leaves an empty buffer available for a subsequent smaller request.
 [[nodiscard]] bool try_ensure_settled_bytes(std::size_t);
 [[nodiscard]] CUresult Release() noexcept;
 [[nodiscard]] CUresult ReleaseSettled() noexcept;
 // An external borrower could not prove completion. Keep the registered pages.
 void Quarantine(cudaError_t failure) noexcept;
 [[nodiscard]] void* data() const noexcept;
 [[nodiscard]] std::size_t capacity_bytes() const noexcept;
 [[nodiscard]] int node() const noexcept;

private:
 bool Grow(std::size_t, bool permit_refusal);
 [[nodiscard]] CUresult Release(bool synchronize) noexcept;
 Operations operations_;
 void log(const char*, std::size_t active_bytes = 0) const noexcept;
 Register registration_;
 mmltk::common::system::ExecutionPlacement placement_;
 struct State;
 struct Retention;
 std::unique_ptr<Retention> retention_;
 std::shared_ptr<State> state_;
};
}  // namespace mmltk::frameworks::gpu
