#pragma once
#include <cstdint>
#include <mutex>

namespace mmltk::frameworks::gpu {
/// Issue unique nonzero image revisions across runtimes sharing the sequence.
class ImageProductRevisionSequence final {
public:
  /// Start at the supplied revision or one by default, rejecting zero.
  explicit ImageProductRevisionSequence(std::uint64_t next = 1U);
  /// Return the next revision under lock, throwing before wraparound.
  [[nodiscard]] std::uint64_t Take();

private:
  /// Serialize revision issuance across concurrent publishers.
  std::mutex mutex_;
  /// Next value to issue before advancing the sequence.
  std::uint64_t next_;
};
}  // namespace mmltk::frameworks::gpu
