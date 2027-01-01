#pragma once
#include "common/types/cuda_qualifiers.h"
#include "backend/models/rfdetr/augmentation/sampling.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include "gpu_augment_cuda_launch.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "backend/models/rfdetr/augmentation/spatial_erasure.h"

// The host solves each image's geometry and effects once. CUDA image kernels consume that
// parameter block, while annotation consumers retain the same compact spatial-erasure plan.
// Sampling preserves the original counter stream; these functions allocate no storage.
namespace mmltk::backend::models::rfdetr::augment_math {
/// Single-precision conversion factor for expressing sampled rotations in radians.
inline constexpr float kPi = 3.14159265358979323846F;

/// Interpolates the group's strength interval and advances the draw counter once.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ float sample_strength(
    const GpuAugmentationGroupLaunchConfig& group, const std::uint64_t key,
    std::uint64_t& counter) {
  const float value = uniform01(key, counter++);
  return fmaf(group.max_strength - group.min_strength, value, group.min_strength);
}

/// Clips a floating-point channel or normalized coordinate to the unit interval.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ float clamp01(const float value) {
  return fminf(1.0F, fmaxf(0.0F, value));
}

/// Captures one affine draw and the separate resize and reflection decisions needed by the host
/// planner.
struct GeometryPlan {
  /// Six coefficients mapping normalized input points to output.
  float forward[kAugmentationTransformSize];
  /// Six coefficients for sampling input pixels from normalized output.
  float inverse[kAugmentationTransformSize];
  /// Absolute linear determinant scaling unclipped areas.
  float area_scale;
  /// Uniform post-rotation magnification, one when resizing is skipped.
  float resize_scale;
  /// Signed horizontal resize translation in output widths.
  float resize_offset_x;
  /// Signed vertical resize translation in output heights.
  float resize_offset_y;
  /// Reflects source columns before rotation and resizing.
  bool flip_x;
  /// Reflects source rows before rotation and resizing.
  bool flip_y;
};

/// Draws flips, rotation and resize in sequence, advancing the supplied counter and solving both
/// affine directions.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ GeometryPlan solve_geometry_plan(
    const GpuAugmentationLaunchConfig& config, const std::uint64_t key, std::uint64_t& counter) {
  const bool flip_x = uniform01(key, counter++) < config.geometry.probability * 0.5F;
  const bool flip_y = uniform01(key, counter++) < config.geometry.probability * 0.5F;
  float angle = 0.0F;
  if (uniform01(key, counter++) < config.geometry.probability * 0.35F) {
    const float strength = sample_strength(config.geometry, key, counter);
    angle = (uniform01(key, counter++) * 2.0F - 1.0F) * (10.0F * kPi / 180.0F) * strength;
  }
  const float cosine = cosf(angle);
  const float sine = sinf(angle);
  const float rotation_scale = 1.0F / (fabsf(cosine) + fabsf(sine));
  const float flip_scale_x = flip_x ? -1.0F : 1.0F;
  const float flip_scale_y = flip_y ? -1.0F : 1.0F;
  float forward00 = rotation_scale * cosine * flip_scale_x;
  float forward01 = -rotation_scale * sine * flip_scale_y;
  float forward10 = rotation_scale * sine * flip_scale_x;
  float forward11 = rotation_scale * cosine * flip_scale_y;
  float forward02 = 0.5F - 0.5F * (forward00 + forward01);
  float forward12 = 0.5F - 0.5F * (forward10 + forward11);
  float resize_scale = 1.0F;
  float resize_offset_x = 0.0F;
  float resize_offset_y = 0.0F;
  if (uniform01(key, counter++) < config.resize.probability) {
    const float strength = sample_strength(config.resize, key, counter);
    resize_scale = 1.0F + (uniform01(key, counter++) < 0.5F ? -0.5F : 0.5F) * strength;
    const float extent = fabsf(1.0F - resize_scale);
    const float direction = resize_scale < 1.0F ? 1.0F : -1.0F;
    resize_offset_x = uniform01(key, counter++) * extent * direction;
    resize_offset_y = uniform01(key, counter++) * extent * direction;
    forward00 *= resize_scale;
    forward01 *= resize_scale;
    forward02 = fmaf(resize_scale, forward02, resize_offset_x);
    forward10 *= resize_scale;
    forward11 *= resize_scale;
    forward12 = fmaf(resize_scale, forward12, resize_offset_y);
  }
  const float determinant = forward00 * forward11 - forward01 * forward10;
  const float inverse_determinant = 1.0F / determinant;
  const float inverse00 = forward11 * inverse_determinant;
  const float inverse01 = -forward01 * inverse_determinant;
  const float inverse10 = -forward10 * inverse_determinant;
  const float inverse11 = forward00 * inverse_determinant;
  return GeometryPlan{
    {forward00, forward01, forward02, forward10, forward11, forward12},
    {inverse00, inverse01, -(inverse00 * forward02 + inverse01 * forward12), inverse10, inverse11,
     -(inverse10 * forward02 + inverse11 * forward12)},
    fabsf(determinant),
    resize_scale,
    resize_offset_x,
    resize_offset_y,
    flip_x,
    flip_y,
  };
}

/// Indexes float entries shared by host effect planning and CUDA image consumers.
enum ParameterIndex : std::uint8_t {
  /// Output x coefficient for reconstructing source x.
  kInverse00 = 0,
  /// Output y coefficient for reconstructing source x.
  kInverse01 = 1,
  /// Normalized horizontal translation into the source.
  kInverse02 = 2,
  /// Output x coefficient for reconstructing source y.
  kInverse10 = 3,
  /// Output y coefficient for reconstructing source y.
  kInverse11 = 4,
  /// Normalized vertical translation into the source.
  kInverse12 = 5,
  /// Source x coefficient for projecting output x.
  kForward00 = 6,
  /// Source y coefficient for projecting output x.
  kForward01 = 7,
  /// Normalized horizontal translation into the output.
  kForward02 = 8,
  /// Source x coefficient for projecting output y.
  kForward10 = 9,
  /// Source y coefficient for projecting output y.
  kForward11 = 10,
  /// Normalized vertical translation into the output.
  kForward12 = 11,
  /// Start of the row-major three-channel color mixing matrix.
  kColorMatrix = 12,
  /// Start of three additive RGB biases applied after color mixing.
  kColorOffset = 21,
  /// Selects no noise, approximate Gaussian noise or white impulse noise.
  kNoiseMode = 24,
  /// Scales additive noise amplitude or impulse probability.
  kNoiseStrength = 25,
  /// Blend weight from bilinear interpolation toward the four-sample mean.
  kBlurStrength = 26,
  /// Selects no occlusion, channel attenuation, dropout or rectangular erasure.
  kOcclusionMode = 27,
  /// Controls attenuation, pixel dropout probability or erased area fraction.
  kOcclusionStrength = 28,
  /// Zero-based RGB channel blended toward its model mean.
  kOcclusionChannel = 29,
  /// Inclusive normalized left edge of the erased rectangle.
  kEraseX0 = 30,
  /// Inclusive normalized top edge of the erased rectangle.
  kEraseY0 = 31,
  /// Exclusive normalized right edge of the erased rectangle.
  kEraseX1 = 32,
  /// Exclusive normalized bottom edge of the erased rectangle.
  kEraseY1 = 33,
  /// Absolute determinant used to recover the effective minification factor.
  kAreaScale = 34,
  /// Float flag enabling horizontal reversal in the pointwise kernel.
  kFlipX = 36,
  /// Float flag enabling vertical reversal in the pointwise kernel.
  kFlipY = 37,
};

static_assert(kInverse00 + kAugmentationTransformSize == kForward00);
static_assert(kForward00 + kAugmentationTransformSize == kColorMatrix);

/// Fills one host parameter row in geometry, resize, color, noise, blur and occlusion draw order,
/// leaving donor and cache counters independent.
[[nodiscard]] inline GeometryPlan solve_image_plan(float* values,
                                                   const GpuAugmentationLaunchConfig& config,
                                                   const std::uint64_t key) {
  std::fill_n(values, kGpuAugmentationParameterCount, 0.0F);
  values[kColorMatrix + 0] = 1.0F;
  values[kColorMatrix + 4] = 1.0F;
  values[kColorMatrix + 8] = 1.0F;
  std::uint64_t counter = 0;
  GeometryPlan geometry{};
  if (config.enabled != 0) {
    geometry = solve_geometry_plan(config, key, counter);
  } else {
    std::ranges::copy(kIdentityAugmentationTransform, geometry.forward);
    std::ranges::copy(kIdentityAugmentationTransform, geometry.inverse);
    geometry.area_scale = geometry.resize_scale = 1.0F;
  }
  std::copy_n(geometry.forward, kAugmentationTransformSize, values + kForward00);
  std::copy_n(geometry.inverse, kAugmentationTransformSize, values + kInverse00);
  values[kAreaScale] = geometry.area_scale;
  values[kFlipX] = geometry.flip_x ? 1.0F : 0.0F;
  values[kFlipY] = geometry.flip_y ? 1.0F : 0.0F;
  if (config.enabled == 0)
    return geometry;
  // Preserve conditional draws in order: geometry/resize, color, noise, blur, then occlusion.
  // Donor and cache choices use their independent 0x4000/0x5000 counter ranges.
  if (uniform01(key, counter++) < config.color.probability) {
    const float strength = sample_strength(config.color, key, counter);
    const float brightness = (uniform01(key, counter++) * 2.0F - 1.0F) * 0.15F * strength;
    const float contrast = 1.0F + (uniform01(key, counter++) * 2.0F - 1.0F) * 0.30F * strength;
    float saturation = 1.0F + (uniform01(key, counter++) * 2.0F - 1.0F) * 0.30F * strength;
    if (uniform01(key, counter++) < 0.10F * strength) {
      saturation = 0.0F;
    }
    constexpr float luma[3] = {0.299F, 0.587F, 0.114F};
    for (int output_channel = 0; output_channel < 3; ++output_channel) {
      for (int input_channel = 0; input_channel < 3; ++input_channel) {
        values[kColorMatrix + output_channel * 3 + input_channel] =
            contrast * ((output_channel == input_channel ? saturation : 0.0F) +
                        (1.0F - saturation) * luma[input_channel]);
      }
      values[kColorOffset + output_channel] = 0.5F * (1.0F - contrast) + brightness;
    }
  }
  if (uniform01(key, counter++) < config.noise.probability) {
    values[kNoiseMode] = uniform01(key, counter++) < 0.5F ? 1.0F : 2.0F;
    values[kNoiseStrength] = sample_strength(config.noise, key, counter);
  }
  if (uniform01(key, counter++) < config.blur.probability) {
    values[kBlurStrength] = sample_strength(config.blur, key, counter);
  }
  if (uniform01(key, counter++) < config.occlusion.probability) {
    const float strength = sample_strength(config.occlusion, key, counter);
    const int mode = std::min(2, static_cast<int>(uniform01(key, counter++) * 3.0F)) + 1;
    values[kOcclusionMode] = static_cast<float>(mode);
    values[kOcclusionStrength] = strength;
    values[kOcclusionChannel] =
        static_cast<float>(std::min(2, static_cast<int>(uniform01(key, counter++) * 3.0F)));
    if (mode == 3) {
      const float area = 0.15F * strength;
      const float aspect = 0.5F + 1.5F * uniform01(key, counter++);
      const float erase_width = fminf(1.0F, sqrtf(area * aspect));
      const float erase_height = fminf(1.0F, area / fmaxf(erase_width, 1.0e-6F));
      const float x0 = uniform01(key, counter++) * (1.0F - erase_width);
      const float y0 = uniform01(key, counter++) * (1.0F - erase_height);
      values[kEraseX0] = x0;
      values[kEraseY0] = y0;
      values[kEraseX1] = x0 + erase_width;
      values[kEraseY1] = y0 + erase_height;
    }
  }
  return geometry;
}

/// Extracts output dropout and rectangle rules shared by image and annotation consumers, ignoring
/// channel-only attenuation.
[[nodiscard]] MMLTK_HOST_DEVICE __forceinline__ AugmentationSpatialErasure
spatial_erasure(const float* values, const std::uint64_t key) {
  return {key,
          values[kOcclusionMode] == 2.0F ? 0.05F * values[kOcclusionStrength] : 0.0F,
          values[kEraseX0],
          values[kEraseY0],
          values[kEraseX1],
          values[kEraseY1],
          values[kOcclusionMode] == 3.0F ? 1U : 0U};
}
}  // namespace mmltk::backend::models::rfdetr::augment_math

// Shared host preparation owns the numeric plan used by logical history and CUDA.
// These declarations stay private; public semantic plans expose no launch state.
namespace mmltk::backend::models::rfdetr {
struct GpuAugmentationConfig;
struct GpuAugmentationDonor;
struct AugmentationImagePlan;

/// Keeps numeric launch preparation private while sharing host decisions with logical donor
/// history.
namespace detail {
/// Projects training groups into launch records with compile-time checks of field types, names and
/// order.
[[nodiscard]] GpuAugmentationLaunchConfig augmentation_launch_config(const GpuAugmentationConfig&);
/// Replaces one plan and fills both parameter rows, admitting only eligible cross-image pastes with
/// positive clipped extents.
void prepare_augmentation_image(AugmentationImagePlan&, const GpuAugmentationConfig&,
                                std::uint64_t key, std::uint32_t dataset_index,
                                const GpuAugmentationDonor* selected, std::int64_t donor_slot,
                                float* image_parameters, float* paste_parameters);
}  // namespace detail
}  // namespace mmltk::backend::models::rfdetr
