#pragma once
#include "usb_rgb_writers.h"
#include <cuda_runtime_api.h>
#include <cstdint>
namespace mmltk::backend::media::capture::capture_internal {
// The request or staging pages remain pinned through this stream's physical read.
cudaError_t upload_usb_pixels(cudaStream_t stream, std::uint8_t* destination, const usb_pixel_work& work);
}  // namespace mmltk::backend::media::capture::capture_internal
