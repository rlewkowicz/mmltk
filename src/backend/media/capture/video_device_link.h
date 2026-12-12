#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <optional>
#include <string>
namespace mmltk::backend::media::capture {
struct VideoDeviceLink final {
 MMLTK_MAX_NAME_BYTES std::string usb_path{};
 std::optional<double> speed_mbps{};
 bool operator==(const VideoDeviceLink&) const = default;
};
MMLTK_REFLECT_FIELDS(VideoDeviceLink)
}  // namespace mmltk::backend::media::capture
