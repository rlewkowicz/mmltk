#pragma once
#include "../image_assist.h"
#include "image_assist_cuda.h"
namespace mmltk::backend::imaging::raster::detail {
[[nodiscard]] assist::Image plane(const AssistImage&, int device);
[[nodiscard]] assist::Candidate candidate(const AssistInstance&, VisualExtent);
}  // namespace mmltk::backend::imaging::raster::detail
