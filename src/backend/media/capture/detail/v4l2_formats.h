#pragma once
#include <array>
#include <cstddef>
#include <linux/videodev2.h>

/// Internal device negotiation, buffer and synchronization support for camera acquisition.
namespace mmltk::backend::media::capture::capture_internal {
/// Supported camera formats in negotiation order, including compressed input.
inline constexpr std::array v4l2_formats{V4L2_PIX_FMT_BGR24, V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_MJPEG};
/// Bytes per pixel for decoded packed BGR24 images.
inline constexpr std::size_t kBgr3BytesPerPixel = 3;
}  // namespace mmltk::backend::media::capture::capture_internal
