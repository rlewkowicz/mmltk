#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <optional>
#include <string>

namespace mmltk::backend::media::capture {
/// USB topology and transport rate reported for a video device.
struct VideoDeviceLink final {
  /// USB device directory name from sysfs, empty if no USB ancestor was found.
  MMLTK_MAX_NAME_BYTES std::string usb_path{};
  /// Optional active link speed in megabits per second.
  std::optional<double> speed_mbps{};
  /// Compare both the USB location and reported link speed.
  bool operator==(const VideoDeviceLink&) const = default;
};
MMLTK_REFLECT_FIELDS(VideoDeviceLink)
}  // namespace mmltk::backend::media::capture
