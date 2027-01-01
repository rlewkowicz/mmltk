#pragma once
#include <poll.h>
#include <span>

namespace mmltk::common::io {

/// Wait for events, restarting the entire timeout after each interruption.
/// @param descriptors Borrowed poll entries. Inspect revents for the result on each descriptor.
/// @param timeout Milliseconds per attempt. Zero checks immediately and a negative value waits
/// indefinitely. Repeated interruptions can extend the elapsed wait.
/// @return Number of entries reporting events, zero on timeout or -1 with errno set on failure.
[[nodiscard]] int poll_descriptors(std::span<pollfd> descriptors, int timeout = -1) noexcept;
}  // namespace mmltk::common::io
