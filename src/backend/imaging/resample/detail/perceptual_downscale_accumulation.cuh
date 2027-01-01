// SPDX-License-Identifier: MIT
#pragma once
#include "perceptual_downscale_math.h"
#if defined(__CUDACC__)
#include "frameworks/gpu/memory/dma_backing.h"
#include <cstddef>
#include <cstdint>

namespace mmltk::backend::imaging::resample::perceptual {
/// Describe planar float input whose logical bytes span multiple device fragments.
struct FragmentedPlanar final {
  /// Byte strides locating samples within the logical three-plane image.
  RgbImageLayout layout;
  /// Borrowed device segments that must remain readable through sampling.
  frameworks::gpu::SourceFragments fragments;
};

/// Read and linearize three float samples at the logical pixel offsets, then transform to luma and
/// chroma.
template <RgbPixelFormat Format>
__device__ inline Color load(const FragmentedPlanar& source, unsigned x, unsigned y,
                             const TransferTable&, float&) {
  static_assert(Format == RgbPixelFormat::PlanarUnitSrgbF32);
  const auto offset = static_cast<unsigned>(y * source.layout.row_stride_bytes + x * sizeof(float));
  const auto plane = static_cast<unsigned>(source.layout.plane_stride_bytes);
  const auto sample = [&](unsigned channel) {
    return decode(
        unit(*reinterpret_cast<const float*>(source.fragments.at(offset + channel * plane))));
  };
  return transform(sample(0), sample(1), sample(2));
}

/// Add a footprint-weighted color and optional compensated alpha contribution to one cell.
template <RgbPixelFormat Format, bool Integer, typename Source>
__device__ inline void accumulate_sample(const Source& source, const TransferTable& transfer,
                                         Footprint fx, Footprint fy, std::uint32_t x,
                                         std::uint32_t y, MomentAccumulator& sum, float& alpha,
                                         float& alpha_error) {
  const float weight = Integer ? 1.0F : fx.weight(x) * fy.weight(y);
  float coverage = 1;
  const Color color = load<Format>(source, x, y, transfer, coverage);
  sum.add(color, weight);
  if constexpr (Format == RgbPixelFormat::RGBA8)
    compensated_add(weight * coverage, alpha, alpha_error);
}

/// Accumulate a lane's flattened samples with a positive stride, returning zero coverage for an
/// empty RGBA lane.
template <RgbPixelFormat Format, bool Integer, typename Source>
__device__ inline void accumulate_strided(const Source& source, const TransferTable& transfer,
                                          Footprint fx, Footprint fy, std::size_t offset,
                                          std::size_t step, MomentAccumulator& sum, float& alpha) {
  const std::size_t width = std::size_t(fx.end) - fx.first;
  const std::size_t count = width * (std::size_t(fy.end) - fy.first);
  float alpha_error = 0;
  for (std::size_t j = offset; j < count; j += step) {
    const auto x = fx.first + static_cast<std::uint32_t>(j % width),
               y = fy.first + static_cast<std::uint32_t>(j / width);
    accumulate_sample<Format, Integer>(source, transfer, fx, fy, x, y, sum, alpha, alpha_error);
  }
  if constexpr (Format == RgbPixelFormat::RGBA8)
    alpha = sum.weight > 0 ? (alpha - alpha_error) / sum.weight : 0;
}

/// Accumulate a complete footprint in row order and normalize RGBA coverage by total weight.
template <RgbPixelFormat Format, bool Integer, typename Source>
__device__ inline void accumulate_serial(const Source& source, const TransferTable& transfer,
                                         Footprint fx, Footprint fy, MomentAccumulator& sum,
                                         float& alpha) {
  float alpha_error = 0;
  for (auto y = fy.first; y < fy.end; ++y)
    for (auto x = fx.first; x < fx.end; ++x)
      accumulate_sample<Format, Integer>(source, transfer, fx, fy, x, y, sum, alpha, alpha_error);
  if constexpr (Format == RgbPixelFormat::RGBA8)
    alpha = sum.weight > 0 ? (alpha - alpha_error) / sum.weight : 0;
}
}  // namespace mmltk::backend::imaging::resample::perceptual
#endif
