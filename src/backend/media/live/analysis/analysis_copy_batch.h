#pragma once
#include <array>
#include <cstddef>
#include <cuda_runtime_api.h>

/// Contains internal helpers for ordering Live transfers and coordinating frame owners.
namespace mmltk::backend::media::live::detail {
/// Pairs a bounded sequence of borrowed sources with destinations that pacing may reserve later.
template <std::size_t Capacity>
class AnalysisCopyBatch final {
public:
  /// Append a nonempty source range and permanently invalidate the batch on overflow or a missing
  /// range.
  void Stage(const void* source, std::size_t bytes) noexcept {
    if (staged_ == Capacity || !source || !bytes) {
      invalid_ = true;
      return;
    }
    sources_[staged_] = source;
    sizes_[staged_++] = bytes;
  }

  /// Assign the next staged source a destination, rejecting null or excess bindings.
  void Bind(void* destination) noexcept {
    if (bound_ >= staged_ || !destination) {
      invalid_ = true;
      return;
    }
    destinations_[bound_++] = destination;
  }

  /// Count staged sources including any still awaiting destinations.
  [[nodiscard]] std::size_t size() const noexcept { return staged_; }

  /// Require a valid destination for every source and no earlier staging error.
  [[nodiscard]] bool ready() const noexcept { return !invalid_ && bound_ == staged_; }

  /// Queue stream-ordered copies, returning success for an empty batch or invalid value for an
  /// incomplete plan.
  [[nodiscard]] cudaError_t Submit(cudaStream_t stream) noexcept {
    if (!ready())
      return cudaErrorInvalidValue;
    if (!staged_)
      return cudaSuccess;
    cudaMemcpyAttributes attributes{};
    attributes.srcAccessOrder = cudaMemcpySrcAccessOrderStream;
    std::size_t offset{};
    return cudaMemcpyBatchAsync(destinations_.data(), sources_.data(), sizes_.data(), staged_,
                                &attributes, &offset, 1, stream);
  }

private:
  /// Borrows each writable byte range through stream completion.
  std::array<void*, Capacity> destinations_;
  /// Borrows input ranges in staging order until the stream has consumed them.
  std::array<const void*, Capacity> sources_;
  /// Records the transfer length in bytes for each accepted range.
  std::array<std::size_t, Capacity> sizes_;
  /// Indexes the next source slot within the fixed bound.
  std::size_t staged_{};
  /// Counts the leading sources already assigned output storage.
  std::size_t bound_{};
  /// Latches a rejected range or binding to prevent partial submission.
  bool invalid_{};
};
}  // namespace mmltk::backend::media::live::detail
