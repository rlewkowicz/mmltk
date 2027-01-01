#include "backend/imaging/sampling.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cuda_runtime.h>
#include <cuda_fp16.h>
#include <type_traits>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include "image_operations_cuda.h"
#include "detail/raster_math.cuh"

namespace mmltk::backend::imaging::raster::detail {
namespace {
/// Shared two-dimensional block shape for packed conversion kernels.
constexpr dim3 packed_block{32, 8};

/// Read clean channels, optionally composite semantics and store the selected packed layout in one
/// pass.
__global__ void compose_pixels(BgrComposition work) {
  unsigned x, y;
  if (!frameworks::gpu::launch::pixel_xy_in_bounds(work.width, work.height, x, y))
    return;
  const auto input = work.input;
  const math::RgbaPixelU8 source{input.channel(work.clean, x, y, 0),
                                 input.channel(work.clean, x, y, 1),
                                 input.channel(work.clean, x, y, 2), 255U};
  const auto result =
      work.semantic ? math::composite_rgba_over_rgba(
                          source, math::load_rgba_pixel(work.semantic, work.semantic_pitch,
                                                        static_cast<int>(x), static_cast<int>(y)))
                    : source;
  if (work.output != frameworks::gpu::ImageFormat::Rgba8) {
    auto* dst = work.destination + y * work.pitch + std::size_t{3} * x;
    const bool bgr = work.output == frameworks::gpu::ImageFormat::Bgr8;
    dst[bgr ? 0 : 2] = result.b;
    dst[1] = result.g;
    dst[bgr ? 2 : 0] = result.r;
  } else
    math::store_rgba_pixel(work.destination, work.pitch, static_cast<int>(x), static_cast<int>(y),
                           result);
}

/// Apply the crop and rotation basis to nearest texture samples and reorder the three output bytes.
__global__ void sample_texture(cudaTextureObject_t texture, TextureSampling sampling,
                               std::uint8_t* output, std::size_t pitch, unsigned width,
                               unsigned height) {
  unsigned x, y;
  if (!frameworks::gpu::launch::pixel_xy_in_bounds(width, height, x, y))
    return;
  const int col = static_cast<int>(x * sampling.region_width / width),
            row = static_cast<int>(y * sampling.region_height / height);
  const auto value = tex2D<uchar4>(
      texture, static_cast<float>(sampling.x + col * sampling.dx_x + row * sampling.dy_x) + 0.5F,
      static_cast<float>(sampling.y + col * sampling.dx_y + row * sampling.dy_y) + 0.5F);
  auto* target = output + y * pitch + std::size_t{3} * x;
  const bool rgb = sampling.order == frameworks::gpu::SourceChannels::Rgb;
  target[rgb ? 2 : 0] = value.z;
  target[1] = value.y;
  target[rgb ? 0 : 2] = value.x;
}
}  // namespace

cudaError_t compose_bgr(BgrComposition work, cudaStream_t stream) {
  compose_pixels<<<frameworks::gpu::launch::make_2d_grid(work.width, work.height, packed_block),
                   packed_block, 0, stream>>>(work);
  return cudaGetLastError();
}

cudaError_t sample_texture_packed(cudaTextureObject_t texture, TextureSampling sampling,
                                  std::uint8_t* output, std::size_t pitch, unsigned width,
                                  unsigned height, cudaStream_t stream) {
  sample_texture<<<frameworks::gpu::launch::make_2d_grid(width, height, packed_block), packed_block,
                   0, stream>>>(texture, sampling, output, pitch, width, height);
  return cudaGetLastError();
}

namespace {
/// Check that the last active BGR byte has a representable offset.
[[nodiscard]] bool bgr_maximum_byte_offset_fits(const std::size_t pitch_bytes,
                                                const std::uint32_t width,
                                                const std::uint32_t height) noexcept {
  constexpr std::size_t kBytesPerPixel = 3U;
  constexpr auto kMaximumOffset = std::numeric_limits<std::size_t>::max();
  if (static_cast<std::size_t>(width) > kMaximumOffset / kBytesPerPixel) {
    return false;
  }
  const auto row_bytes = static_cast<std::size_t>(width) * kBytesPerPixel;
  if (row_bytes == 0U || pitch_bytes == 0U) {
    return false;
  }
  const auto last_row = static_cast<std::size_t>(height - 1U);
  if (last_row > kMaximumOffset / pitch_bytes) {
    return false;
  }
  const auto last_row_offset = last_row * pitch_bytes;
  const auto final_channel_offset = row_bytes - 1U;
  return last_row_offset <= kMaximumOffset - final_channel_offset;
}

/// Sample packed pixels into RGB planes, preserving unit-float rounding before optional
/// normalization and precision conversion.
template <class Output, bool Normalize, bool Nearest = false>
__global__ void resize_bgr_to_planar_kernel(const std::uint8_t* src, std::size_t src_pitch_bytes,
                                            std::uint32_t src_width, std::uint32_t src_height,
                                            Output* dst, std::uint32_t dst_width,
                                            std::uint32_t dst_height, float scale_x, float scale_y,
                                            std::uint32_t edge, float3 mean, float3 stddev,
                                            bool rgb, const std::uint8_t* const* current,
                                            const PlanarCrop* crops) {
  const std::uint32_t position = blockDim.x * blockIdx.x + threadIdx.x;
  if (position >= edge) {
    return;
  }
  const std::uint32_t dx = position % dst_width;
  const std::uint32_t dy = position / dst_width;
  if (crops) {
    const auto crop = crops[blockIdx.y];
    src = *current + std::size_t{crop.y} * src_pitch_bytes + std::size_t{crop.x} * 3;
    src_width = crop.width;
    src_height = crop.height;
    dst = static_cast<Output*>(crop.output);
    if constexpr (!Nearest) {
      scale_x = static_cast<float>(src_width) / static_cast<float>(dst_width);
      scale_y = static_cast<float>(src_height) / static_cast<float>(dst_height);
    }
  }
  float b, g, r;
  if constexpr (Nearest) {
    const auto x = ((2ULL * dx + 1) * src_width) / (2ULL * dst_width);
    const auto y = ((2ULL * dy + 1) * src_height) / (2ULL * dst_height);
    const auto* pixel = src + y * src_pitch_bytes + x * 3;
    b = pixel[0];
    g = pixel[1];
    r = pixel[2];
  } else {
    // Match prediction's align_corners=false stretch, including edge replication.
    const float src_x = fmaxf(0.0f, (static_cast<float>(dx) + 0.5f) * scale_x - 0.5f);
    const float src_y = fmaxf(0.0f, (static_cast<float>(dy) + 0.5f) * scale_y - 0.5f);
    const auto [x_low, x_high, lx] = sampling::bilinear_axis(
        src_x, min(static_cast<std::uint32_t>(src_x), src_width - 1U), src_width);
    const auto [y_low, y_high, ly] = sampling::bilinear_axis(
        src_y, min(static_cast<std::uint32_t>(src_y), src_height - 1U), src_height);
    const float hx = 1.0f - lx;
    const float hy = 1.0f - ly;
    const float w1 = hx * hy;
    const float w2 = lx * hy;
    const float w3 = hx * ly;
    const float w4 = lx * ly;
    const auto* row0 = src + static_cast<std::size_t>(y_low) * src_pitch_bytes;
    const auto* row1 = src + static_cast<std::size_t>(y_high) * src_pitch_bytes;
    const auto* p1 = row0 + static_cast<std::size_t>(x_low) * 3U;
    const auto* p2 = row0 + static_cast<std::size_t>(x_high) * 3U;
    const auto* p3 = row1 + static_cast<std::size_t>(x_low) * 3U;
    const auto* p4 = row1 + static_cast<std::size_t>(x_high) * 3U;
    b = w1 * static_cast<float>(p1[0]) + w2 * static_cast<float>(p2[0]) +
        w3 * static_cast<float>(p3[0]) + w4 * static_cast<float>(p4[0]);
    g = w1 * static_cast<float>(p1[1]) + w2 * static_cast<float>(p2[1]) +
        w3 * static_cast<float>(p3[1]) + w4 * static_cast<float>(p4[1]);
    r = w1 * static_cast<float>(p1[2]) + w2 * static_cast<float>(p2[2]) +
        w3 * static_cast<float>(p3[2]) + w4 * static_cast<float>(p4[2]);
  }
  if (rgb) {
    const float first = b;
    b = r;
    r = first;
  }
  r /= 255.0f;
  g /= 255.0f;
  b /= 255.0f;
  const std::size_t area = static_cast<std::size_t>(dst_width) * dst_height;
  if constexpr (Normalize) {
    // Keep the unit-RGB rounding boundary of the original float tensor.
    r = __fsub_rn(r, mean.x) / stddev.x;
    g = __fsub_rn(g, mean.y) / stddev.y;
    b = __fsub_rn(b, mean.z) / stddev.z;
  }
  const auto store = [](float value) {
    if constexpr (std::is_same_v<Output, __half>)
      return __float2half_rn(value);
    else
      return value;
  };
  dst[position] = store(r);
  dst[position + area] = store(g);
  dst[position + 2U * area] = store(b);
}

/// Exchange corresponding pixels in mirrored row pairs without touching row padding.
__global__ void vertical_flip_in_place_pitched_kernel(std::uint8_t* buffer, std::size_t pitch_bytes,
                                                      std::uint32_t width, std::uint32_t height) {
  unsigned x, y;
  if (!frameworks::gpu::launch::pixel_xy_in_bounds(width, height / 2U, x, y))
    return;
  const std::uint32_t flipped_y = height - 1U - y;
  auto* top_pixel =
      buffer + static_cast<std::size_t>(y) * pitch_bytes + static_cast<std::size_t>(x) * 3U;
  auto* bottom_pixel =
      buffer + static_cast<std::size_t>(flipped_y) * pitch_bytes + static_cast<std::size_t>(x) * 3U;
  for (int channel = 0; channel < 3; ++channel) {
    const std::uint8_t tmp = top_pixel[channel];
    top_pixel[channel] = bottom_pixel[channel];
    bottom_pixel[channel] = tmp;
  }
}
}  // namespace

const char* validate_bgr_split_to_planar_float_args(std::size_t src_pitch_bytes,
                                                    std::uint32_t src_width,
                                                    std::uint32_t src_height,
                                                    std::uint32_t dst_width,
                                                    std::uint32_t dst_height, cudaStream_t stream) {
  if (src_width == 0U || src_height == 0U) {
    return "source width and height must be positive";
  }
  if (src_width > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max()) ||
      src_height > static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max())) {
    return "source extents exceed the CUDA kernel integer range";
  }
  if (dst_width == 0U || dst_height == 0U) {
    return "destination width and height must be positive";
  }
  if (stream == nullptr) {
    return "CUDA stream must be non-null";
  }
  constexpr std::size_t kBgr3BytesPerPixel = 3U;
  const std::size_t min_pitch_bytes = static_cast<std::size_t>(src_width) * kBgr3BytesPerPixel;
  if (src_pitch_bytes < min_pitch_bytes) {
    return "source pitch is smaller than the split width in bytes";
  }
  if (!bgr_maximum_byte_offset_fits(src_pitch_bytes, src_width, src_height)) {
    return "source pitch and height exceed the pointer-offset range";
  }
  if (dst_width > std::numeric_limits<std::uint32_t>::max() / dst_height) {
    return "destination pixel count exceeds the CUDA kernel range";
  }
  const std::size_t destination_pixels = static_cast<std::size_t>(dst_width) * dst_height;
  if (destination_pixels > std::numeric_limits<std::size_t>::max() / (3U * sizeof(float))) {
    return "destination planes exceed the pointer-offset range";
  }
  return nullptr;
}

cudaError_t launch_bgr_to_planar(const std::uint8_t* src, std::size_t src_pitch_bytes,
                                 std::uint32_t src_width, std::uint32_t src_height, void* dst,
                                 std::uint32_t dst_width, std::uint32_t dst_height,
                                 PlanarRgbType type, const PlanarRgbNormalization* normalization,
                                 cudaStream_t stream, frameworks::gpu::SourceChannels order) {
  if (order != frameworks::gpu::SourceChannels::Bgr &&
      order != frameworks::gpu::SourceChannels::Rgb)
    return cudaErrorInvalidValue;
  if (src == nullptr || dst == nullptr || src_width == 0U || src_height == 0U || dst_width == 0U ||
      dst_height == 0U) {
    return cudaErrorInvalidValue;
  }
  if (validate_bgr_split_to_planar_float_args(src_pitch_bytes, src_width, src_height, dst_width,
                                              dst_height, stream) != nullptr) {
    return cudaErrorInvalidValue;
  }
  const float scale_x = static_cast<float>(src_width) / static_cast<float>(dst_width);
  const float scale_y = static_cast<float>(src_height) / static_cast<float>(dst_height);
  const std::uint32_t jobs = dst_width * dst_height;
  constexpr std::uint32_t kThreads = 256;
  const auto blocks = frameworks::gpu::launch::linear_blocks_for<unsigned>(jobs, kThreads);
  float3 mean{}, stddev{};
  const auto launch = [&]<class Output, bool Normalize>() {
    resize_bgr_to_planar_kernel<Output, Normalize><<<blocks, kThreads, 0, stream>>>(
        src, src_pitch_bytes, src_width, src_height, static_cast<Output*>(dst), dst_width,
        dst_height, scale_x, scale_y, jobs, mean, stddev,
        order == frameworks::gpu::SourceChannels::Rgb, nullptr, nullptr);
  };
  if (normalization) {
    const auto m = normalization->mean, s = normalization->stddev;
    for (unsigned c = 0; c < 3; ++c)
      if (!std::isfinite(m[c]) || !std::isfinite(s[c]) || s[c] <= 0.F)
        return cudaErrorInvalidValue;
    mean = make_float3(m[0], m[1], m[2]);
    stddev = make_float3(s[0], s[1], s[2]);
    switch (type) {
      case PlanarRgbType::Float32:
        launch.template operator()<float, true>();
        break;
      case PlanarRgbType::Float16:
        launch.template operator()<__half, true>();
        break;
      default:
        return cudaErrorInvalidValue;
    }
  } else {
    launch.template operator()<float, false>();
  }
  return cudaPeekAtLastError();
}

cudaError_t launch_bgr_vertical_flip_in_place_pitched(std::uint8_t* buffer, std::size_t pitch_bytes,
                                                      std::uint32_t width, std::uint32_t height,
                                                      cudaStream_t stream) {
  if (buffer == nullptr || width == 0U || height == 0U || stream == nullptr) {
    return cudaErrorInvalidValue;
  }
  constexpr std::size_t kBgr3BytesPerPixel = 3U;
  if (pitch_bytes < static_cast<std::size_t>(width) * kBgr3BytesPerPixel) {
    return cudaErrorInvalidValue;
  }
  if (!bgr_maximum_byte_offset_fits(pitch_bytes, width, height)) {
    return cudaErrorInvalidValue;
  }
  if (height < 2U) {
    return cudaSuccess;
  }
  const dim3 block(16U, 16U);
  const std::uint32_t half_height = height / 2U;
  const auto grid = frameworks::gpu::launch::make_2d_grid(width, half_height, block);
  vertical_flip_in_place_pitched_kernel<<<grid, block, 0, stream>>>(buffer, pitch_bytes, width,
                                                                    height);
  return cudaPeekAtLastError();
}
}  // namespace mmltk::backend::imaging::raster::detail

namespace mmltk::backend::imaging::raster {
std::int32_t launch_planar_crops(const std::uint8_t* const* source, const PlanarTransform& plan,
                                 const PlanarCrop* device_crops, std::uintptr_t stream,
                                 PlanarSampling sampling) {
  if (!source || !device_crops || !stream || !plan.count || !plan.target)
    return cudaErrorInvalidValue;
  if (plan.target > std::numeric_limits<std::uint32_t>::max() / plan.target)
    return cudaErrorInvalidValue;
  const auto area = plan.target * plan.target;
  constexpr unsigned threads = 256;
  const dim3 blocks(frameworks::gpu::launch::linear_blocks_for<unsigned>(area, threads),
                    plan.count);
  // NOLINTNEXTLINE(performance-no-int-to-ptr): The native ABI carries an opaque CUDA stream.
  const auto cuda_stream = reinterpret_cast<cudaStream_t>(stream);
  const auto launch = [&]<class T, bool Nearest>() {
    detail::resize_bgr_to_planar_kernel<T, true, Nearest><<<blocks, threads, 0, cuda_stream>>>(
        nullptr, plan.pitch, 0, 0, nullptr, plan.target, plan.target, 0, 0, area,
        make_float3(plan.mean[0], plan.mean[1], plan.mean[2]),
        make_float3(plan.stddev[0], plan.stddev[1], plan.stddev[2]),
        plan.order == frameworks::gpu::SourceChannels::Rgb, source, device_crops);
  };
  const auto run = [&]<class T>() {
    if (sampling == PlanarSampling::Nearest)
      launch.template operator()<T, true>();
    else
      launch.template operator()<T, false>();
  };
  if (plan.type == PlanarRgbType::Float16)
    run.template operator()<__half>();
  else
    run.template operator()<float>();
  return cudaPeekAtLastError();
}
}  // namespace mmltk::backend::imaging::raster
