#pragma once
#include <array>
#include <cstddef>
#include <cstdint>

namespace mmltk::backend::models::rfdetr {
/// Number of floats in a row-major two-by-three affine matrix shared with raw device arrays.
inline constexpr std::size_t kAugmentationTransformSize = 6;
/// Leaves normalized points unchanged when no spatial effect is selected.
inline constexpr std::array<float, kAugmentationTransformSize> kIdentityAugmentationTransform{
  1.0F, 0.0F, 0.0F, 0.0F, 1.0F, 0.0F};
/// Unit RGB channel means used for model centering and neutral fill.
inline constexpr float kModelRgbMean[3]{0.485F, 0.456F, 0.406F};
/// Per-channel divisors used after subtracting the model means.
inline constexpr float kModelRgbStd[3]{0.229F, 0.224F, 0.225F};

/// Describes final spatial exclusions shared by pixels and annotations, excluding channel-only
/// dropout.
struct AugmentationSpatialErasure {
  /// Image draw key used to reproduce per-pixel dropout.
  std::uint64_t key = 0;
  /// Probability that any given output pixel is removed.
  float dropout_probability = 0.0F;
  /// Inclusive left edge in normalized output coordinates.
  float x0 = 0.0F;
  /// Inclusive top edge in normalized output coordinates.
  float y0 = 0.0F;
  /// Exclusive right edge in normalized output coordinates.
  float x1 = 0.0F;
  /// Exclusive bottom edge in normalized output coordinates.
  float y1 = 0.0F;
  /// Nonzero enables the half-open rectangular exclusion.
  std::uint32_t rectangular = 0;
  /// Compares all draw inputs and rectangle coordinates exactly.
  constexpr bool operator==(const AugmentationSpatialErasure&) const noexcept = default;
};
/// Selects the final color representation after evaluating effects in unit RGB.
enum class GpuAugmentationOutputDomain : std::uint8_t {
  /// Centers and scales each channel for direct model input.
  ModelNormalized,
  /// Retains clipped RGB values between zero and one.
  UnitRgb,
};
/// Selects element precision for preprocessed model input.
enum class GpuPreprocessOutputType : std::uint8_t {
  /// Stores standardized pixels as single-precision floats.
  Float32,
  /// Stores standardized pixels as IEEE half-precision floats.
  Float16,
  /// Stores standardized pixels with bfloat16 precision.
  BFloat16,
};
}  // namespace mmltk::backend::models::rfdetr
