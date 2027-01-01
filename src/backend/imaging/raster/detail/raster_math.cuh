#pragma once
#include "common/types/cuda_qualifiers.h"
#include <type_traits>
#include <cuda_runtime.h>
#include <cmath>
#include <cstddef>
#include <cstdint>

/// Share pitched addressing, pixel blending and stroke distance calculations.
namespace mmltk::backend::imaging::raster::math {
/// Floating-point RGB intensities on the byte scale.
struct RgbPixelFloat {
  /// Unquantized red channel used during blending.
  float r = 0.0f;
  /// Unquantized green channel used during blending.
  float g = 0.0f;
  /// Unquantized blue channel used during blending.
  float b = 0.0f;
};

/// Straight-alpha byte pixel initialized to transparent black.
struct RgbaPixelU8 {
  /// First packed color component.
  std::uint8_t r = 0U;
  /// Second packed color component.
  std::uint8_t g = 0U;
  /// Third packed color component.
  std::uint8_t b = 0U;
  /// Coverage byte ranging from transparent to opaque.
  std::uint8_t a = 0U;
};

/// Saturate RGB sums once between visible layers and preserve ground-truth alpha. Transparent
/// pixels pass through the other layer.
MMLTK_HOST_DEVICE inline RgbaPixelU8 add_layer_rgb(RgbaPixelU8 ground_truth,
                                                   RgbaPixelU8 prediction) {
  if (!ground_truth.a)
    return prediction;
  if (!prediction.a)
    return ground_truth;
  const auto add = [](unsigned a, unsigned b) {
    return static_cast<std::uint8_t>(a + b > 255U ? 255U : a + b);
  };
  return {add(ground_truth.r, prediction.r), add(ground_truth.g, prediction.g),
          add(ground_truth.b, prediction.b), ground_truth.a};
}

/// Clamp to the byte range and truncate fractional intensity.
__device__ __forceinline__ std::uint8_t clamp_to_u8(const float value) {
  return static_cast<std::uint8_t>(fminf(255.0f, fmaxf(0.0f, value)));
}

/// Locate a pixel using row pitch in bytes and the interleaved channel count.
template <class Byte>
__device__ __forceinline__ Byte* pitched_pixel_ptr(Byte* base, const std::size_t pitch_bytes,
                                                   const int x, const int y,
                                                   const std::size_t channel_count) {
  static_assert(std::is_same_v<std::remove_const_t<Byte>, std::uint8_t>);
  return base + static_cast<std::size_t>(y) * pitch_bytes +
         static_cast<std::size_t>(x) * channel_count;
}
/// Select the channel order of a packed three-byte surface.
enum class RgbByteOrder : std::uint8_t {
  /// Store blue first and red last.
  Bgr,
  /// Store red first and blue last.
  Rgb,
};

/// Read pitched bytes into red, green and blue floating-point channels.
template <RgbByteOrder Order>
__device__ __forceinline__ RgbPixelFloat load_rgb_pixel(const std::uint8_t* base,
                                                        const std::size_t pitch_bytes, const int x,
                                                        const int y) {
  const std::uint8_t* pixel = pitched_pixel_ptr(base, pitch_bytes, x, y, 3U);
  constexpr std::size_t red_index = Order == RgbByteOrder::Bgr ? 2U : 0U;
  constexpr std::size_t blue_index = Order == RgbByteOrder::Bgr ? 0U : 2U;
  return RgbPixelFloat{
    static_cast<float>(pixel[red_index]),
    static_cast<float>(pixel[1]),
    static_cast<float>(pixel[blue_index]),
  };
}

/// Clamp and store floating-point channels in the requested byte order.
template <RgbByteOrder Order>
__device__ __forceinline__ void store_rgb_pixel(std::uint8_t* base, const std::size_t pitch_bytes,
                                                const int x, const int y,
                                                const RgbPixelFloat& pixel) {
  std::uint8_t* dst = pitched_pixel_ptr(base, pitch_bytes, x, y, 3U);
  constexpr std::size_t red_index = Order == RgbByteOrder::Bgr ? 2U : 0U;
  constexpr std::size_t blue_index = Order == RgbByteOrder::Bgr ? 0U : 2U;
  dst[red_index] = clamp_to_u8(pixel.r);
  dst[1] = clamp_to_u8(pixel.g);
  dst[blue_index] = clamp_to_u8(pixel.b);
}

/// Read four consecutive bytes at a pitched pixel coordinate.
__device__ __forceinline__ RgbaPixelU8 load_rgba_pixel(const std::uint8_t* base,
                                                       const std::size_t pitch_bytes, const int x,
                                                       const int y) {
  const std::uint8_t* pixel = pitched_pixel_ptr(base, pitch_bytes, x, y, 4U);
  return RgbaPixelU8{pixel[0], pixel[1], pixel[2], pixel[3]};
}

/// Write all four components into a pitched surface.
__device__ __forceinline__ void store_rgba_pixel(std::uint8_t* base, const std::size_t pitch_bytes,
                                                 const int x, const int y,
                                                 const RgbaPixelU8& pixel) {
  std::uint8_t* dst = pitched_pixel_ptr(base, pitch_bytes, x, y, 4U);
  dst[0] = pixel.r;
  dst[1] = pixel.g;
  dst[2] = pixel.b;
  dst[3] = pixel.a;
}

/// Interpolate base intensities toward a supplied tint by a unit alpha weight.
__device__ __forceinline__ RgbPixelFloat blend_rgb(const RgbPixelFloat& base, const std::uint8_t r,
                                                   const std::uint8_t g, const std::uint8_t b,
                                                   const float alpha) {
  const float inv_alpha = 1.0f - alpha;
  return RgbPixelFloat{
    base.r * inv_alpha + static_cast<float>(r) * alpha,
    base.g * inv_alpha + static_cast<float>(g) * alpha,
    base.b * inv_alpha + static_cast<float>(b) * alpha,
  };
}

/// Copy a palette triplet at a byte offset to individual channel destinations.
__device__ __forceinline__ void apply_rgb(std::uint8_t* r, std::uint8_t* g, std::uint8_t* b,
                                          const std::uint8_t* colors,
                                          const std::size_t color_offset) {
  *r = colors[color_offset + 0];
  *g = colors[color_offset + 1];
  *b = colors[color_offset + 2];
}

/// Promote a palette triplet at a byte offset to floating-point channels.
__device__ __forceinline__ void apply_rgb(RgbPixelFloat* pixel, const std::uint8_t* colors,
                                          const std::size_t color_offset) {
  pixel->r = static_cast<float>(colors[color_offset + 0]);
  pixel->g = static_cast<float>(colors[color_offset + 1]);
  pixel->b = static_cast<float>(colors[color_offset + 2]);
}

/// Blend a straight-alpha pixel over an opaque three-channel base.
__device__ __forceinline__ RgbPixelFloat composite_rgba_over_bgr(const RgbPixelFloat& base,
                                                                 const RgbaPixelU8& overlay) {
  if (overlay.a == 0U) {
    return base;
  }
  if (overlay.a == 255U) {
    return RgbPixelFloat{
      static_cast<float>(overlay.r),
      static_cast<float>(overlay.g),
      static_cast<float>(overlay.b),
    };
  }
  return blend_rgb(base, overlay.r, overlay.g, overlay.b, static_cast<float>(overlay.a) / 255.0f);
}

/// Interpolate two channel bytes by unit weight and clamp the result.
__device__ __forceinline__ std::uint8_t lerp_u8(const std::uint8_t base, const std::uint8_t overlay,
                                                const float alpha) {
  return clamp_to_u8(static_cast<float>(base) * (1.0f - alpha) +
                     static_cast<float>(overlay) * alpha);
}

/// Blend straight-alpha pixels, optionally preserving partial coverage of the destination.
__device__ __forceinline__ RgbaPixelU8 composite_rgba_over_rgba(const RgbaPixelU8& base,
                                                                const RgbaPixelU8& overlay,
                                                                const bool preserve_alpha = false) {
  if (overlay.a == 0U) {
    return base;
  }
  if (overlay.a == 255U) {
    return RgbaPixelU8{overlay.r, overlay.g, overlay.b, 255U};
  }
  const float alpha = static_cast<float>(overlay.a) / 255.0f;
  if (preserve_alpha && base.a != 255U) {
    if (base.a == 0U)
      return overlay;
    const float retained = static_cast<float>(base.a) / 255.0f * (1.0f - alpha);
    const float combined = alpha + retained;
    return {
      clamp_to_u8((static_cast<float>(overlay.r) * alpha + static_cast<float>(base.r) * retained) /
                  combined),
      clamp_to_u8((static_cast<float>(overlay.g) * alpha + static_cast<float>(base.g) * retained) /
                  combined),
      clamp_to_u8((static_cast<float>(overlay.b) * alpha + static_cast<float>(base.b) * retained) /
                  combined),
      clamp_to_u8(combined * 255.0f)};
  }
  return RgbaPixelU8{
    lerp_u8(base.r, overlay.r, alpha),
    lerp_u8(base.g, overlay.g, alpha),
    lerp_u8(base.b, overlay.b, alpha),
    255U,
  };
}

/// Compute squared Euclidean separation without taking a square root.
__device__ __forceinline__ float point_distance_sq(const float px, const float py, const float qx,
                                                   const float qy) {
  const float dx = px - qx;
  const float dy = py - qy;
  return dx * dx + dy * dy;
}

/// Return squared distance to the closest segment point, including coincident endpoints.
__device__ __forceinline__ float point_to_segment_distance_sq(const float px, const float py,
                                                              const float ax, const float ay,
                                                              const float bx, const float by) {
  const float abx = bx - ax;
  const float aby = by - ay;
  const float apx = px - ax;
  const float apy = py - ay;
  const float ab_len_sq = abx * abx + aby * aby;
  if (ab_len_sq <= 0.0f) {
    return point_distance_sq(px, py, ax, ay);
  }
  const float t = fminf(1.0f, fmaxf(0.0f, (apx * abx + apy * aby) / ab_len_sq));
  return point_distance_sq(px, py, ax + abx * t, ay + aby * t);
}
}  // namespace mmltk::backend::imaging::raster::math
