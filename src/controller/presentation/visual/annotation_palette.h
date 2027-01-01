#pragma once
#include <cstddef>
#include <vector>
#include "backend/imaging/annotation_color.h"

namespace mmltk::controller {
/// Return the raster HSV color for a zero-based class index and total class count.
[[nodiscard]] backend::imaging::AnnotationColor annotation_class_color(std::size_t index,
                                                                       std::size_t count);
/// Build one raster-compatible display color per class in index order.
[[nodiscard]] std::vector<backend::imaging::AnnotationColor> annotation_class_palette(std::size_t);
}  // namespace mmltk::controller
