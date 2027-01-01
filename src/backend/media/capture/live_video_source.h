#pragma once
#include <cstdint>
#include <string>
#include "capture_selection.h"
#include "capture_types.h"
#include "source_rate.h"

namespace mmltk::backend::media::capture {
/// Camera settings shared by Live selection and capture session setup.
struct LiveVideoSourceOptions {
  /// Video device node to open, defaulting to the first numbered device.
  std::string device_path = "/dev/video0";
  /// Requested width in pixels, from one through 65,535.
  std::uint32_t width = 1920U;
  /// Requested height in pixels, from one through 65,535.
  std::uint32_t height = 1080U;
  /// Sets a rational frame rate ceiling with positive denominator and zero numerator for
  /// unrestricted capture.
  SourceRate rate_cap{};
  /// Positive number of driver buffers to request, defaulting to four.
  std::uint32_t v4l2_buffer_count = 4U;
  /// Initial source rectangle in pixels, defaulting to the entire negotiated image.
  CaptureRegion initial_region{};
  /// Transport preferences and channel order for clean output.
  CaptureSelection selection{};
};
}  // namespace mmltk::backend::media::capture
