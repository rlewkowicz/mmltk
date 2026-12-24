#pragma once
#include <cstdint>
#include <string>
#include "src/backend/media/capture/capture_selection.h"
#include "src/backend/media/capture/capture_types.h"
#include "src/backend/media/capture/source_rate.h"
namespace mmltk::backend::media::capture {
struct LiveVideoSourceOptions {
 std::string device_path = "/dev/video0";
 std::uint32_t width = 1920U;
 std::uint32_t height = 1080U;
 SourceRate rate_cap{};
 std::uint32_t v4l2_buffer_count = 4U;
 CaptureRegion initial_region{};
 CaptureSelection selection{};
};
}  // namespace mmltk::backend::media::capture
