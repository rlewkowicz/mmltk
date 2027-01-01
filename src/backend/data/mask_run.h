#pragma once
#include <cstdint>

namespace mmltk::backend::data {
/// One run in a binary mask. Each instance owns ordered, disjoint runs
/// contained within its compiled image.
struct __attribute__((packed)) RLEPair {
  /// Zero-based row-major pixel index at the start of the run.
  std::uint32_t start;
  /// Positive number of consecutive foreground pixels.
  std::uint32_t length;
};

static_assert(sizeof(RLEPair) == 8, "RLEPair must be 8 bytes");
static_assert(alignof(RLEPair) == 1);
}  // namespace mmltk::backend::data
