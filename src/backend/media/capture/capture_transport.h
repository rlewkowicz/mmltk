#pragma once
#include "src/frameworks/reflection/reflection_metadata.h"
#include <cstdint>

namespace mmltk::backend::media::capture {
enum class CaptureTransport : std::uint8_t { V4l2, UsbDmaRows, UsbDmaChannels, UsbGdrRows };
MMLTK_REFLECT_ENUM(CaptureTransport)
}  // namespace mmltk::backend::media::capture
