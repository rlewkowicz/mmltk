#pragma once
#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <cstddef>
#include <cstdint>
#include "detail/image_upscaler_nis.h"
#include "detail/image_upscaler_nis_coefficients.h"

/// Provide device-side phase selection and accumulation for the NIS fallback.
namespace mmltk::backend::imaging::upscale::image_upscaler_nis::device {
/// Number of fractional offsets in the shared coefficient layout as a device index.
inline constexpr std::uint32_t kPhaseCount = static_cast<std::uint32_t>(coefficients::kPhaseCount);
/// Number of source samples per kernel phase as a device loop bound.
inline constexpr std::uint32_t kFilterTaps = static_cast<std::uint32_t>(coefficients::kFilterTaps);
/// Use the host coefficient aggregate directly in CUDA constant memory.
using DeviceCoefficientTable = coefficients::CoefficientTable;
/// Read-only resampling weights available to both scaling passes.
extern __device__ __constant__ const DeviceCoefficientTable kScaleCoefficients;
/// Read-only unsharp-mask weights used along the lower-gradient axis.
extern __device__ __constant__ const DeviceCoefficientTable kUsmCoefficients;

/// Store an intermediate RGB sample in an eight-byte aligned four-half record.
struct alignas(8) HalfRgba final {
  /// Filtered red sample rounded to half precision.
  __half red;
  /// Filtered green sample rounded to half precision.
  __half green;
  /// Filtered blue sample rounded to half precision.
  __half blue;
  /// Zero-filled fourth component, with final alpha taken directly from the source.
  __half alpha;
};

/// Fuse a weighted RGB sample into three running single-precision channel sums.
__device__ __forceinline__ void accumulate_rgb(float3& color, float coefficient, float3 sample) {
  color.x = fmaf(coefficient, sample.x, color.x);
  color.y = fmaf(coefficient, sample.y, color.y);
  color.z = fmaf(coefficient, sample.z, color.z);
}

/// Map the fractional part of a source coordinate to a clamped coefficient row.
__device__ __forceinline__ std::uint32_t phase(const float source_coordinate) {
  const float fraction = source_coordinate - floorf(source_coordinate);
  return min(kPhaseCount - 1U,
             static_cast<std::uint32_t>(fraction * static_cast<float>(kPhaseCount)));
}
}  // namespace mmltk::backend::imaging::upscale::image_upscaler_nis::device
