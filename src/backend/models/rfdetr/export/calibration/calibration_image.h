#pragma once
#include "backend/data/image_decoder.h"
#include "backend/imaging/resample/image_resize.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

/// Builds deployment precision variants and evaluates quantization against admitted inputs.
namespace mmltk::backend::models::rfdetr::precision {
/// Reuses decode, orientation and resize scratch across successive calibration images.
class CalibrationImageDecoder final {
public:
  /// Decodes, orients and stretches into caller-sized normalized float planes for RGB or grayscale,
  /// using the first channel’s statistics for grayscale.
  void read(std::span<const std::uint8_t> encoded, int channels, std::uint32_t width,
            std::uint32_t height, std::span<float> output);

private:
  /// Shared image codec path for formats without dedicated calibration handling.
  data::ImageDecoder decoder_;
  /// Torch-compatible bilinear resizer producing planar unit RGB values.
  imaging::resample::RgbImageResizer resize_{1, false,
                                             imaging::resample::RgbResizeMethod::TorchBilinear};
  /// Reusable temporary storage for codec work and bitmap unpacking.
  std::vector<std::byte> workspace_;
  /// Interleaved pixels after orientation correction or grayscale conversion.
  std::vector<std::uint8_t> upright_;
  /// Owned RGB bytes for dedicated WebP, bitmap and grayscale PNG paths.
  std::vector<std::uint8_t> decoded_;
  /// Temporary three-plane resize output used for single-channel input.
  std::vector<float> gray_;
};
}  // namespace mmltk::backend::models::rfdetr::precision
