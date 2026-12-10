#include "src/controller/presentation/annotation_palette.h"
#include "src/backend/imaging/raster/class_palette.h"
namespace mmltk::controller {
contracts::AnnotationColor annotation_class_color(const std::size_t index, const std::size_t count) {
 contracts::AnnotationColor color;
 mmltk::backend::imaging::raster::color::class_hsv(static_cast<int>(index), static_cast<int>(count), color.hue, color.saturation, color.value);
 return color;
}
std::vector<contracts::AnnotationColor> annotation_class_palette(const std::size_t count) {
 std::vector<contracts::AnnotationColor> palette(count);
 for (std::size_t index = 0U; index < count; ++index) palette[index] = annotation_class_color(index, count);
 return palette;
}
}  // namespace mmltk::controller
