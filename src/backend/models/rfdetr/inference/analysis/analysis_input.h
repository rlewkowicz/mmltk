#pragma once
#include <c10/core/ScalarType.h>
#include <stdexcept>
#include "backend/imaging/raster/image_operations.h"

namespace mmltk::backend::models::rfdetr {
/// Pairs the analysis input tensor dtype with its compatible raster writer.
struct AnalysisInputFormat final {
  /// Physical scalar type allocated for normalized model input.
  c10::ScalarType storage;
  /// Planar conversion format selected for the raster kernel.
  imaging::raster::PlanarRgbType writer;
};

/// Uses half storage for FP16 execution and float storage for FP32 or BF16 autocast, rejecting
/// unsupported types.
[[nodiscard]] constexpr AnalysisInputFormat analysis_input_format(c10::ScalarType execution) {
  /// Raster store formats available to the input normalization kernel.
  using Writer = imaging::raster::PlanarRgbType;
  switch (execution) {
    case c10::ScalarType::Half:
      return {c10::ScalarType::Half, Writer::Float16};
    case c10::ScalarType::Float:
    case c10::ScalarType::BFloat16:
      return {c10::ScalarType::Float, Writer::Float32};
    default:
      throw std::invalid_argument("unsupported RF-DETR analysis input scalar");
  }
}
}  // namespace mmltk::backend::models::rfdetr
