#pragma once
#include "src/frameworks/gpu/image/image_geometry.h"
#include <cstddef>
#include <cstdint>
#include <cuda_runtime_api.h>
namespace mmltk::backend::media::video {
struct VideoPlane final {
 const std::uint8_t* data = nullptr;
 std::size_t pitch = 0U;
 int step = 1;
 int offset = 0;
 int shift = 0;
 int depth = 8;
};
struct VideoColorConversion final {
 VideoPlane planes[3]{};
 unsigned source_x = 0U, source_y = 0U;
 // Optional nearest-neighbor source window for a reduced display image.
 unsigned source_width = 0U, source_height = 0U;
 unsigned clockwise_quarters = 0U;
 int chroma_x = 1;
 int chroma_y = 1;
 bool rgb = false;
 bool full_range = false;
 float kr = 0.299F;
 float kb = 0.114F;
 frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr;
};
[[nodiscard]] int convert_video_chw(VideoColorConversion, std::uint32_t width, std::uint32_t height, float* target, cudaStream_t stream) noexcept;
[[nodiscard]] int convert_video_packed(VideoColorConversion, std::uint32_t width, std::uint32_t height, std::uint8_t* target, std::size_t pitch, cudaStream_t stream) noexcept;
}  // namespace mmltk::backend::media::video
namespace mmltk::backend::media::video {
[[nodiscard]] int convert_video_nv12(
 const std::uint8_t* rgba, std::size_t pitch, unsigned width, unsigned height, std::uint8_t* y, std::size_t y_pitch, std::uint8_t* uv, std::size_t uv_pitch, cudaStream_t stream) noexcept;
}
