#pragma once
#include <cstdint>
#include <sys/types.h>

namespace mmltk::common::io {

/// Write one to a borrowed eventfd, retrying interrupted writes.
/// @return True after a full write or EAGAIN on a saturated nonblocking counter.
/// An invalid descriptor or any other write failure returns false.
[[nodiscard]] bool signal_event_fd(int descriptor) noexcept;

/// Outcome of one counter read, including enough information to distinguish
/// a complete count, a short read and an error.
struct CounterRead final {
  /// Counter value. Use it only after a full eight-byte read.
  std::uint64_t count = 0U;
  /// Number of bytes read, zero at end of input or -1 on failure.
  ssize_t bytes = -1;
  /// Captured errno for a failed read, otherwise zero.
  int error = 0;
};

/// Read a 64-bit counter from a borrowed descriptor, retrying only EINTR.
/// Inspect the returned byte count and error before applying the caller's
/// policy for a short read, an empty nonblocking counter or another failure.
[[nodiscard]] CounterRead read_counter_fd(int descriptor) noexcept;

/// Consume complete counter reads until the first short read or error.
/// Use a nonblocking eventfd so an empty counter ends the drain. A negative
/// descriptor is ignored. This operation discards the counts and any error.
void drain_event_fd(int descriptor) noexcept;
}  // namespace mmltk::common::io
