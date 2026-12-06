#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
namespace mmltk::backend::imaging::raster {
// Bilinear stretch from pitched BGR bytes to contiguous RGB float planes [0,1].
// Uses half-pixel centers and clamped edges (align_corners=false), with no padding.
[[nodiscard]] std::int32_t launch_bgr_split_to_planar_float(
 const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height, float* dst, std::uint32_t dst_width, std::uint32_t dst_height, std::uintptr_t stream);
// Normalize unit RGB before the final typed planar store. Channel parameters are consumed by the launch.
enum class PlanarRgbType : std::uint8_t { Float32, Float16 };
struct PlanarRgbNormalization {
 std::span<const float, 3> mean;
 std::span<const float, 3> stddev;
};
[[nodiscard]] std::int32_t launch_bgr_to_normalized_planar_rgb(const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height,
 void* dst, std::uint32_t dst_width, std::uint32_t dst_height, PlanarRgbType type, PlanarRgbNormalization normalization, std::uintptr_t stream);
[[nodiscard]] std::int32_t launch_bgr_vertical_flip_in_place_pitched(std::uint8_t* buffer, std::size_t pitch_bytes, std::uint32_t width, std::uint32_t height, std::uintptr_t stream);
[[nodiscard]] const char* validate_bgr_split_to_planar_float_args(
 std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height, std::uint32_t dst_width, std::uint32_t dst_height, std::uintptr_t stream);
}  // namespace mmltk::backend::imaging::raster
