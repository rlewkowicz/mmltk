#pragma once
#include <cstdint>

namespace mmltk::backend::data {
struct __attribute__((packed)) RLEPair {
 std::uint32_t start;
 std::uint32_t length;
};
static_assert(sizeof(RLEPair) == 8, "RLEPair must be 8 bytes");
static_assert(alignof(RLEPair) == 1);
}  // namespace mmltk::backend::data
