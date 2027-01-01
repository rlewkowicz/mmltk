#pragma once
#include "backend/media/capture/capture_session.h"
#include "backend/media/capture/capture_types.h"
#include <array>
#include <cstdint>
#include <functional>

namespace mmltk::backend::media::live::test_support {
void verify_generated_usb_overlap(capture::CaptureSession&, capture::CaptureSessionIdentity,
                                  int device, const std::function<void()>& receive,
                                  const std::function<std::array<std::uint64_t, 3>()>& counters);
}  // namespace mmltk::backend::media::live::test_support
