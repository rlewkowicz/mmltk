#pragma once
#include "image_assist.h"
#include "image_assist_cuda.h"

/// Validate public image and instance views before passing them to kernels.
namespace mmltk::backend::imaging::raster::detail {
/// Borrow a cropped device image after checking custody, device, backing size and signed indexing
/// limits.
[[nodiscard]] assist::Image plane(const AssistImage&, int device);
/// Clip continuous box edges at pixel centers and validate mask layout, placement, alignment and
/// storage before scanning.
[[nodiscard]] assist::Candidate candidate(const AssistInstance&, VisualExtent);
}  // namespace mmltk::backend::imaging::raster::detail
