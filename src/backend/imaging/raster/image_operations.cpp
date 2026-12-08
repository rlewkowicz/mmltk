#include <cuda_runtime.h>
#include <cstddef>
#include <cstdint>
#include "detail/image_operations_cuda.h"
#include "image_operations.h"
namespace mmltk::backend::imaging::raster {
const char* validate_bgr_split_to_planar_float_args(
 const std::size_t src_pitch_bytes, const std::uint32_t src_width, const std::uint32_t src_height, const std::uint32_t dst_width, const std::uint32_t dst_height, const std::uintptr_t stream) {
 return detail::validate_bgr_split_to_planar_float_args(src_pitch_bytes, src_width, src_height, dst_width, dst_height, reinterpret_cast<cudaStream_t>(stream));
}
std::int32_t launch_bgr_split_to_planar_float(const std::uint8_t* src, const std::size_t src_pitch_bytes, const std::uint32_t src_width, const std::uint32_t src_height, float* dst,
 const std::uint32_t dst_width, const std::uint32_t dst_height, const std::uintptr_t stream) {
 return static_cast<std::int32_t>(
  detail::launch_bgr_to_planar(src, src_pitch_bytes, src_width, src_height, dst, dst_width, dst_height, PlanarRgbType::Float32, nullptr, reinterpret_cast<cudaStream_t>(stream)));
}
std::int32_t launch_bgr_to_normalized_planar_rgb(const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height, void* dst, std::uint32_t dst_width,
 std::uint32_t dst_height, PlanarRgbType type, PlanarRgbNormalization normalization, std::uintptr_t stream) {
 return static_cast<std::int32_t>(detail::launch_bgr_to_planar(src, src_pitch_bytes, src_width, src_height, dst, dst_width, dst_height, type, &normalization, reinterpret_cast<cudaStream_t>(stream)));
}
std::int32_t launch_bgr_vertical_flip_in_place_pitched(std::uint8_t* buffer, const std::size_t pitch_bytes, const std::uint32_t width, const std::uint32_t height, const std::uintptr_t stream) {
 return static_cast<std::int32_t>(detail::launch_bgr_vertical_flip_in_place_pitched(buffer, pitch_bytes, width, height, reinterpret_cast<cudaStream_t>(stream)));
}
}  // namespace mmltk::backend::imaging::raster
