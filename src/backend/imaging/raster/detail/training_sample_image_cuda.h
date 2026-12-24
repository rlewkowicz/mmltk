#pragma once
#include "image_assist_cuda.h"
namespace mmltk::backend::imaging::raster::detail {
cudaError_t pack_training_rgb(assist::Image, assist::Canvas, std::uint8_t*, cudaStream_t);
}
