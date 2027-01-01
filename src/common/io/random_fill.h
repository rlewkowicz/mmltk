#pragma once
#include <cstddef>
#include <cstdint>
#include <span>

namespace mmltk::common::io {
/// Distinguish complete random data from a stalled read or a system failure.
enum class RandomFillResult : std::uint8_t {
  /// The entire requested span is initialized, including a zero-length request.
  Complete,
  /// The kernel returned zero before completion and errno was set to EIO.
  NoProgress,
  /// A system error other than interruption stopped the fill, with its value in errno.
  Failed
};
/// Fill the span from the kernel random source, retrying interruptions. An unsuccessful result can
/// leave a partially written span. Failure sets errno, using EIO if a read makes no progress.
[[nodiscard]] RandomFillResult fill_random(std::span<std::byte> bytes) noexcept;
}  // namespace mmltk::common::io
