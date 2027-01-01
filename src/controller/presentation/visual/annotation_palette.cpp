#include "annotation_palette.h"
#include "backend/imaging/raster/class_palette.h"

namespace mmltk::controller {
backend::imaging::AnnotationColor annotation_class_color(const std::size_t index,
                                                         const std::size_t count) {
  backend::imaging::AnnotationColor color;
  mmltk::backend::imaging::raster::color::class_hsv(
      static_cast<int>(index), static_cast<int>(count), color.hue, color.saturation, color.value);
  return color;
}

std::vector<backend::imaging::AnnotationColor> annotation_class_palette(const std::size_t count) {
  std::vector<backend::imaging::AnnotationColor> palette(count);
  for (std::size_t index = 0U; index < count; ++index)
    palette[index] = annotation_class_color(index, count);
  return palette;
}
}  // namespace mmltk::controller
