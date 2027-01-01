#pragma once
#include <cuda_runtime_api.h>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <utility>
#include "cuda_custody_status.h"

namespace mmltk::frameworks::gpu {
/// Identify which step prevented a replacement from becoming active.
enum class CudaReplacementStage : std::uint8_t {
  /// No replacement step was identified as failing.
  None,
  /// A usable candidate could not be obtained.
  Allocation,
  /// Releasing the incumbent prevented adoption of the candidate.
  Promotion
};

/// Combine release disposition, failed replacement stage and original CUDA status.
struct CudaReleaseReceipt final {
  /// Whether cleanup completed, remains retryable or cannot be established.
  CudaFailureDisposition disposition = CudaFailureDisposition::Released;
  /// Replacement step responsible for the failure, if applicable.
  CudaReplacementStage failed_stage = CudaReplacementStage::None;
  /// Original runtime status before classification.
  cudaError_t failure = cudaSuccess;

  /// Distinguish candidate allocation failures from failed promotion.
  [[nodiscard]] bool allocation_failed() const noexcept {
    return failed_stage == CudaReplacementStage::Allocation;
  }

  /// Test for successful completion of the requested operation.
  [[nodiscard]] bool released() const noexcept {
    return disposition == CudaFailureDisposition::Released;
  }
};

/// Classify a CUDA result without assigning a replacement stage.
[[nodiscard]] constexpr CudaReleaseReceipt cuda_release_receipt(const cudaError_t status) noexcept {
  return {.disposition = cuda_failure_disposition(status), .failure = status};
}

// Sole identity owner for one reusable high-water allocation. A replacement
// is adopted only after the incumbent release succeeds. A retryable incumbent
// release retains that incumbent and transfers the candidate to the one
// pending slot. Terminal teardown releases pending, candidate, and active
// identities in that order, exactly once each.
/// Keep one reusable allocation active until replacement succeeds, retaining failed releases for
/// explicit cleanup.
template <class Handle>
class CudaHighWaterAllocation final {
public:
  /// Begin without an active, proposed or pending handle.
  CudaHighWaterAllocation() noexcept = default;
  /// Keep release responsibility unique to this allocation owner.
  CudaHighWaterAllocation(const CudaHighWaterAllocation&) = delete;
  /// Prevent an assignment from duplicating retained handles.
  CudaHighWaterAllocation& operator=(const CudaHighWaterAllocation&) = delete;
  /// Keep the owner stable during multi-stage replacement.
  CudaHighWaterAllocation(CudaHighWaterAllocation&&) = delete;
  /// Forbid transferring unresolved releases into another owner.
  CudaHighWaterAllocation& operator=(CudaHighWaterAllocation&&) = delete;

  /// Borrow the committed handle or obtain its empty value.
  [[nodiscard]] Handle active() const noexcept { return active_; }

  /// Inspect storage awaiting promotion without changing ownership.
  [[nodiscard]] Handle candidate() const noexcept { return candidate_; }

  /// Inspect the rejected candidate retained for cleanup after a retryable failure.
  [[nodiscard]] Handle pending_release() const noexcept { return pending_; }

  /// Require all three handle slots to be empty.
  [[nodiscard]] bool empty() const noexcept {
    return active_ == Handle{} && candidate_ == Handle{} && pending_ == Handle{};
  }

  /// Allow allocation only when both replacement slots are free.
  [[nodiscard]] bool replacement_available() const noexcept {
    return candidate_ == Handle{} && pending_ == Handle{};
  }

  /// Stage a nonempty handle, reporting not-ready while earlier replacement work remains.
  template <class Allocate>
  [[nodiscard]] CudaReleaseReceipt AllocateCandidate(Allocate&& allocate) noexcept {
    if (!replacement_available())
      return {.disposition = CudaFailureDisposition::Retryable, .failure = cudaErrorNotReady};
    Handle replacement{};
    const cudaError_t status = allocate(replacement);
    if (status != cudaSuccess)
      return cuda_release_receipt(status);
    if (replacement == Handle{})
      return {.disposition = CudaFailureDisposition::Retryable, .failure = cudaErrorInvalidValue};
    candidate_ = replacement;
    return {};
  }

  /// Adopt the candidate only after incumbent release succeeds, deferring candidate cleanup on
  /// retryable failure.
  template <class Release>
  [[nodiscard]] CudaReleaseReceipt PromoteCandidate(Release&& release) noexcept {
    if (candidate_ == Handle{})
      return {};
    if (active_ == Handle{}) {
      active_ = std::exchange(candidate_, Handle{});
      return {};
    }
    const CudaReleaseReceipt receipt = cuda_release_receipt(release(active_));
    if (receipt.released()) {
      active_ = std::exchange(candidate_, Handle{});
    } else if (receipt.disposition == CudaFailureDisposition::Retryable && pending_ == Handle{}) {
      pending_ = std::exchange(candidate_, Handle{});
    }
    return receipt;
  }

  /// Allocate and immediately promote, reporting the first failing stage.
  template <class Allocate, class Release>
    requires std::invocable<Allocate&, Handle&> && std::invocable<Release&, Handle&>
  [[nodiscard]] CudaReleaseReceipt Replace(Allocate&& allocate, Release&& release) noexcept {
    auto receipt = AllocateCandidate(allocate);
    if (!receipt.released()) {
      receipt.failed_stage = CudaReplacementStage::Allocation;
      return receipt;
    }
    receipt = PromoteCandidate(release);
    if (!receipt.released())
      receipt.failed_stage = CudaReplacementStage::Promotion;
    return receipt;
  }

  /// Update capacity in the allocator's units only after successful promotion.
  template <class Allocate, class Release>
    requires std::invocable<Allocate&, Handle&, const std::size_t&> &&
             std::invocable<Release&, Handle&>
  [[nodiscard]] CudaReleaseReceipt Replace(std::size_t& capacity, const std::size_t next,
                                           Allocate&& allocate, Release&& release) noexcept {
    const auto receipt = Replace([&](Handle& handle) { return allocate(handle, next); }, release);
    if (receipt.released())
      capacity = next;
    return receipt;
  }

  /// Replace CUDA device storage and commit its new byte capacity on success.
  [[nodiscard]] CudaReleaseReceipt ReplaceDeviceBytes(std::size_t& capacity,
                                                      const std::size_t bytes) noexcept
    requires std::same_as<Handle, void*>
  {
    return Replace(
        capacity, bytes,
        [](void*& address, std::size_t size) { return cudaMalloc(&address, size); }, cudaFree);
  }

  /// Retry release of the rejected candidate, retaining it on failure.
  template <class Release>
  [[nodiscard]] CudaReleaseReceipt RetryPending(Release&& release) noexcept {
    return ReleaseHandle(pending_, release);
  }

  /// Release the incumbent alone and clear its handle only on success.
  template <class Release>
  [[nodiscard]] CudaReleaseReceipt ReleaseActive(Release&& release) noexcept {
    return ReleaseHandle(active_, release);
  }

  /// Release pending storage before the candidate, stopping at the first failure.
  template <class Release>
  [[nodiscard]] CudaReleaseReceipt ReleaseReplacement(Release&& release) noexcept {
    const auto pending = RetryPending(release);
    return pending.released() ? ReleaseHandle(candidate_, release) : pending;
  }

  /// Drain replacement storage before releasing the active allocation.
  template <class Release>
  [[nodiscard]] CudaReleaseReceipt ReleaseAll(Release&& release) noexcept {
    const auto replacement = ReleaseReplacement(release);
    return replacement.released() ? ReleaseActive(release) : replacement;
  }

private:
  /// Skip empty handles and clear ownership only after confirmed release.
  template <class Release>
  static CudaReleaseReceipt ReleaseHandle(Handle& handle, Release& release) noexcept {
    if (handle == Handle{})
      return {};
    const auto receipt = cuda_release_receipt(release(handle));
    if (receipt.released())
      handle = Handle{};
    return receipt;
  }

  /// Committed storage available to the resource owner.
  Handle active_{};
  /// New allocation held separately until promotion.
  Handle candidate_{};
  /// Single cleanup slot blocking replacement until release succeeds.
  Handle pending_{};
};
}  // namespace mmltk::frameworks::gpu
