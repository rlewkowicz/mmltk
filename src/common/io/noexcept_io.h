#pragma once
#include <string_view>

namespace mmltk::common::io {
/// Retry interrupted and partial writes until all bytes reach the borrowed descriptor, returning
/// false on zero progress or another error.
[[nodiscard]] bool try_write_all_noexcept(int fd, std::string_view data) noexcept;
/// Attempt to write every byte to the borrowed descriptor and silently stop on an unrecoverable
/// write failure.
void write_all_noexcept(int fd, std::string_view data) noexcept;
}  // namespace mmltk::common::io
