#pragma once
#include <cuda_runtime_api.h>
#include <cstdint>
#include "common/io/scoped_fd.h"

namespace mmltk::frameworks::gpu {
/// Fixture access to GPU internals needed for isolated interoperability checks.
namespace test_support {
/// Permit test-controlled import outcomes at the graphics timeline boundary.
struct ExternalGraphicsTimelineTestAccess;
}  // namespace test_support

/// Own a CUDA-imported graphics timeline for asynchronous ready and release fences.
class ExternalGraphicsTimeline final {
public:
  /// Start with no imported semaphore.
  ExternalGraphicsTimeline() noexcept = default;
  /// Consume a timeline descriptor, transferring it to CUDA on successful import or throwing.
  explicit ExternalGraphicsTimeline(mmltk::common::io::ScopedFd descriptor);
  /// Attempt to destroy any imported semaphore without throwing.
  ~ExternalGraphicsTimeline() noexcept;
  /// Keep destruction responsibility with one timeline owner.
  ExternalGraphicsTimeline(const ExternalGraphicsTimeline&) = delete;
  /// Prevent copying an imported handle over another timeline.
  ExternalGraphicsTimeline& operator=(const ExternalGraphicsTimeline&) = delete;
  /// Transfer the imported semaphore and clear the source.
  ExternalGraphicsTimeline(ExternalGraphicsTimeline&&) noexcept;
  /// Release the destination's semaphore before taking the source's handle.
  ExternalGraphicsTimeline& operator=(ExternalGraphicsTimeline&&) noexcept;
  /// Test whether the timeline currently owns a semaphore.
  [[nodiscard]] bool valid() const noexcept;
  /// Clear ownership and return the destruction status, succeeding when already empty.
  [[nodiscard]] cudaError_t Release() noexcept;
  /// Queue a signal on a nonnull stream, rejecting zero and the maximum fence value.
  void SignalReady(cudaStream_t, std::uint64_t ready_value);
  /// Queue a release wait on a nonnull stream for a fence value greater than one.
  void WaitForRelease(cudaStream_t, std::uint64_t release_value);

private:
  /// Import a native descriptor into CUDA and report the runtime result.
  using ImportOperation = cudaError_t (*)(cudaExternalSemaphore_t*,
                                          const cudaExternalSemaphoreHandleDesc*);
  /// Use the provided import callback, rejecting invalid descriptors or empty successful results.
  ExternalGraphicsTimeline(mmltk::common::io::ScopedFd, ImportOperation);
  /// Imported semaphore retained until explicit release, transfer or destruction.
  cudaExternalSemaphore_t semaphore_ = nullptr;
  friend struct test_support::ExternalGraphicsTimelineTestAccess;
};
}  // namespace mmltk::frameworks::gpu
