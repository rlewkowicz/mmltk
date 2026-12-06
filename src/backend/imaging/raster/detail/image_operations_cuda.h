#pragma once
#include <cuda_runtime.h>
#include <cstddef>
#include <cstdint>
#include "src/backend/imaging/raster/image_operations.h"
namespace mmltk::backend::imaging::raster::detail {
const char* validate_bgr_split_to_planar_float_args(
 std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height, std::uint32_t dst_width, std::uint32_t dst_height, cudaStream_t stream);
cudaError_t launch_bgr_to_planar(
 const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height, void* dst, std::uint32_t dst_width, std::uint32_t dst_height, PlanarRgbType type, const PlanarRgbNormalization* normalization, cudaStream_t stream);
cudaError_t launch_bgr_vertical_flip_in_place_pitched(std::uint8_t* buffer, std::size_t pitch_bytes, std::uint32_t width, std::uint32_t height, cudaStream_t stream);
}  // namespace mmltk::backend::imaging::raster::detail
