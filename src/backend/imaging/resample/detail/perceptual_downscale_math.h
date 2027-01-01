// SPDX-License-Identifier: MIT
// Derived from the supplied MIT ssim_perceptual_downscaling.c, implementing
// A. Cengiz Öztireli and Markus Gross, "Perceptually Based Downscaling of
// Images" (2015), https://www.cl.cam.ac.uk/~aco41/Files/Sig15PerceptualDownscaling.pdf
// Transfer functions in that source credit https://github.com/tobspr/GLSL-Color-Spaces/.
#pragma once
#include "common/types/cuda_qualifiers.h"
#include <cmath>
#include <cstddef>
#include <cstdint>
#include "backend/imaging/resample/image_resize.h"

namespace mmltk::backend::imaging::resample::perceptual {
/// Minimum variance of cell means for dividing by the measured patch contrast.
inline constexpr float variance_threshold = 1e-6F;
/// Use gain two when cell means have too little variance for a stable ratio.
inline constexpr float low_variance_ratio = 2.0F;

/// Saturate to zero through one, mapping NaN and negative inputs to zero.
MMLTK_HOST_DEVICE inline float unit(float value) {
  return !(value > 0.0F) ? 0.0F : (value < 1.0F ? value : 1.0F);
}

/// Convert unit sRGB to linear light with the piecewise sRGB transfer function.
MMLTK_HOST_DEVICE inline float decode(float v) {
  return v > 0.04045F ? ::powf((v + 0.055F) / 1.055F, 2.4F) : v / 12.92F;
}

/// Map linear light back to continuous sRGB using the linear toe and power curve.
MMLTK_HOST_DEVICE inline float encode(float v) {
  return v > 0.0031308F ? 1.055F * ::powf(v, 1.0F / 2.4F) - 0.055F : 12.92F * v;
}

/// Hold transformed luma and centered chroma as scalars or parallel lanes.
template <class Value>
struct ColorValue {
  /// Linear-light brightness, or the red component after inversion.
  Value y;
  /// Blue-difference chroma relative to neutral, or green after inversion.
  Value cb;
  /// Red-difference chroma relative to neutral, or blue after inversion.
  Value cr;
};

/// Represent one pixel's transformed color with three floats.
using Color = ColorValue<float>;

/// Share the linear RGB transform weights between scalar and vector filtering.
struct ColorCoefficients {
  /// Red weight in the brightness channel.
  static constexpr float yr = 0.299F;
  /// Green weight in the brightness channel.
  static constexpr float yg = 0.587F;
  /// Blue weight in the brightness channel.
  static constexpr float yb = 0.114F;
  /// Red contribution subtracted from blue-difference chroma.
  static constexpr float cbr = -0.168736F;
  /// Green contribution subtracted from blue-difference chroma.
  static constexpr float cbg = -0.331264F;
  /// Blue contribution to its centered difference channel.
  static constexpr float cbb = 0.5F;
  /// Red contribution to its centered difference channel.
  static constexpr float crr = 0.5F;
  /// Green contribution subtracted from red-difference chroma.
  static constexpr float crg = -0.418688F;
  /// Blue contribution subtracted from red-difference chroma.
  static constexpr float crb = -0.081312F;
};

/// Convert linear RGB to luma and zero-centered chroma to reduce cancellation in dark colors.
MMLTK_HOST_DEVICE inline Color transform(float r, float g, float b) {
  /// Use the same coefficient set as the vectorized transform.
  using C = ColorCoefficients;
  // Store Cb/Cr relative to the reference's +0.5 origin. Translation
  // invariance of central moments removes that cancellation at dark colors.
  return {C::yr * r + C::yg * g + C::yb * b, C::cbr * r + C::cbg * g + C::cbb * b,
          C::crr * r + C::crg * g + C::crb * b};
}

/// Recover linear RGB in component order without clipping the result.
template <class Value>
MMLTK_HOST_DEVICE inline ColorValue<Value> inverse(ColorValue<Value> v) {
  return {v.y + 1.402F * v.cr, v.y - 0.344136F * v.cb - 0.714136F * v.cr, v.y + 1.772F * v.cb};
}

// Integer rational endpoints avoid loss of coverage even at large uint32
// extents. Interior weights are exactly one; only the two borders are partial.
/// Describe a source interval with rationally determined endpoints and unit-weight interior pixels.
struct Footprint {
  /// First source pixel intersecting the destination cell.
  std::uint32_t first;
  /// Exclusive upper bound of the covered source pixels.
  std::uint32_t end;
  /// Covered fraction of the first pixel, including the single-pixel case.
  float first_weight;
  /// Covered fraction of the final source pixel.
  float last_weight;

  /// Return the edge fraction or one for a covered interior index.
  MMLTK_HOST_DEVICE float weight(std::uint32_t pixel) const {
    if (pixel == first)
      return first_weight;
    if (pixel + 1 == end)
      return last_weight;
    return 1.0F;
  }
};

/// Map a valid output index to its source interval using integer products and a positive
/// destination extent.
MMLTK_HOST_DEVICE inline Footprint footprint(std::uint32_t src, std::uint32_t dst,
                                             std::uint32_t i) {
  const std::uint64_t begin = std::uint64_t(i) * src, end = (std::uint64_t(i) + 1) * src;
  const auto first = static_cast<std::uint32_t>(begin / dst);
  const auto last = static_cast<std::uint32_t>((end - 1) / dst);
  return {first, last + 1,
          first == last ? float(double(end - begin) / dst) : float(double(dst - begin % dst) / dst),
          float(double(end - std::uint64_t(last) * dst) / dst)};
}

/// Store the three-channel statistics of a filtered cell for scalar or vector operations.
template <class Value>
struct MomentValue {
  /// Weighted channel averages in transformed linear-light space.
  Value mean[3];
  /// Within-cell spread per channel, normalized when accumulation finishes.
  Value variance[3];
};

/// Describe the per-channel contrast adjustment for a two-by-two patch.
template <class Value>
struct CoefficientValue {
  /// Gain applied to each cell's displacement from the patch center.
  Value ratio[3]{};
  /// Average of four cell means about which the gain is applied.
  Value center[3]{};
};

/// Use six floats for one cell's three means and variances.
using Moment = MomentValue<float>;
/// Use six floats for one patch's gains and centers.
using Coefficient = CoefficientValue<float>;
static_assert(sizeof(Moment) == 24 && sizeof(Coefficient) == 24);

/// Update a running sum and preserve its rounding residual for the next term.
MMLTK_HOST_DEVICE inline void compensated_add(float value, float& sum, float& error) {
  const float adjusted = value - error;
  const float next = sum + adjusted;
  error = (next - sum) - adjusted;
  sum = next;
}

// Weighted Welford updates keep central M2, never E[x*x]-E[x]*E[x].
// Compensation bounds drift in long per-lane runs. One FP32 reciprocal per
// sample is shared by all three channels; no source-sample FP64 is needed.
/// Accumulate weighted central moments with compensated Welford updates and one shared float weight
/// fraction per sample.
struct MomentAccumulator {
  /// Running channel means and unnormalized sums of squared deviations.
  Moment value{};
  /// Total positive sample weight used for normalization.
  float weight = 0;
  /// Rounding residual carried between weight additions.
  float weight_error = 0;
  /// Independent summation correction for each channel's running average.
  float mean_error[3]{};
  /// Residuals carried through the weighted squared-deviation updates.
  float variance_error[3]{};

  /// Incorporate a transformed sample only if its weight is positive.
  MMLTK_HOST_DEVICE void add(Color color, float sample_weight) {
    if (!(sample_weight > 0))
      return;
    compensated_add(sample_weight, weight, weight_error);
    const float fraction = sample_weight / weight;
    const float channels[]{color.y, color.cb, color.cr};
    for (int k = 0; k < 3; ++k) {
      const float delta = channels[k] - value.mean[k];
      compensated_add(delta * fraction, value.mean[k], mean_error[k]);
      compensated_add(sample_weight * delta * (channels[k] - value.mean[k]), value.variance[k],
                      variance_error[k]);
    }
  }

  /// Normalize compensated second moments, returning nonnegative variances and zero for empty
  /// input.
  MMLTK_HOST_DEVICE Moment finish() const {
    Moment result = value;
    for (int k = 0; k < 3; ++k)
      result.variance[k] =
          weight > 0 ? ::fmaxf(0, (value.variance[k] - variance_error[k]) / weight) : 0;
    return result;
  }
};

/// Combine independent statistics by weight with a correction for the difference in means.
MMLTK_HOST_DEVICE inline Moment merge(Moment a, float aw, Moment b, float bw) {
  if (!(aw > 0))
    return b;
  if (!(bw > 0))
    return a;
  const float fraction = bw / (aw + bw), other = 1 - fraction;
  for (int k = 0; k < 3; ++k) {
    const float delta = b.mean[k] - a.mean[k];
    a.mean[k] = ::fmaf(delta, fraction, a.mean[k]);
    a.variance[k] =
        ::fmaf(delta * delta, fraction * other, a.variance[k] * other + b.variance[k] * fraction);
  }
  return a;
}

/// Compute the square-root gain from between-cell and within-cell variances with a low-variance
/// fallback.
MMLTK_HOST_DEVICE inline float contrast_ratio(float low, float within) {
  return low >= variance_threshold ? ::sqrtf(1.0F + ::fmaxf(0, within) / low) : low_variance_ratio;
}

/// Round a single-precision product and addend together.
MMLTK_HOST_DEVICE inline float multiply_add(float a, float b, float c) {
  return ::fmaf(a, b, c);
}

/// Sum four squared deviations for the patch variance calculation.
MMLTK_HOST_DEVICE inline float sum_squares(float a, float b, float c, float d) {
  return a * a + b * b + c * c + d * d;
}

/// Derive gains and centers from four neighboring cells without subtracting raw second moments.
template <class Value>
MMLTK_HOST_DEVICE inline CoefficientValue<Value> patch(const MomentValue<Value>& a,
                                                       const MomentValue<Value>& b,
                                                       const MomentValue<Value>& c,
                                                       const MomentValue<Value>& d) {
  CoefficientValue<Value> result;
  for (int k = 0; k < 3; ++k) {
    const Value db = b.mean[k] - a.mean[k], dc = c.mean[k] - a.mean[k], dd = d.mean[k] - a.mean[k];
    const Value offset = (db + dc + dd) * 0.25F;
    const Value rb = db - offset, rc = dc - offset, rd = dd - offset;
    const Value low = sum_squares(offset, rb, rc, rd) * 0.25F;
    const Value within = (a.variance[k] + b.variance[k] + c.variance[k] + d.variance[k]) * 0.25F;
    result.ratio[k] = contrast_ratio(low, within);
    result.center[k] = a.mean[k] + offset;
  }
  return result;
}

/// Average four local contrast estimates computed relative to their patch centers to limit
/// cancellation.
template <class Value>
MMLTK_HOST_DEVICE inline ColorValue<Value> reconstruct(const MomentValue<Value>& m,
                                                       const CoefficientValue<Value>& a,
                                                       const CoefficientValue<Value>& b,
                                                       const CoefficientValue<Value>& c,
                                                       const CoefficientValue<Value>& d) {
  Value v[3];
  for (int k = 0; k < 3; ++k) {
    // Centered reconstruction avoids subtracting large r*m terms.
    v[k] = (multiply_add(a.ratio[k], m.mean[k] - a.center[k], a.center[k]) +
            multiply_add(b.ratio[k], m.mean[k] - b.center[k], b.center[k]) +
            multiply_add(c.ratio[k], m.mean[k] - c.center[k], c.center[k]) +
            multiply_add(d.ratio[k], m.mean[k] - d.center[k], d.center[k])) *
           0.25F;
  }
  return {v[0], v[1], v[2]};
}

// The reference's 256 Float32 EOTF values also serve as monotonic quantization
// thresholds. Threshold rounding can move floor(255*OETF(v)) by one code;
// there is no output pow in the byte path. Float32 output uses the continuous
// transfer function and is never quantized through bytes.
/// Use decoded float thresholds for byte output while retaining the continuous curve for float
/// encoding.
struct TransferTable {
  /// Monotone linear-light sample for each sRGB byte code.
  float linear[256]{};

  /// Choose the highest decoded threshold at or below the clamped sample, avoiding an output power
  /// calculation.
  MMLTK_HOST_DEVICE std::uint8_t quantize(float value) const {
    value = unit(value);
    unsigned lo = 0, hi = 256;
    while (lo + 1 < hi) {
      const unsigned mid = (lo + hi) / 2;
      if (linear[mid] <= value)
        lo = mid;
      else
        hi = mid;
    }
    return static_cast<std::uint8_t>(lo);
  }
};

/// Decode an in-bounds sample, premultiplying linear RGB by coverage and returning alpha for RGBA.
template <RgbPixelFormat Format>
MMLTK_HOST_DEVICE inline Color load(RgbConstImageView view, std::uint32_t x, std::uint32_t y,
                                    const TransferTable& table, float& alpha) {
  const auto* row =
      static_cast<const std::uint8_t*>(view.data) + std::size_t(y) * view.layout.row_stride_bytes;
  float r, g, b;
  if constexpr (Format == RgbPixelFormat::PlanarUnitSrgbF32) {
    r = decode(unit(reinterpret_cast<const float*>(row)[x]));
    g = decode(unit(reinterpret_cast<const float*>(row + view.layout.plane_stride_bytes)[x]));
    b = decode(unit(reinterpret_cast<const float*>(row + 2 * view.layout.plane_stride_bytes)[x]));
  } else {
    constexpr unsigned channels = Format == RgbPixelFormat::RGBA8 ? 4 : 3;
    const auto* pixel = row + std::size_t(x) * channels;
    r = table.linear[pixel[0]];
    g = table.linear[pixel[1]];
    b = table.linear[pixel[2]];
    if constexpr (Format == RgbPixelFormat::RGBA8) {
      alpha = float(pixel[3]) / 255.0F;
      r *= alpha;
      g *= alpha;
      b *= alpha;
    }
  }
  return transform(r, g, b);
}

/// Invert the transform and encode one pixel, writing zero color at zero coverage and rounding
/// straight alpha.
template <RgbPixelFormat Format, bool QuantizedPlanar = false>
MMLTK_HOST_DEVICE inline void store(RgbMutableImageView view, std::uint32_t x, std::uint32_t y,
                                    Color value, float alpha, const TransferTable& table) {
  const Color rgb = inverse(value);
  float channels[3]{rgb.y, rgb.cb, rgb.cr};
  auto* row = static_cast<std::uint8_t*>(view.data) + std::size_t(y) * view.layout.row_stride_bytes;
  for (int k = 0; k < 3; ++k) {
    float linear = channels[k];
    if constexpr (Format == RgbPixelFormat::RGBA8)
      linear = alpha > 0.0F ? unit(linear / alpha) : 0.0F;
    else
      linear = unit(linear);
    if constexpr (QuantizedPlanar) {
      reinterpret_cast<float*>(row + std::size_t(k) * view.layout.plane_stride_bytes)[x] =
          float(table.quantize(linear)) * (1.0F / 255.0F);
    } else if constexpr (Format == RgbPixelFormat::PlanarUnitSrgbF32) {
      reinterpret_cast<float*>(row + std::size_t(k) * view.layout.plane_stride_bytes)[x] =
          static_cast<float>(encode(linear));
    } else {
      constexpr unsigned count = Format == RgbPixelFormat::RGBA8 ? 4 : 3;
      row[std::size_t(x) * count + k] = table.quantize(linear);
    }
  }
  if constexpr (Format == RgbPixelFormat::RGBA8)
    row[std::size_t(x) * 4 + 3] = static_cast<std::uint8_t>(::lroundf(unit(alpha) * 255.0F));
}
}  // namespace mmltk::backend::imaging::resample::perceptual
