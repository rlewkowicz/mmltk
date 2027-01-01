#pragma once
#include <cstdint>
#ifndef __CUDACC__
#include "frameworks/reflection/reflection_metadata.h"
#endif
namespace mmltk::backend::data::tensor {
/// Choose the independently addressed part of a selected tensor sample.
enum class Payload : std::uint8_t {
  /// Request the aligned planar pixels.
  Image,
  /// Request the numeric identity and annotation columns.
  Numeric,
  /// Request the class-level keypoint metadata shared across rows.
  Semantics
};
#ifndef __CUDACC__
MMLTK_REFLECT_ENUM(Payload)
/// Enumerate payload kinds in reflected declaration order.
inline constexpr auto payloads = frameworks::reflection::enum_entries<Payload>();
#endif
}  // namespace mmltk::backend::data::tensor
