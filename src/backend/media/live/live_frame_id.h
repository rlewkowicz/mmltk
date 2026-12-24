#pragma once
#include <cstdint>
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::media::live {
struct LiveFrameId final {
 std::uint64_t session = 0U;
 std::uint64_t sequence = 0U;
 [[nodiscard]] constexpr bool valid() const noexcept { return session != 0U && sequence != 0U; }
 bool operator==(const LiveFrameId&) const noexcept = default;
};
MMLTK_REFLECT_FIELDS(LiveFrameId)
}  // namespace mmltk::backend::media::live
