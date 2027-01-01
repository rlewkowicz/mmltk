#pragma once
#include <ATen/ATen.h>
#include <cstddef>
#include <memory>
#include <span>

namespace mmltk::backend::ml::cuda {
/// Reuses ordinal storage for one immutable serialization snapshot, requiring readers to release
/// views before the next boundary. Reserve the entire boundary before staging and wait for
/// completion before CPU access. Each device joins its selected producer stream, so settle any
/// other producers before reservation.
class TensorReadbackBuffers final {
public:
  /// Create an inactive owner with reserved custody for failed transfers.
  TensorReadbackBuffers();
  /// Attempt settlement without throwing and keep unresolved device work under terminal custody.
  ~TensorReadbackBuffers() noexcept;
  /// Prevent copying an owner with pending DMA and serializer views.
  TensorReadbackBuffers(const TensorReadbackBuffers&) = delete;
  /// Prohibit replacing active readback storage by assignment.
  TensorReadbackBuffers& operator=(const TensorReadbackBuffers&) = delete;
  /// Open one snapshot and reject overlapping boundaries or closed admission.
  void Begin();
  /// Reserve strided, unquantized CPU or CUDA inputs before staging, capturing each device's
  /// current producer after callers settle other streams.
  void Reserve(std::span<const at::Tensor> sources, std::size_t first_slot = 0);
  /// Stage a reserved ordinal once, keeping borrowed CPU inputs immutable and requiring Complete
  /// before reading CUDA results.
  [[nodiscard]] at::Tensor Stage(std::size_t slot);
  /// Freeze before staging borrowed CPU views, copying them into exact-size storage and completing
  /// transfers before producers may mutate input.
  void Freeze();
  /// Wait for all submitted copies and close admission on unprovable CUDA settlement.
  void Complete();
  /// End the snapshot after destroying serializer readers and retain capacity for the next
  /// boundary.
  void Release();
  /// End the snapshot and free reusable transfer storage, reporting outstanding readers or page
  /// release failures.
  void ReleaseSettled();
  /// Sum reserved pinned host bytes without counting device scratch or ordinary CPU copies.
  [[nodiscard]] std::size_t capacity_bytes() const noexcept;
  /// Report whether admission remains open after settling prior readbacks.
  [[nodiscard]] bool admission_open() const noexcept;

private:
  struct Impl;
  /// Owns reusable snapshot and CUDA state behind the public readback interface.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::ml::cuda
