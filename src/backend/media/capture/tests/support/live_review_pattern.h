#pragma once
#include <array>
#include <cstdint>

namespace mmltk::backend::media::capture::test_support {
// The centered crop contains both the selection and the monitor sequence marker.
inline std::array<std::uint8_t, 3> review_pattern_pixel(unsigned width, unsigned height, unsigned x,
                                                        unsigned y,
                                                        std::array<std::uint8_t, 3> base) noexcept {
  const int dx = static_cast<int>(x) - static_cast<int>(width / 2) + 96;
  const int dy = static_cast<int>(y) - static_cast<int>(height / 2) + 80;
  const bool horizontal = dx >= -32 && dx <= 32 && dy >= -6 && dy <= 6;
  const bool vertical = dy >= -32 && dy <= 32 && dx >= -6 && dx <= 6;
  if (horizontal && vertical)
    return {0, 0, 255};
  if (horizontal || vertical)
    return dx < 0 || dy < 0 ? std::array<std::uint8_t, 3>{8, 0, 255}
                            : std::array<std::uint8_t, 3>{0, 8, 255};
  if (dx >= 46 && dx <= 58 && dy >= -6 && dy <= 6)
    return {0, 0, 255};
  if (dx >= -40 && dx <= 66 && dy >= -40 && dy <= 40)
    return {28, 24, 16};
  return base;
}
}  // namespace mmltk::backend::media::capture::test_support
