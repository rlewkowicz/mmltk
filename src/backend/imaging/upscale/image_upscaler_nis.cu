#include "detail/image_upscaler_nis.h"
#include "upscale_geometry.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cuda_fp16.h>
#include <cuda_runtime.h>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include "detail/image_upscaler_nis_coefficients.h"
#include "detail/image_upscaler_nis_device.cuh"

namespace mmltk::backend::imaging::upscale::image_upscaler_nis {
namespace device {
extern __device__ __constant__ const DeviceCoefficientTable kScaleCoefficients =
    coefficients::make_scale();
extern __device__ __constant__ const DeviceCoefficientTable kUsmCoefficients =
    coefficients::make_usm();
}  // namespace device

namespace {
/// Use aligned four-half pixels for horizontal and vertical scaling scratch.
using device::HalfRgba;
/// Assign 256 pixel threads to each linear CUDA block.
constexpr std::uint32_t kThreads = 256U;

/// Check nonzero dimensions and whether the pixel count and half-precision storage fit the host
/// size type.
[[nodiscard]] bool checked_elements(const std::uint32_t width, const std::uint32_t height,
                                    std::size_t& result) noexcept {
  if (width == 0U || height == 0U || width > std::numeric_limits<std::size_t>::max() / height)
    return false;
  result = static_cast<std::size_t>(width) * height;
  return result <= std::numeric_limits<std::size_t>::max() / sizeof(HalfRgba);
}

/// Cache validated filter extents and launch dimensions for one configuration.
struct CheckedConfiguration final {
  /// Number of intermediate pixels at output width and input crop height.
  std::size_t horizontal_elements;
  /// Full count of scaled pixels used by vertical filtering and sharpening.
  std::size_t output_elements;
  /// CUDA blocks covering the horizontal intermediate image.
  unsigned horizontal_blocks;
  /// CUDA blocks covering every final output position.
  unsigned output_blocks;
};

/// Reject impossible source or crop geometry, scratch overflow and unrepresentable grid sizes.
[[nodiscard]] std::optional<CheckedConfiguration> checked_configuration(
    const Configuration& config) noexcept {
  if (config.source_width == 0U || config.source_height == 0U || config.crop_width == 0U ||
      config.crop_height == 0U || config.output_width == 0U || config.output_height == 0U ||
      config.crop_x >= config.source_width || config.crop_y >= config.source_height ||
      config.crop_width > config.source_width - config.crop_x ||
      config.crop_height > config.source_height - config.crop_y)
    return std::nullopt;
  std::size_t source_elements = 0U;
  CheckedConfiguration checked{};
  if (!checked_elements(config.source_width, config.source_height, source_elements) ||
      !checked_elements(config.output_width, config.crop_height, checked.horizontal_elements) ||
      !checked_elements(config.output_width, config.output_height, checked.output_elements))
    return std::nullopt;
  checked.horizontal_blocks =
      frameworks::gpu::launch::linear_blocks_for<unsigned>(checked.horizontal_elements, kThreads);
  checked.output_blocks =
      frameworks::gpu::launch::linear_blocks_for<unsigned>(checked.output_elements, kThreads);
  if (!checked.horizontal_blocks || !checked.output_blocks)
    return std::nullopt;
  return checked;
}

/// Validate pointers, geometry and pitches before clearing stale launch errors and returning the
/// new CUDA status.
template <class Launch>
[[nodiscard]] cudaError_t launch_checked(const Configuration& config, const void* source,
                                         std::size_t source_pitch, const void* scaled,
                                         const void* destination, cudaStream_t stream,
                                         std::optional<std::size_t> target_pitch,
                                         Launch launch) noexcept {
  if (!source || !scaled || !destination || !stream)
    return cudaErrorInvalidValue;
  const auto checked = checked_configuration(config);
  if (!checked)
    return cudaErrorInvalidValue;
  if (!config.accepts(source_pitch) ||
      (target_pitch &&
       *target_pitch < static_cast<std::size_t>(config.output_width) * kUpscalerRgbaBytes))
    return cudaErrorInvalidPitchValue;
  // Discard unrelated thread-local launch errors only after validating the full request.
  static_cast<void>(cudaGetLastError());
  launch(*checked);
  return cudaPeekAtLastError();
}

/// Read an in-bounds source pixel as three unit-range floats in RGB order.
__device__ __forceinline__ float3 source_pixel(const void* source,
                                               const frameworks::gpu::ImagePlaneDescriptor input,
                                               const std::uint32_t x, const std::uint32_t y) {
  constexpr float kByteScale = 1.0F / 255.0F;
  return make_float3(static_cast<float>(input.channel(source, x, y, 0)) * kByteScale,
                     static_cast<float>(input.channel(source, x, y, 1)) * kByteScale,
                     static_cast<float>(input.channel(source, x, y, 2)) * kByteScale);
}

/// Map one linear CUDA thread to a row-major output position.
struct PixelThread {
  /// Flattened offset into the active half-precision scratch array.
  std::uint64_t index;
  /// Output column derived from the flattened offset.
  std::uint32_t x;
  /// Row in the intermediate or final image for this pass.
  std::uint32_t y;
};

/// Return false for excess threads and otherwise populate both pixel coordinates.
__device__ bool locate_pixel(const Configuration& config, const std::size_t elements,
                             PixelThread& pixel) {
  pixel.index = static_cast<std::uint64_t>(blockIdx.x) * blockDim.x + threadIdx.x;
  if (pixel.index >= elements)
    return false;
  pixel.x = static_cast<std::uint32_t>(pixel.index % config.output_width);
  pixel.y = static_cast<std::uint32_t>(pixel.index / config.output_width);
  return true;
}

/// Map the output pixel center to a fractional crop coordinate with centers at integer indices.
__device__ __forceinline__ float half_pixel_coordinate(const std::uint32_t output_coordinate,
                                                       const std::uint32_t crop_extent,
                                                       const std::uint32_t output_extent) {
  return (static_cast<float>(output_coordinate) + 0.5F) * static_cast<float>(crop_extent) /
             static_cast<float>(output_extent) -
         0.5F;
}

/// Select the nearest crop sample from the output pixel center using bounded integer arithmetic.
__device__ __forceinline__ std::uint32_t nearest_source_coordinate(
    const std::uint32_t output_coordinate, const std::uint32_t crop_extent,
    const std::uint32_t output_extent) {
  const std::uint64_t centered =
      static_cast<std::uint64_t>(output_coordinate) * crop_extent + crop_extent / 2U;
  return min(crop_extent - 1U, static_cast<std::uint32_t>(centered / output_extent));
}

/// Copy the nearest source sample's alpha from the crop using the supplied byte pitch.
__device__ __forceinline__ std::uint8_t source_alpha_byte(const void* source,
                                                          const std::size_t pitch,
                                                          const Configuration config,
                                                          const std::uint32_t x,
                                                          const std::uint32_t y) {
  const std::uint32_t source_x =
      config.crop_x + nearest_source_coordinate(x, config.crop_width, config.output_width);
  const std::uint32_t source_y =
      config.crop_y + nearest_source_coordinate(y, config.crop_height, config.output_height);
  auto input = config.input;
  input.pitch_bytes = pitch;
  return input.channel(source, source_x, source_y, 3);
}

/// Filter six horizontally clamped source samples into one half-precision intermediate pixel.
__global__ void horizontal_kernel(const void* source, const std::size_t source_pitch,
                                  HalfRgba* horizontal, const Configuration config,
                                  const std::size_t elements) {
  PixelThread pixel;
  if (!locate_pixel(config, elements, pixel))
    return;
  const float source_x = half_pixel_coordinate(pixel.x, config.crop_width, config.output_width);
  const int base = static_cast<int>(floorf(source_x)) - 2;
  const std::uint32_t source_phase = device::phase(source_x);
  float3 color = make_float3(0.0F, 0.0F, 0.0F);
#pragma unroll
  for (std::uint32_t tap = 0U; tap < device::kFilterTaps; ++tap) {
    const auto crop_x = static_cast<std::uint32_t>(
        max(0, min(static_cast<int>(config.crop_width) - 1, base + static_cast<int>(tap))));
    const float coefficient = device::kScaleCoefficients.values[source_phase][tap];
    auto input = config.input;
    input.pitch_bytes = source_pitch;
    const float3 sample =
        source_pixel(source, input, config.crop_x + crop_x, config.crop_y + pixel.y);
    device::accumulate_rgb(color, coefficient, sample);
  }
  horizontal[pixel.index] = HalfRgba{__float2half_rn(color.x), __float2half_rn(color.y),
                                     __float2half_rn(color.z), __float2half_rn(0.0F)};
}

/// Read a scaled half-precision pixel with both axes clamped to the image edges.
__device__ __forceinline__ HalfRgba load_clamped(const HalfRgba* pixels, const Configuration config,
                                                 const int x, const int y) {
  const auto clamped_x =
      static_cast<std::uint32_t>(max(0, min(static_cast<int>(config.output_width) - 1, x)));
  const auto clamped_y =
      static_cast<std::uint32_t>(max(0, min(static_cast<int>(config.output_height) - 1, y)));
  return pixels[static_cast<std::size_t>(clamped_y) * config.output_width + clamped_x];
}

/// Apply phase-selected vertical weights to six rows of the horizontal intermediate.
__global__ void vertical_kernel(const HalfRgba* horizontal, HalfRgba* scaled,
                                const Configuration config, const std::size_t elements) {
  PixelThread pixel;
  if (!locate_pixel(config, elements, pixel))
    return;
  const float source_y = half_pixel_coordinate(pixel.y, config.crop_height, config.output_height);
  const int base = static_cast<int>(floorf(source_y)) - 2;
  const std::uint32_t source_phase = device::phase(source_y);
  float3 color = make_float3(0.0F, 0.0F, 0.0F);
#pragma unroll
  for (std::uint32_t tap = 0U; tap < device::kFilterTaps; ++tap) {
    const auto source_y_index = static_cast<std::uint32_t>(
        max(0, min(static_cast<int>(config.crop_height) - 1, base + static_cast<int>(tap))));
    const HalfRgba sample =
        horizontal[static_cast<std::size_t>(source_y_index) * config.output_width + pixel.x];
    const float coefficient = device::kScaleCoefficients.values[source_phase][tap];
    device::accumulate_rgb(color, coefficient,
                           make_float3(__half2float(sample.red), __half2float(sample.green),
                                       __half2float(sample.blue)));
  }
  scaled[pixel.index] = HalfRgba{__float2half_rn(color.x), __float2half_rn(color.y),
                                 __float2half_rn(color.z), __float2half_rn(0.0F)};
}

/// Red contribution to the luminance estimate used in directional sharpening.
constexpr float kRedLuma = 0.2126F;
/// Green contribution to the luminance estimate used in directional sharpening.
constexpr float kGreenLuma = 0.7152F;
/// Blue contribution to the luminance estimate used in directional sharpening.
constexpr float kBlueLuma = 0.0722F;

/// Measure absolute luminance contrast between two half-precision samples.
__device__ __forceinline__ float gradient(HalfRgba a, HalfRgba b) {
  return fabsf(kRedLuma * (__half2float(a.red) - __half2float(b.red)) +
               kGreenLuma * (__half2float(a.green) - __half2float(b.green)) +
               kBlueLuma * (__half2float(a.blue) - __half2float(b.blue)));
}

/// Sharpen along the lower-gradient axis with adaptive strength, preserving nearest-source alpha.
__global__ void sharpen_kernel(const void* source, const std::size_t source_pitch,
                               const HalfRgba* scaled, std::uint8_t* target,
                               const std::size_t target_pitch, const Configuration config,
                               const std::size_t elements) {
  PixelThread pixel;
  if (!locate_pixel(config, elements, pixel))
    return;
  const HalfRgba center =
      load_clamped(scaled, config, static_cast<int>(pixel.x), static_cast<int>(pixel.y));
  const HalfRgba left =
      load_clamped(scaled, config, static_cast<int>(pixel.x) - 1, static_cast<int>(pixel.y));
  const HalfRgba right =
      load_clamped(scaled, config, static_cast<int>(pixel.x) + 1, static_cast<int>(pixel.y));
  const HalfRgba top =
      load_clamped(scaled, config, static_cast<int>(pixel.x), static_cast<int>(pixel.y) - 1);
  const HalfRgba bottom =
      load_clamped(scaled, config, static_cast<int>(pixel.x), static_cast<int>(pixel.y) + 1);
  const float source_x = half_pixel_coordinate(pixel.x, config.crop_width, config.output_width);
  const float source_y = half_pixel_coordinate(pixel.y, config.crop_height, config.output_height);
  const std::uint32_t phase_x = device::phase(source_x);
  const std::uint32_t phase_y = device::phase(source_y);
  const bool horizontal = gradient(left, right) <= gradient(top, bottom);
  const std::uint32_t selected_phase = horizontal ? phase_x : phase_y;
  float3 detail = make_float3(0.0F, 0.0F, 0.0F);
#pragma unroll
  for (std::uint32_t tap = 0U; tap < device::kFilterTaps; ++tap) {
    const int offset = static_cast<int>(tap) - 2;
    const HalfRgba sample =
        load_clamped(scaled, config, static_cast<int>(pixel.x) + (horizontal ? offset : 0),
                     static_cast<int>(pixel.y) + (horizontal ? 0 : offset));
    const float coefficient = device::kUsmCoefficients.values[selected_phase][tap];
    device::accumulate_rgb(detail, coefficient,
                           make_float3(__half2float(sample.red), __half2float(sample.green),
                                       __half2float(sample.blue)));
  }
  const float magnitude =
      fabsf(fmaf(kRedLuma, detail.x, fmaf(kGreenLuma, detail.y, kBlueLuma * detail.z)));
  const float strength = 0.18F + 0.16F * fminf(1.0F, magnitude * 8.0F);
  const float4 color = make_float4(fmaf(strength, detail.x, __half2float(center.red)),
                                   fmaf(strength, detail.y, __half2float(center.green)),
                                   fmaf(strength, detail.z, __half2float(center.blue)), 0.0F);
  auto* output = target + static_cast<std::size_t>(pixel.y) * target_pitch +
                 static_cast<std::size_t>(pixel.x) * kUpscalerRgbaBytes;
  output[0] = static_cast<std::uint8_t>(__float2int_rn(fminf(1.0F, fmaxf(0.0F, color.x)) * 255.0F));
  output[1] = static_cast<std::uint8_t>(__float2int_rn(fminf(1.0F, fmaxf(0.0F, color.y)) * 255.0F));
  output[2] = static_cast<std::uint8_t>(__float2int_rn(fminf(1.0F, fmaxf(0.0F, color.z)) * 255.0F));
  output[3] = source_alpha_byte(source, source_pitch, config, pixel.x, pixel.y);
}
}  // namespace

std::optional<ScratchRequirements> scratch_requirements(const Configuration& config) noexcept {
  const auto checked = checked_configuration(config);
  if (!checked)
    return std::nullopt;
  return ScratchRequirements{.horizontal_bytes = checked->horizontal_elements * sizeof(HalfRgba),
                             .scaled_bytes = checked->output_elements * sizeof(HalfRgba)};
}

cudaError_t launch_scale(const void* source, const std::size_t source_pitch, void* horizontal,
                         void* scaled, const Configuration& config,
                         const cudaStream_t stream) noexcept {
  return launch_checked(config, source, source_pitch, scaled, horizontal, stream, std::nullopt,
                        [&](const CheckedConfiguration& checked) {
                          horizontal_kernel<<<checked.horizontal_blocks, kThreads, 0U, stream>>>(
                              source, source_pitch, static_cast<HalfRgba*>(horizontal), config,
                              checked.horizontal_elements);
                          vertical_kernel<<<checked.output_blocks, kThreads, 0U, stream>>>(
                              static_cast<const HalfRgba*>(horizontal),
                              static_cast<HalfRgba*>(scaled), config, checked.output_elements);
                        });
}

cudaError_t launch_sharpen(const void* source, const std::size_t source_pitch, const void* scaled,
                           std::uint8_t* target, const std::size_t target_pitch,
                           const Configuration& config, const cudaStream_t stream) noexcept {
  return launch_checked(config, source, source_pitch, scaled, target, stream, target_pitch,
                        [&](const CheckedConfiguration& checked) {
                          sharpen_kernel<<<checked.output_blocks, kThreads, 0U, stream>>>(
                              source, source_pitch, static_cast<const HalfRgba*>(scaled), target,
                              target_pitch, config, checked.output_elements);
                        });
}
}  // namespace mmltk::backend::imaging::upscale::image_upscaler_nis
