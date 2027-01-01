#pragma once
#include <cstdint>
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::media::live {
/// Address a single captured Live frame across restarts of the source.
struct LiveFrameId final {
  /// Distinguish capture runs that may reuse sequence numbers.
  std::uint64_t session = 0U;
  /// Identify the frame within the capture run, reserving zero for absence.
  std::uint64_t sequence = 0U;

  /// Require both a nonzero session and a nonzero sequence.
  [[nodiscard]] constexpr bool valid() const noexcept { return session != 0U && sequence != 0U; }

  /// Match the complete capture identity including its session.
  bool operator==(const LiveFrameId&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(LiveFrameId)
}  // namespace mmltk::backend::media::live
