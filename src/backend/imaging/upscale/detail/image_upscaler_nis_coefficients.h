// The MIT License (MIT)
// Copyright (c) 2022 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
//
// Retained from NVIDIA Image Scaling as the coefficient data required by the
// repository-owned, device-only immediate fallback. See NOTICE for attribution.
#pragma once
#include <cstddef>

/// Preserve NVIDIA Image Scaling filter weights for the device-only fallback.
namespace mmltk::backend::imaging::upscale::image_upscaler_nis::coefficients {
/// Partition one pixel of fractional displacement into 64 filter phases.
inline constexpr std::size_t kPhaseCount = 64U;
/// Use six neighboring samples for each one-dimensional filter.
inline constexpr std::size_t kFilterTaps = 6U;

/// Share a plain phase-by-tap aggregate for host constants and compile-time CUDA initialization.
struct CoefficientTable final {
  /// Six float weights in sampling order for each of the 64 phases.
  float values[kPhaseCount][kFilterTaps]{};
};

/// Supply the independent half of a symmetric kernel, including its midpoint.
struct HalfCoefficientTable final {
  /// Tap weights for phases zero through 32 inclusive.
  float values[(kPhaseCount / 2U) + 1U][kFilterTaps]{};
};

/// Build remaining phases at compile time by reversing the complementary phase's taps.
consteval CoefficientTable mirror_coefficients(const HalfCoefficientTable& leading) noexcept {
  CoefficientTable result{};
  constexpr std::size_t leading_phase_count = (kPhaseCount / 2U) + 1U;
  for (std::size_t phase = 0U; phase < leading_phase_count; ++phase) {
    for (std::size_t tap = 0U; tap < kFilterTaps; ++tap) {
      result.values[phase][tap] = leading.values[phase][tap];
    }
  }
  for (std::size_t phase = (kPhaseCount / 2U) + 1U; phase < kPhaseCount; ++phase) {
    for (std::size_t tap = 0U; tap < kFilterTaps; ++tap) {
      result.values[phase][tap] = result.values[kPhaseCount - phase][kFilterTaps - tap - 1U];
    }
  }
  return result;
}

/// Expand the supplied resampling coefficients into the full phase table.
consteval CoefficientTable make_scale() noexcept {
  return mirror_coefficients({{
    {0.0f, 0.0f, 1.0000f, 0.0f, 0.0f, 0.0f},
    {0.0029f, -0.0127f, 1.0000f, 0.0132f, -0.0034f, 0.0f},
    {0.0063f, -0.0249f, 0.9985f, 0.0269f, -0.0068f, 0.0f},
    {0.0088f, -0.0361f, 0.9956f, 0.0415f, -0.0103f, 0.0005f},
    {0.0117f, -0.0474f, 0.9932f, 0.0562f, -0.0142f, 0.0005f},
    {0.0142f, -0.0576f, 0.9897f, 0.0713f, -0.0181f, 0.0005f},
    {0.0166f, -0.0674f, 0.9844f, 0.0874f, -0.0220f, 0.0010f},
    {0.0186f, -0.0762f, 0.9785f, 0.1040f, -0.0264f, 0.0015f},
    {0.0205f, -0.0850f, 0.9727f, 0.1206f, -0.0308f, 0.0020f},
    {0.0225f, -0.0928f, 0.9648f, 0.1382f, -0.0352f, 0.0024f},
    {0.0239f, -0.1006f, 0.9575f, 0.1558f, -0.0396f, 0.0029f},
    {0.0254f, -0.1074f, 0.9487f, 0.1738f, -0.0439f, 0.0034f},
    {0.0264f, -0.1138f, 0.9390f, 0.1929f, -0.0488f, 0.0044f},
    {0.0278f, -0.1191f, 0.9282f, 0.2119f, -0.0537f, 0.0049f},
    {0.0288f, -0.1245f, 0.9170f, 0.2310f, -0.0581f, 0.0059f},
    {0.0293f, -0.1294f, 0.9058f, 0.2510f, -0.0630f, 0.0063f},
    {0.0303f, -0.1333f, 0.8926f, 0.2710f, -0.0679f, 0.0073f},
    {0.0308f, -0.1367f, 0.8789f, 0.2915f, -0.0728f, 0.0083f},
    {0.0308f, -0.1401f, 0.8657f, 0.3120f, -0.0776f, 0.0093f},
    {0.0313f, -0.1426f, 0.8506f, 0.3330f, -0.0825f, 0.0103f},
    {0.0313f, -0.1445f, 0.8354f, 0.3540f, -0.0874f, 0.0112f},
    {0.0313f, -0.1460f, 0.8193f, 0.3755f, -0.0923f, 0.0122f},
    {0.0313f, -0.1470f, 0.8022f, 0.3965f, -0.0967f, 0.0137f},
    {0.0308f, -0.1479f, 0.7856f, 0.4185f, -0.1016f, 0.0146f},
    {0.0303f, -0.1479f, 0.7681f, 0.4399f, -0.1060f, 0.0156f},
    {0.0298f, -0.1479f, 0.7505f, 0.4614f, -0.1104f, 0.0166f},
    {0.0293f, -0.1470f, 0.7314f, 0.4829f, -0.1147f, 0.0181f},
    {0.0288f, -0.1460f, 0.7119f, 0.5049f, -0.1187f, 0.0190f},
    {0.0278f, -0.1445f, 0.6929f, 0.5264f, -0.1226f, 0.0200f},
    {0.0273f, -0.1431f, 0.6724f, 0.5479f, -0.1260f, 0.0215f},
    {0.0264f, -0.1411f, 0.6528f, 0.5693f, -0.1299f, 0.0225f},
    {0.0254f, -0.1387f, 0.6323f, 0.5903f, -0.1328f, 0.0234f},
    {0.0244f, -0.1357f, 0.6113f, 0.6113f, -0.1357f, 0.0244f},
  }});
}

/// Complete immutable filter for horizontal and vertical interpolation.
inline constexpr CoefficientTable kScale = make_scale();

/// Expand the supplied unsharp-mask coefficients into all fractional phases.
consteval CoefficientTable make_usm() noexcept {
  return mirror_coefficients({{
    {0.0f, -0.6001f, 1.2002f, -0.6001f, 0.0f, 0.0f},
    {0.0029f, -0.6084f, 1.1987f, -0.5903f, -0.0029f, 0.0f},
    {0.0049f, -0.6147f, 1.1958f, -0.5791f, -0.0068f, 0.0005f},
    {0.0073f, -0.6196f, 1.1890f, -0.5659f, -0.0103f, 0.0f},
    {0.0093f, -0.6235f, 1.1802f, -0.5513f, -0.0151f, 0.0f},
    {0.0112f, -0.6265f, 1.1699f, -0.5352f, -0.0195f, 0.0005f},
    {0.0122f, -0.6270f, 1.1582f, -0.5181f, -0.0259f, 0.0005f},
    {0.0142f, -0.6284f, 1.1455f, -0.5005f, -0.0317f, 0.0005f},
    {0.0156f, -0.6265f, 1.1274f, -0.4790f, -0.0386f, 0.0005f},
    {0.0166f, -0.6235f, 1.1089f, -0.4570f, -0.0454f, 0.0010f},
    {0.0176f, -0.6187f, 1.0879f, -0.4346f, -0.0532f, 0.0010f},
    {0.0181f, -0.6138f, 1.0659f, -0.4102f, -0.0615f, 0.0015f},
    {0.0190f, -0.6069f, 1.0405f, -0.3843f, -0.0698f, 0.0015f},
    {0.0195f, -0.6006f, 1.0161f, -0.3574f, -0.0796f, 0.0020f},
    {0.0200f, -0.5928f, 0.9893f, -0.3286f, -0.0898f, 0.0024f},
    {0.0200f, -0.5820f, 0.9580f, -0.2988f, -0.1001f, 0.0029f},
    {0.0200f, -0.5728f, 0.9292f, -0.2690f, -0.1104f, 0.0034f},
    {0.0200f, -0.5620f, 0.8975f, -0.2368f, -0.1226f, 0.0039f},
    {0.0205f, -0.5498f, 0.8643f, -0.2046f, -0.1343f, 0.0044f},
    {0.0200f, -0.5371f, 0.8301f, -0.1709f, -0.1465f, 0.0049f},
    {0.0195f, -0.5239f, 0.7944f, -0.1367f, -0.1587f, 0.0054f},
    {0.0195f, -0.5107f, 0.7598f, -0.1021f, -0.1724f, 0.0059f},
    {0.0190f, -0.4966f, 0.7231f, -0.0649f, -0.1865f, 0.0063f},
    {0.0186f, -0.4819f, 0.6846f, -0.0288f, -0.1997f, 0.0068f},
    {0.0186f, -0.4668f, 0.6460f, 0.0093f, -0.2144f, 0.0073f},
    {0.0176f, -0.4507f, 0.6055f, 0.0479f, -0.2290f, 0.0083f},
    {0.0171f, -0.4370f, 0.5693f, 0.0859f, -0.2446f, 0.0088f},
    {0.0161f, -0.4199f, 0.5283f, 0.1255f, -0.2598f, 0.0098f},
    {0.0161f, -0.4048f, 0.4883f, 0.1655f, -0.2754f, 0.0103f},
    {0.0151f, -0.3887f, 0.4497f, 0.2041f, -0.2910f, 0.0107f},
    {0.0142f, -0.3711f, 0.4072f, 0.2446f, -0.3066f, 0.0117f},
    {0.0137f, -0.3555f, 0.3672f, 0.2852f, -0.3228f, 0.0122f},
    {0.0132f, -0.3394f, 0.3262f, 0.3262f, -0.3394f, 0.0132f},
  }});
}

/// Complete immutable filter for directional detail extraction.
inline constexpr CoefficientTable kUsm = make_usm();
}  // namespace mmltk::backend::imaging::upscale::image_upscaler_nis::coefficients
