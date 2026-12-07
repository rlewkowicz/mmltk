#pragma once
#include "src/backend/data/detail/compile_image_decoder.h"
#include "src/backend/imaging/resample/image_resize.h"
#include <span>
#include <vector>
namespace mmltk::backend::models::rfdetr::precision {
class CalibrationImageDecoder final {
public:
 void read(std::span<const std::uint8_t> encoded, int channels, std::uint32_t width, std::uint32_t height, std::span<float> output);
private:
 data::detail::CompileImageDecoder decoder_;
 imaging::resample::RgbImageResizer resize_{1, false, imaging::resample::RgbResizeMethod::TorchBilinear};
 std::vector<std::byte> workspace_;
 std::vector<std::uint8_t> upright_, decoded_;
 std::vector<float> gray_;
};
}
