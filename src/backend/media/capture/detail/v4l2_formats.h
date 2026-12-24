#pragma once
#include <array>
#include <cstddef>
#include <linux/videodev2.h>
namespace mmltk::backend::media::capture::capture_internal {
inline constexpr std::array v4l2_formats{V4L2_PIX_FMT_BGR24, V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_MJPEG};
inline constexpr std::size_t kBgr3BytesPerPixel = 3;
}  // namespace mmltk::backend::media::capture::capture_internal
