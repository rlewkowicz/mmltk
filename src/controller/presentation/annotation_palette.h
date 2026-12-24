#pragma once
#include <cstddef>
#include <vector>
#include "src/backend/imaging/image_assist_settings.h"
namespace mmltk::controller {
[[nodiscard]] backend::imaging::AnnotationColor annotation_class_color(std::size_t index, std::size_t count);
[[nodiscard]] std::vector<backend::imaging::AnnotationColor> annotation_class_palette(std::size_t);
}  // namespace mmltk::controller
