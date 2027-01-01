#pragma once
#include "assist/image_assist_cuda.h"
#include <cstdint>
#include <cuda_runtime_api.h>

namespace mmltk::backend::imaging::raster::detail {
/// Queue RGB packing for a target with at most 32-bit pixel indices and return CUDA status.
cudaError_t pack_training_rgb(assist::Image, assist::Canvas, std::uint8_t*, cudaStream_t);
}  // namespace mmltk::backend::imaging::raster::detail
