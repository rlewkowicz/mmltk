#include "random_fill.h"
#include <cerrno>
#include <sys/random.h>

namespace mmltk::common::io {
RandomFillResult fill_random(std::span<std::byte> bytes) noexcept {
  while (!bytes.empty()) {
    const auto count = ::getrandom(bytes.data(), bytes.size(), 0);
    if (count < 0) {
      if (errno == EINTR)
        continue;
      return RandomFillResult::Failed;
    }
    if (count == 0) {
      errno = EIO;
      return RandomFillResult::NoProgress;
    }
    bytes = bytes.subspan(static_cast<std::size_t>(count));
  }
  return RandomFillResult::Complete;
}
}  // namespace mmltk::common::io
