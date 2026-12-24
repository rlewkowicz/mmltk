#pragma once
#include "src/frameworks/reflection/reflection_metadata.h"
#include <cstdint>
namespace mmltk::backend::models::rfdetr {
enum class PostprocessSelectionMethod : std::uint8_t { StableSort, Bounded };
MMLTK_REFLECT_ENUM(PostprocessSelectionMethod)
}  // namespace mmltk::backend::models::rfdetr
