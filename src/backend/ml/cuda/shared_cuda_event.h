#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"

namespace mmltk::backend::ml::cuda {
/// Owns a fixed set of untimed device events whose recordings can be leased across stream waits.
class CudaEventPool final {
  struct State;

  /// Identifies one recording independently of later reuse of the same event.
  struct Ticket final {
    /// Indexes the event within its owning pool.
    std::uint16_t slot = 0;
    /// Distinguishes this recording from older tickets for the same index.
    std::uint64_t generation = 0;
  };

public:
  /// Limits each pool to sixty-four reusable event slots.
  static constexpr std::size_t max_capacity = 64U;

  /// Gives one move-only holder the right to enqueue waits before retirement.
  class Lease final {
  public:
    /// Construct an empty lease with no recording to retire.
    Lease() noexcept = default;
    /// Queue an outstanding recording for retirement without throwing during cleanup.
    ~Lease() noexcept;
    /// Prevent two holders from retiring the same recording.
    Lease(const Lease&) = delete;
    /// Forbid replacing ownership by copying another lease.
    Lease& operator=(const Lease&) = delete;
    /// Transfer the ticket and shared state, leaving the source empty.
    Lease(Lease&&) noexcept = default;
    /// Abandon any previous ticket before taking ownership from another lease.
    Lease& operator=(Lease&& other) noexcept;
    /// Enqueue a device-side stream wait and use the context label for CUDA failures, rejecting
    /// retired tickets.
    void wait(std::uintptr_t stream, const char* context) const;
    /// Return the recording for deferred reuse and reject repeated retirement.
    void retire();
    /// Check whether the lease still retains its pool state independently of pool shutdown.
    [[nodiscard]] explicit operator bool() const noexcept;

  private:
    friend class CudaEventPool;
    /// Bind a newly admitted ticket to its shared owner.
    Lease(std::shared_ptr<State> state, Ticket ticket) noexcept;
    /// Keeps the ticket validator alive even after the pool closes.
    std::shared_ptr<State> state_;
    /// Names the exact generation that this holder can wait on or return.
    Ticket ticket_{};
  };

  /// Create one to sixty-four events on a nonnegative device, throwing on invalid bounds or CUDA
  /// failure.
  CudaEventPool(int device, std::size_t capacity);
  /// Close admission and settle outstanding event resources even if leases still retain state.
  ~CudaEventPool() noexcept;
  /// Keep event ownership unique by disallowing pool copies.
  CudaEventPool(const CudaEventPool&) = delete;
  /// Prevent overwriting a pool that may still have live recordings.
  CudaEventPool& operator=(const CudaEventPool&) = delete;
  /// Preserve the address of the pool's inline retirement owner.
  CudaEventPool(CudaEventPool&&) = delete;
  /// Forbid transferring a live retirement reservation between pools.
  CudaEventPool& operator=(CudaEventPool&&) = delete;
  /// Lease a recording or return empty on saturation, throwing on closed admission, generation
  /// exhaustion or CUDA failure.
  [[nodiscard]] std::optional<Lease> record(std::uintptr_t stream, const char* context);
  /// Report the device on which this pool created its event handles.
  [[nodiscard]] int device() const noexcept;
  /// Report the configured event count independently of current lease usage.
  [[nodiscard]] std::size_t capacity() const noexcept;

private:
  /// Owns the retirement reservation settled before pool destruction even when leases retain closed
  /// state.
  mmltk::frameworks::gpu::InlineCudaRetirement retirement_;
  /// Shares event slots and shutdown synchronization with each lease.
  std::shared_ptr<State> state_;
};
}  // namespace mmltk::backend::ml::cuda
