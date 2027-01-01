#pragma once
#include <ATen/ATen.h>
#include <cstddef>
#include <cuda.h>
#include <memory>
#include <source_location>
#include "frameworks/gpu/memory/pinned_host_buffer.h"

/// Bridges LibTorch tensors to CUDA device ownership, stream scopes and host readback.
namespace mmltk::backend::ml::cuda {
/// Back CPU tensor views with registered host storage that survives the original owner and exposes
/// only active elements.
class NumaHostTensor final {
public:
  /// Resolve a negative device from CUDA and require a current context before acquiring local
  /// pinned storage.
  explicit NumaHostTensor(
      int device, std::shared_ptr<void> context_custody = {},
      std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement = {},
      mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations = {},
      std::source_location location = std::source_location::current());
  /// Return a typed view of shared pinned storage, rejecting negative or overflowing shapes and
  /// preserving existing views across growth.
  [[nodiscard]] at::Tensor view(at::IntArrayRef shape, at::ScalarType dtype);
  /// Report the reserved host extent in bytes independently of the active shape.
  [[nodiscard]] std::size_t capacity_bytes() const noexcept;
  /// After CUDA work completes, release pages or return not-ready while escaped views still hold
  /// storage.
  [[nodiscard]] CUresult ReleaseSettled() noexcept;

private:
  /// Shares responsibility for registered buffers whose release cannot be confirmed.
  std::shared_ptr<mmltk::frameworks::gpu::TerminalCudaRetirementOwner> retirement_;
  /// Supplies host page registration and release operations for this owner and replacements.
  mmltk::frameworks::gpu::PinnedHostBuffer::Operations operations_;
  /// Remembers the resolved CUDA ordinal used to choose memory placement.
  int device_;
  /// Extends caller-supplied context ownership through the lifetime of escaped tensor views.
  std::shared_ptr<void> context_custody_;
  /// Shares the current registered buffer with the tensors viewing its bytes.
  std::shared_ptr<mmltk::frameworks::gpu::PinnedHostBuffer> storage_;
};

/// Allocate an uninitialized CPU tensor with pinned storage local to the chosen CUDA device.
[[nodiscard]] at::Tensor numa_empty(
    at::IntArrayRef shape, at::ScalarType dtype, int device = -1,
    std::source_location location = std::source_location::current());
/// Return non-CUDA input unchanged or copy to local pinned storage and synchronize the source
/// stream.
[[nodiscard]] at::Tensor numa_readback(const at::Tensor& source);
}  // namespace mmltk::backend::ml::cuda
