#pragma once
#include "common/types/cuda_qualifiers.h"
#include <cstdint>

namespace mmltk::common::math {
/// Mix a 64-bit seed deterministically for reproducible sampling on the host and device.
[[nodiscard]] MMLTK_HOST_DEVICE inline constexpr std::uint64_t deterministic_mix64(
    std::uint64_t value) noexcept {
  value += 0x9e3779b97f4a7c15ULL;
  value = (value ^ (value >> 30U)) * 0xbf58476d1ce4e5b9ULL;
  value = (value ^ (value >> 27U)) * 0x94d049bb133111ebULL;
  return value ^ (value >> 31U);
}
}  // namespace mmltk::common::math
