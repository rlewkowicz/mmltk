#pragma once
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <cuda_runtime_api.h>
#include "frameworks/gpu/image/image_types.h"
#include "backend/imaging/explore/detail/explore_render_cuda_abi.h"
#include <cstring>
#include <span>
#include <type_traits>

namespace mmltk::controller::explore_detail {
/// Describes a contiguous range within a larger storage layout.
struct StorageSpan final {
  /// Gives the starting position in the containing layout's units.
  std::size_t offset = 0U;
  /// Counts entries belonging to the selected range.
  std::size_t count = 0U;
};

/// Rounds up to a nonzero alignment, requiring the padded size to fit in the host size type.
[[nodiscard]] constexpr std::size_t align_up(const std::size_t value,
                                             const std::size_t alignment) noexcept {
  return (value + alignment - 1U) / alignment * alignment;
}

/// Loads a trivially copyable value at a valid payload byte offset.
template <class Value>
[[nodiscard]] Value load_payload(const void* const payload, const std::size_t offset) noexcept {
  static_assert(std::is_trivially_copyable_v<Value>);
  Value value{};
  std::memcpy(&value, static_cast<const std::byte*>(payload) + offset, sizeof(Value));
  return value;
}

/// Writes one trivially copyable value into caller-provided payload bytes.
template <class Value>
void store_payload(void* const payload, const std::size_t offset, const Value& value) noexcept {
  static_assert(std::is_trivially_copyable_v<Value>);
  std::memcpy(static_cast<std::byte*>(payload) + offset, &value, sizeof(Value));
}

/// Copies contiguous values into a byte range, skipping empty spans.
template <class Value, std::size_t Extent>
void store_payload(void* const payload, const std::size_t offset,
                   const std::span<Value, Extent> values) noexcept {
  static_assert(std::is_trivially_copyable_v<Value>);
  if (!values.empty())
    std::memcpy(static_cast<std::byte*>(payload) + offset, values.data(), values.size_bytes());
}

/// Throws the supplied diagnostic when a CUDA operation fails.
inline void ensure_gallery_cuda(cudaError_t status, const char* detail) {
  if (status != cudaSuccess)
    throw std::runtime_error(detail);
}

/// Projects a borrowed plane's address, pitch in bytes and pixel dimensions into renderer format.
[[nodiscard]] inline mmltk::backend::imaging::explore::detail::ExploreRenderTargetViewAbi
gallery_target(mmltk::frameworks::gpu::ImagePlaneView target) {
  return {.data = reinterpret_cast<std::uint8_t*>(target.data),
          .pitch_bytes = target.descriptor.pitch_bytes,
          .width = target.descriptor.width,
          .height = target.descriptor.height};
}
}  // namespace mmltk::controller::explore_detail
