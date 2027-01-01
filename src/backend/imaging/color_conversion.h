#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace mmltk::backend::imaging {
/// Convert RGB bytes to hue in degrees and unit saturation and value. Gray pixels use zero hue and
/// saturation.
template <class Color>
[[nodiscard]] inline Color rgb_to_hsv(std::uint8_t red, std::uint8_t green,
                                      std::uint8_t blue) noexcept {
  const float r = red / 255.0F, g = green / 255.0F, b = blue / 255.0F;
  const float high = std::max({r, g, b}), low = std::min({r, g, b}), delta = high - low;
  if (delta == 0)
    return {0.0F, 0.0F, high};
  float hue;
  if (high == r)
    hue = 60 * std::fmod((g - b) / delta, 6.0F);
  else if (high == g)
    hue = 60 * ((b - r) / delta + 2);
  else
    hue = 60 * ((r - g) / delta + 4);
  if (hue < 0)
    hue += 360;
  return {hue, delta / high, high};
}
}  // namespace mmltk::backend::imaging
