#pragma once
#include <cstdint>
#if !defined(__CUDACC__)
#include "frameworks/reflection/reflection_metadata.h"
#endif
namespace mmltk::backend::data::catalog {
/// Encodes the three annotation visibility states for a class joint.
enum class KeypointVisibility : std::uint8_t {
  /// Indicates that no location was labeled for this joint.
  Unannotated = 0U,
  /// Marks a labeled joint hidden from direct view.
  Occluded = 1U,
  /// Marks a labeled joint visible in the image.
  Visible = 2U
};
#if !defined(__CUDACC__)
MMLTK_REFLECT_ENUM(KeypointVisibility)
#endif
}  // namespace mmltk::backend::data::catalog
