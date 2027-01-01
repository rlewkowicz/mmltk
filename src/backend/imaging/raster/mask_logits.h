#pragma once
#include "common/types/cuda_qualifiers.h"
#include <cuda_runtime_api.h>
#include <cuda_fp16.h>
#include <cstddef>
#include <cstdint>

namespace mmltk::backend::imaging::raster {
/// Sample contiguous model-resolution foreground logits with half-pixel alignment and replicated
/// borders.
struct MaskLogits final {
  /// Borrow consecutive instance planes of the selected scalar type.
  const void* values{};
  /// Number of logits across each model plane.
  std::uint32_t width{};
  /// Number of rows in each model plane.
  std::uint32_t height{};
  /// Read half precision and round the interpolated value to half before thresholding.
  bool half{};

  /// Test positive interpolated support at an integer source pixel center.
  [[nodiscard]] MMLTK_HOST_DEVICE bool contains(std::size_t instance, unsigned x, unsigned y,
                                                unsigned source_width,
                                                unsigned source_height) const noexcept {
    return contains_at(instance, static_cast<float>(x), static_cast<float>(y), source_width,
                       source_height);
  }

  /// Sample fractional source coordinates bilinearly. Missing storage or an out-of-image sample
  /// returns false.
  [[nodiscard]] MMLTK_HOST_DEVICE bool contains_at(std::size_t instance, float x, float y,
                                                   unsigned source_width,
                                                   unsigned source_height) const noexcept {
    if (!values || !width || !height ||
        !(x >= -.5F && y >= -.5F && x + .5F < float(source_width) &&
          y + .5F < float(source_height)))
      return false;
    const auto axis = [](float i, unsigned from, unsigned to, unsigned& a, unsigned& b) {
      const float coordinate = (float(i) + .5F) * (float(to) / float(from)) - .5F;
      const float clamped = coordinate > 0 ? coordinate : 0;
      a = clamped >= static_cast<float>(to) ? to - 1 : static_cast<unsigned>(clamped);
      b = a < to - 1 ? a + 1 : a;
      return clamped - float(a);
    };
    unsigned x0, x1, y0, y1;
    const auto fx = axis(x, source_width, width, x0, x1),
               fy = axis(y, source_height, height, y0, y1);
    const auto offset = instance * width * height;
    const auto at = [&](unsigned px, unsigned py) {
      const auto i = offset + std::size_t(py) * width + px;
      return half ? __half2float(static_cast<const __half*>(values)[i])
                  : static_cast<const float*>(values)[i];
    };
    const auto top = (1 - fx) * at(x0, y0) + fx * at(x1, y0);
    const auto bottom = (1 - fx) * at(x0, y1) + fx * at(x1, y1);
    const float value = (1 - fy) * top + fy * bottom;
    return half ? __half2float(__float2half_rn(value)) > 0.F : value > 0.F;
  }
};
}  // namespace mmltk::backend::imaging::raster
