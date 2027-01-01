#pragma once
#include <cstdint>

namespace mmltk::common::system {
/// Return nanoseconds since the steady clock's unspecified epoch for measuring elapsed time.
[[nodiscard]] std::uint64_t steady_clock_now_ns() noexcept;
}  // namespace mmltk::common::system
