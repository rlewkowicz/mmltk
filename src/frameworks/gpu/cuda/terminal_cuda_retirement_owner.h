#pragma once
#include <cuda_runtime_api.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <utility>
#include "terminal_cuda_retirement_authority.h"

namespace mmltk::frameworks::gpu {
// Fixed terminal quarantine. Installed CUDA custody is held in
// manual storage so destroying a terminal shell never runs unsafe CUDA
// destruction on its destructor thread. Ordinary retryable cleanup stays with
// its resource owner and never enters this object. The application supplies
// the exact capacity derived from its own topology.
/// Provide fixed-capacity quarantine for CUDA resources whose destruction is unsafe.
class TerminalCudaRetirementOwner final : public TerminalCudaRetirementAuthority {
public:
  /// Allocate one through 64 slots, rejecting capacities outside that range.
  explicit TerminalCudaRetirementOwner(std::size_t capacity);
  /// Keep each reservation pool under a single issuer.
  TerminalCudaRetirementOwner(const TerminalCudaRetirementOwner&) = delete;
  /// Prevent overwriting live slot generations with another pool.
  TerminalCudaRetirementOwner& operator=(const TerminalCudaRetirementOwner&) = delete;
  /// Leave installed references undestroyed to avoid unsafe CUDA teardown.
  ~TerminalCudaRetirementOwner() noexcept;
  /// Read the terminal flag without reserving a slot.
  [[nodiscard]] bool admission_open() const noexcept override;
  /// Reserve a free slot with a fresh generation or return no lease.
  [[nodiscard]] std::optional<TerminalCudaRetirementLease> Reserve() noexcept override;
  /// Reject new admissions immediately while allowing existing leases to install custody.
  void CloseAdmission(cudaError_t failure) noexcept;
  /// Snapshot slot counts and the earliest failure under the owner lock.
  [[nodiscard]] TerminalCudaRetirementFact fact() const noexcept override;

private:
  /// Upper bound on the number of allocatable quarantine slots.
  static constexpr std::uint8_t kMaximumCapacity = 64U;
  /// Distinguish reusable storage, an outstanding lease and permanent retention.
  enum class SlotPhase : std::uint8_t {
    /// No lease or resource occupies this slot.
    Free,
    /// An outstanding lease can still return or fill the slot.
    Reserved,
    /// Custody is retained permanently and the slot cannot be reused.
    Installed
  };

  /// Keep one manual custody location and its reservation identity.
  struct Slot final {
    /// Aligned bytes whose contents deliberately bypass automatic CUDA resource destruction.
    alignas(
        TerminalCudaCustody) std::array<std::byte, sizeof(TerminalCudaCustody)> custody_storage{};
    /// Nonzero identity assigned when this slot was most recently reserved.
    std::uint64_t generation = 0U;
    /// CUDA result supplied when installing the retained resources.
    cudaError_t failure = cudaSuccess;
    /// Current ownership state, initially available.
    SlotPhase phase = SlotPhase::Free;
    /// Return the aligned construction address before custody begins its lifetime.
    [[nodiscard]] TerminalCudaCustody* uninitialized_custody() noexcept;
  };
  friend class InlineCudaRetirement;

  /// Borrow one caller-provided slot without allocating a pool.
  explicit TerminalCudaRetirementOwner(Slot& slot) noexcept : slots_(&slot, 1U) {}

  /// Return only a matching live reservation, ignoring stale releases.
  void Release(std::size_t, std::uint64_t) noexcept override;
  /// Retain custody and close admission, terminating on inconsistent slot identity.
  void Install(std::size_t, std::uint64_t, TerminalCudaCustody&&, cudaError_t) noexcept override;
  /// Serialize slot transitions, accounting and failure recording.
  mutable std::mutex mutex_{};
  /// Own dynamic slot storage for capacity-based construction.
  std::unique_ptr<Slot[]> allocated_{};
  /// View the active set of allocated or externally supplied slots.
  std::span<Slot> slots_;
  /// Counter advanced for each reservation, skipping zero on wraparound.
  std::uint64_t next_generation_ = 1U;
  /// Earliest terminal error retained across later failures.
  cudaError_t first_failure_ = cudaSuccess;
  /// Publish admission closure to concurrent reservation attempts.
  std::atomic<bool> terminal_{false};
  /// Count leased slots awaiting return or installation.
  std::uint8_t reservations_ = 0U;
  /// Count installed resources excluded from ordinary destruction.
  std::uint8_t occupancy_ = 0U;
};

/// Provide a stable private retirement slot without allocating a separate array.
class InlineCudaRetirement {
  /// Keep backing storage alive until after the authority is destroyed.
  TerminalCudaRetirementOwner::Slot slot_{};

public:
  /// Connect the embedded slot to its single-slot owner.
  InlineCudaRetirement() = default;
  /// Keep the embedded slot at the address known to its owner.
  InlineCudaRetirement(const InlineCudaRetirement&) = delete;
  /// Prevent rebinding the private authority through assignment.
  InlineCudaRetirement& operator=(const InlineCudaRetirement&) = delete;
  /// Expose reservation and admission control over the embedded slot.
  TerminalCudaRetirementOwner owner{slot_};
};

/// Reserve a private terminal slot immediately during resource construction. Drop the unused lease
/// while the owner and slot are still alive.
struct ReservedCudaRetirement final : InlineCudaRetirement {
  /// Fail construction if the private reservation cannot be acquired.
  ReservedCudaRetirement() = default;
  /// Hold the initial reservation until consumed or automatically returned before owner
  /// destruction.
  TerminalCudaRetirementLease lease = ReserveTerminalCudaLease(owner);

  /// Drop the supplied shared reference after successful completion or quarantine it on failure.
  template <class T>
  void ReleaseOrQuarantine(std::shared_ptr<T>&& resources, cudaError_t completion) noexcept {
    if (completion == cudaSuccess)
      resources.reset();
    else
      std::move(lease).Install(TerminalCudaCustody::Share(std::move(resources)), completion);
  }
};
}  // namespace mmltk::frameworks::gpu
