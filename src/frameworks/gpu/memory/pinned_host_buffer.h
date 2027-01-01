#pragma once
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <cstddef>
#include <memory>
#include "frameworks/gpu/cuda/cuda_context_scope.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "common/system/numa_topology.h"

namespace mmltk::frameworks::gpu {
struct DeviceExecution;

/// Provides injectable driver operations whose callback state must outlive all escaped views.
struct PinnedHostBufferOperations final {
  /// Supplies context selection and restoration around registration and release.
  CudaContextApi context{};
  /// Drains work before ordinary retirement of registered host pages.
  CUresult (*synchronize)(void*) = [](void*) {
    return cuCtxSynchronize();
  };
  /// Removes the driver's registration for the specified host address.
  CUresult (*unregister)(void*, void*) = [](void*, void* address) {
    return cuMemHostUnregister(address);
  };
};

/// Owns NUMA-local host pages registered for CUDA transfers and retains unsafe pages on failure.
class PinnedHostBuffer final {
public:
  /// Groups callbacks for context management and physical retirement.
  using Operations = PinnedHostBufferOperations;
  /// Registers a host address and byte count with the requested CUDA flags.
  using Register = CUresult (*)(void*, std::size_t, unsigned);
  /// Requires an owner context, populated CPU placement and usable registration and release
  /// operations.
  PinnedHostBuffer(CUcontext, const mmltk::common::system::ExecutionPlacement&,
                   bool portable = false, Register registration = &cuMemHostRegister,
                   std::shared_ptr<TerminalCudaRetirementOwner> retirement = {},
                   Operations operations = {});
  /// Uses the current CUDA device's placement, activating its runtime context if necessary and
  /// defaulting to portable registration.
  [[nodiscard]] static std::unique_ptr<PinnedHostBuffer> ForCurrentDevice(
      bool portable = true, std::shared_ptr<TerminalCudaRetirementOwner> retirement = {},
      Operations operations = {}, Register registration = &cuMemHostRegister);
  /// Uses supplied execution placement or falls back to the current device's default buffer policy.
  [[nodiscard]] static std::unique_ptr<PinnedHostBuffer> ForExecution(const DeviceExecution*,
                                                                      bool portable,
                                                                      const char* operation);
  /// Settles and unregisters ordinary live pages, leaving quarantined storage retained.
  ~PinnedHostBuffer() noexcept;
  /// Forbids duplicate ownership of registered host pages.
  PinnedHostBuffer(const PinnedHostBuffer&) = delete;
  /// Prevents overwriting an outstanding page registration by copying.
  PinnedHostBuffer& operator=(const PinnedHostBuffer&) = delete;
  /// Ensures at least the requested bytes, settling old pages during growth and throwing on
  /// failure.
  void ensure_bytes(std::size_t);
  /// Locks registered pages resident and rejects an unregistered allocation.
  void lock_resident_pages();
  /// Returns false for supported memory refusals while preserving existing capacity, propagating
  /// other failures.
  [[nodiscard]] bool try_ensure_bytes(std::size_t);
  /// Releases settled pages before growth, allowing memory refusal to leave an empty buffer.
  [[nodiscard]] bool try_ensure_settled_bytes(std::size_t);
  /// Synchronizes the owner, unregisters pages and reports CUDA failure without throwing.
  [[nodiscard]] CUresult Release() noexcept;
  /// Unregisters without synchronizing when the caller has already settled every borrower.
  [[nodiscard]] CUresult ReleaseSettled() noexcept;
  /// Retains pages under terminal custody when a borrower cannot prove completion.
  void Quarantine(cudaError_t failure) noexcept;
  /// Borrows the local host address until growth or release.
  [[nodiscard]] void* data() const noexcept;
  /// Returns current host capacity in bytes.
  [[nodiscard]] std::size_t capacity_bytes() const noexcept;
  /// Returns the NUMA node selected for these pages.
  [[nodiscard]] int node() const noexcept;

private:
  /// Registers a replacement before retiring current pages and optionally permits capacity refusal.
  bool Grow(std::size_t, bool permit_refusal);
  /// Optionally settles work before unregistration and quarantines storage on cleanup failure.
  [[nodiscard]] CUresult Release(bool synchronize) noexcept;
  /// Driver callbacks used throughout the buffer and its replacement allocations.
  Operations operations_;
  /// Appends an optional placement and byte-count record without propagating trace errors.
  void log(const char*, std::size_t active_bytes = 0) const noexcept;
  /// Registration function reused whenever capacity grows.
  Register registration_;
  /// Preserves the CPU and NUMA selection across replacements.
  mmltk::common::system::ExecutionPlacement placement_;
  struct State;
  struct Retention;
  /// Owns the reserved failure path and trace descriptor independently of page storage.
  std::unique_ptr<Retention> retention_;
  /// Shares the physical registration with terminal custody when safe release fails.
  std::shared_ptr<State> state_;
};
}  // namespace mmltk::frameworks::gpu
