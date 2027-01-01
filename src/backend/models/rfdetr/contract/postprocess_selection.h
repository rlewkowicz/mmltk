#pragma once
#include "frameworks/reflection/reflection_metadata.h"
#include <cstdint>

namespace mmltk::backend::models::rfdetr {
/// Chooses the candidate selection algorithm used after inference.
enum class PostprocessSelectionMethod : std::uint8_t {
  /// Order candidates stably so ties retain input order.
  StableSort,
  /// Maintain a bounded set of high-scoring candidates.
  Bounded
};
MMLTK_REFLECT_ENUM(PostprocessSelectionMethod)
}  // namespace mmltk::backend::models::rfdetr
