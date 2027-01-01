#pragma once
#include "frameworks/gpu/cuda/cuda_high_water_allocation.h"
#include "frameworks/gpu/memory/pinned_host_buffer.h"
#include <cuda_runtime_api.h>
#include <cstddef>
#include <memory>

namespace mmltk::backend::media::live {
class LiveDetectionCompletion;
struct LiveFrameDecisions;

/// Caches ownership identity without retaining either input, leaving actual pointer verification to
/// enqueue.
struct LiveDrawingIdentity final {
  /// Remembers the completion's shared ownership identity even after expiration.
  std::weak_ptr<const LiveDetectionCompletion> source;
  /// Identifies the immutable decision set used to prepare drawing data.
  std::weak_ptr<const LiveFrameDecisions> decisions;
  /// Compare shared ownership of candidate sources independently of stored pointer values.
  [[nodiscard]] bool SameSource(
      const std::shared_ptr<const LiveDetectionCompletion>&) const noexcept;
  /// Check whether cached and supplied decisions share a control block.
  [[nodiscard]] bool SameDecisions(const std::shared_ptr<const LiveFrameDecisions>&) const noexcept;
};

/// Pairs pinned upload memory with potentially larger device scratch, requiring settled prior draws
/// before growth or release.
class LiveDrawingStorage final {
public:
  /// Lazily acquire a pinned buffer for the current device and return a mutable borrow.
  [[nodiscard]] frameworks::gpu::PinnedHostBuffer& Pinned();
  /// Check host and device byte capacities independently without allocating.
  [[nodiscard]] bool Fits(std::size_t host_bytes, std::size_t device_bytes) const noexcept;
  /// Grow settled device storage when needed and report allocation or replacement failure.
  [[nodiscard]] frameworks::gpu::CudaReleaseReceipt PrepareDevice(std::size_t bytes) noexcept;

  /// Borrow a typed host pointer at a caller-checked aligned byte offset or return null without
  /// storage.
  template <class T>
  [[nodiscard]] T* Host(std::size_t offset = 0) const noexcept {
    auto* address = host_ ? static_cast<std::byte*>(host_->data()) : nullptr;
    return address ? reinterpret_cast<T*>(address + offset) : nullptr;
  }

  /// Borrow device storage at a caller-checked aligned byte offset or return null before
  /// allocation.
  template <class T>
  [[nodiscard]] T* Device(std::size_t offset = 0) const noexcept {
    return device_.active()
               ? reinterpret_cast<T*>(static_cast<std::byte*>(device_.active()) + offset)
               : nullptr;
  }

  /// Upload a bounded byte prefix on the stream, succeeding immediately for zero bytes.
  [[nodiscard]] cudaError_t Enqueue(std::size_t bytes, cudaStream_t stream) const noexcept;
  /// Release pinned storage after the caller proves prior transfers have completed.
  [[nodiscard]] cudaError_t ReleaseHost() noexcept;
  /// Free device allocations and reset capacity only when release succeeds.
  [[nodiscard]] cudaError_t ReleaseDevice() noexcept;

private:
  /// Retains pinned bytes through asynchronous drawing uploads.
  std::unique_ptr<frameworks::gpu::PinnedHostBuffer> host_;
  /// Keeps reusable device backing for packed data and optional scratch.
  frameworks::gpu::CudaHighWaterAllocation<void*> device_;
  /// Records the largest currently installed device allocation in bytes.
  std::size_t capacity_{};
};
}  // namespace mmltk::backend::media::live
