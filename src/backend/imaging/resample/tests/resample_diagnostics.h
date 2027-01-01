#pragma once
#include "backend/imaging/resample/image_resize.h"
#include <array>
#include <format>
#include <string>

namespace mmltk::backend::imaging::resample::test_perceptual {
[[nodiscard]] inline std::string resample_geometry(RgbPixelFormat format,
                                                   const std::array<unsigned, 4>& dimensions,
                                                   unsigned pattern) {
  const auto& [width, height, output_width, output_height] = dimensions;
  return std::format("format {} source {}x{} destination {}x{} pattern {}",
                     static_cast<int>(format), width, height, output_width, output_height, pattern);
}
}  // namespace mmltk::backend::imaging::resample::test_perceptual
