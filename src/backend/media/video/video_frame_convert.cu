#include "video_frame_convert.h"
#include "frameworks/gpu/cuda/cuda_launch.cuh"
#include <cuda_runtime.h>
#include <algorithm>
#include <type_traits>

namespace mmltk::backend::media::video {
namespace {
/// Thread block dimensions used by the pixel conversion kernels.
constexpr dim3 video_block{16, 16};

/// Cover an image with a two-dimensional grid and cap the vertical extent at 65,535 blocks.
dim3 conversion_grid(unsigned width, unsigned height) noexcept {
  auto grid = frameworks::gpu::launch::make_2d_grid(width, height, video_block);
  grid.y = std::min(grid.y, 65535U);
  return grid;
}

/// Read an eight- or sixteen-bit component and normalize its significant bits to unit scale.
__device__ float sample(VideoPlane plane, unsigned x, unsigned y) {
  const auto* address =
      plane.data + y * plane.pitch + static_cast<std::size_t>(x) * plane.step + plane.offset;
  const auto value =
      plane.depth + plane.shift > 8 ? *reinterpret_cast<const std::uint16_t*>(address) : *address;
  return static_cast<float>(value >> plane.shift) / static_cast<float>((1U << plane.depth) - 1U);
}

/// Sample the optional source window, convert color and rotate into planar floats or packed bytes.
template <bool Scale = false, class Output>
__global__ void convert(VideoColorConversion input, unsigned width, unsigned height, Output* target,
                        std::size_t pitch) {
  const auto x = blockIdx.x * blockDim.x + threadIdx.x;
  if (x >= width)
    return;
  // The capped grid covers tall admitted frames without a second launch.
  // One final increment stays below UINT_MAX for the source's int heights.
  const auto row_stride = blockDim.y * gridDim.y;
  for (auto y = blockIdx.y * blockDim.y + threadIdx.y; y < height; y += row_stride) {
    const auto source_x =
        input.source_x +
        (Scale ? static_cast<unsigned long long>(x) * input.source_width / width : x);
    const auto source_y =
        input.source_y +
        (Scale ? static_cast<unsigned long long>(y) * input.source_height / height : y);
    float first = sample(input.planes[0], source_x, source_y);
    float second = sample(input.planes[1], source_x >> input.chroma_x, source_y >> input.chroma_y);
    float third = sample(input.planes[2], source_x >> input.chroma_x, source_y >> input.chroma_y);
    if (!input.rgb) {
      const auto scale = static_cast<float>(1U << (input.planes[0].depth - 8));
      const auto maximum = static_cast<float>((1U << input.planes[0].depth) - 1U);
      const float yy =
          input.full_range ? first : (first * maximum - 16.0F * scale) / (219.0F * scale);
      const float cb =
          (second * maximum - 128.0F * scale) / ((input.full_range ? maximum : 224.0F * scale));
      const float cr =
          (third * maximum - 128.0F * scale) / ((input.full_range ? maximum : 224.0F * scale));
      first = yy + 2.0F * (1.0F - input.kr) * cr;
      third = yy + 2.0F * (1.0F - input.kb) * cb;
      second = (yy - input.kr * first - input.kb * third) / (1.0F - input.kr - input.kb);
    }
    unsigned target_x = x, target_y = y, target_width = width;
    switch (input.clockwise_quarters) {
      case 1U:
        target_x = height - 1U - y;
        target_y = x;
        target_width = height;
        break;
      case 2U:
        target_x = width - 1U - x;
        target_y = height - 1U - y;
        break;
      case 3U:
        target_x = y;
        target_y = width - 1U - x;
        target_width = height;
        break;
      default:
        break;
    }
    first = fminf(1.0F, fmaxf(0.0F, first));
    second = fminf(1.0F, fmaxf(0.0F, second));
    third = fminf(1.0F, fmaxf(0.0F, third));
    if constexpr (std::is_same_v<Output, float>) {
      const auto offset = static_cast<std::size_t>(target_y) * target_width + target_x;
      const auto plane = static_cast<std::size_t>(width) * height;
      target[offset] = first;
      target[plane + offset] = second;
      target[2U * plane + offset] = third;
    } else {
      const auto offset =
          static_cast<std::size_t>(target_y) * pitch + static_cast<std::size_t>(target_x) * 3;
      const bool rgb = input.order == frameworks::gpu::SourceChannels::Rgb;
      target[offset + (rgb ? 2 : 0)] = static_cast<std::uint8_t>(roundf(third * 255));
      target[offset + 1] = static_cast<std::uint8_t>(roundf(second * 255));
      target[offset + (rgb ? 0 : 2)] = static_cast<std::uint8_t>(roundf(first * 255));
    }
  }
}
}  // namespace

int convert_video_chw(VideoColorConversion input, std::uint32_t width, std::uint32_t height,
                      float* target, cudaStream_t stream) noexcept {
  convert<<<conversion_grid(width, height), video_block, 0, stream>>>(input, width, height, target,
                                                                      0);
  return cudaGetLastError();
}

int convert_video_packed(VideoColorConversion input, std::uint32_t width, std::uint32_t height,
                         std::uint8_t* target, std::size_t pitch, cudaStream_t stream) noexcept {
  if (!target || !width || !height ||
      pitch < 3ULL * (input.clockwise_quarters % 2 ? height : width) ||
      (input.order != frameworks::gpu::SourceChannels::Rgb &&
       input.order != frameworks::gpu::SourceChannels::Bgr))
    return cudaErrorInvalidValue;
  const auto grid = conversion_grid(width, height);
  const auto kernel = input.source_width && input.source_height ? convert<true, std::uint8_t>
                                                                : convert<false, std::uint8_t>;
  void* arguments[] = {&input, &width, &height, static_cast<void*>(&target), &pitch};
  const auto submitted = cudaLaunchKernel(reinterpret_cast<const void*>(kernel), grid, video_block,
                                          arguments, 0, stream);
  const auto status = cudaGetLastError();
  return submitted == cudaSuccess ? status : submitted;
}
}  // namespace mmltk::backend::media::video

namespace mmltk::backend::media::video {
namespace {
/// Read a byte channel from pitched RGBA, clamping edge coordinates for even output padding.
__device__ float output_component(const std::uint8_t* rgba, std::size_t pitch, unsigned width,
                                  unsigned height, unsigned x, unsigned y, unsigned channel) {
  return rgba[static_cast<std::size_t>(min(y, height - 1U)) * pitch +
              static_cast<std::size_t>(min(x, width - 1U)) * 4U + channel];
}

/// Round a color component and saturate it to an unsigned byte.
__device__ std::uint8_t output_byte(float value) {
  return static_cast<std::uint8_t>(fminf(255.0F, fmaxf(0.0F, roundf(value))));
}

/// Write a two-by-two tile of limited-range luma and one averaged interleaved chroma pair.
__global__ void encode_nv12(const std::uint8_t* rgba, std::size_t pitch, unsigned width,
                            unsigned height, std::uint8_t* luma, std::size_t y_pitch,
                            std::uint8_t* chroma, std::size_t uv_pitch) {
  const unsigned x = (blockIdx.x * blockDim.x + threadIdx.x) * 2U,
                 y = (blockIdx.y * blockDim.y + threadIdx.y) * 2U;
  if (x >= width || y >= height)
    return;
  float red = 0, green = 0, blue = 0;
  for (unsigned dy = 0; dy < 2U; ++dy)
    for (unsigned dx = 0; dx < 2U; ++dx) {
      const float r = output_component(rgba, pitch, width, height, x + dx, y + dy, 0);
      const float g = output_component(rgba, pitch, width, height, x + dx, y + dy, 1);
      const float b = output_component(rgba, pitch, width, height, x + dx, y + dy, 2);
      luma[(y + dy) * y_pitch + x + dx] =
          output_byte(16.0F + 0.182586F * r + 0.614231F * g + 0.062007F * b);
      red += r;
      green += g;
      blue += b;
    }
  chroma[(y / 2U) * uv_pitch + x] =
      output_byte(128.0F + (-0.100644F * red - 0.338572F * green + 0.439216F * blue) * 0.25F);
  chroma[(y / 2U) * uv_pitch + x + 1U] =
      output_byte(128.0F + (0.439216F * red - 0.398942F * green - 0.040274F * blue) * 0.25F);
}
}  // namespace

int convert_video_nv12(const std::uint8_t* rgba, std::size_t pitch, unsigned width, unsigned height,
                       std::uint8_t* y, std::size_t y_pitch, std::uint8_t* uv, std::size_t uv_pitch,
                       cudaStream_t stream) noexcept {
  // A single thread produces a 2x2 luma tile and its chroma pair.
  const dim3 coverage{2U * video_block.x, 2U * video_block.y};
  encode_nv12<<<frameworks::gpu::launch::make_2d_grid(width, height, coverage), video_block, 0,
                stream>>>(rgba, pitch, width, height, y, y_pitch, uv, uv_pitch);
  return cudaGetLastError();
}
}  // namespace mmltk::backend::media::video
