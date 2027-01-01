#pragma once
#include <cstddef>

namespace mmltk::controller::presentation::detail {
/// Application metadata limit per workspace frame, in bytes before graphics framing.
inline constexpr std::size_t kWorkspaceMetadataByteCapacity = 16U * 1024U * 1024U + 4096U;
}  // namespace mmltk::controller::presentation::detail
