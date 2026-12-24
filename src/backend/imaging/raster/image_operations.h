#pragma once
#include "src/frameworks/gpu/image/image_types.h"
#include <cstddef>
#include <cstdint>
#include <span>
namespace mmltk::backend::imaging::raster {
// One pointwise composition into an exclusive packed grant or final RGBA
// display allocation. A missing semantic plane performs only conversion.
struct BgrComposition {
 const std::uint8_t* clean{};
 std::size_t clean_pitch{};
 const std::uint8_t* semantic{};
 std::size_t semantic_pitch{};
 std::uint8_t* destination{};
 std::size_t pitch{};
 unsigned width{}, height{};
 frameworks::gpu::ImagePlaneDescriptor input{.format = frameworks::gpu::ImageFormat::Bgr8};
 frameworks::gpu::ImageFormat output = frameworks::gpu::ImageFormat::Rgba8;
};
[[nodiscard]] std::int32_t compose_bgr(const BgrComposition&, std::uintptr_t stream);
// Annotation uses the same integer nearest-pixel transform as scale_rgba.
[[nodiscard]] std::int32_t scale_bgr_to_rgba(const std::uint8_t* input, std::size_t input_pitch, int width, int height, std::uint8_t* output, std::size_t output_pitch, int target_width,
 int target_height, std::uintptr_t stream, frameworks::gpu::ImagePlaneDescriptor descriptor = {.format = frameworks::gpu::ImageFormat::Bgr8}, bool bilinear = false);
// Producer coordinates are specified in pixels after portal crop and rotation.
struct TextureSampling {
 int x{}, y{}, dx_x{}, dx_y{}, dy_x{}, dy_y{};
 unsigned region_width{}, region_height{};
 frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr;
};
[[nodiscard]] std::int32_t sample_texture_packed(std::uint64_t texture, TextureSampling sampling, std::uint8_t* output, std::size_t pitch, unsigned width, unsigned height, std::uintptr_t stream);
// Bilinear stretch from pitched BGR bytes to contiguous RGB float planes [0,1].
// Uses half-pixel centers and clamped edges (align_corners=false), with no padding.
[[nodiscard]] std::int32_t launch_bgr_split_to_planar_float(
 const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height, float* dst, std::uint32_t dst_width, std::uint32_t dst_height, std::uintptr_t stream);
// Normalize unit RGB before the final typed planar store. Channel parameters are consumed by the launch.
enum class PlanarRgbType : std::uint8_t { Float32, Float16 };
enum class PlanarSampling : std::uint8_t { Bilinear, Nearest };
struct PlanarCrop final {
 std::uint32_t x{}, y{}, width{}, height{};
 void* output{};
 std::size_t bytes{};
 bool operator==(const PlanarCrop&) const = default;
};
// Retained on the device. Only the source address changes at publication.
struct PlanarTransform final {
 std::size_t pitch{};
 std::uint32_t width{}, height{}, target{}, count{};
 PlanarRgbType type{};
 frameworks::gpu::SourceChannels order{};
 float mean[3]{}, stddev[3]{};
 bool operator==(const PlanarTransform&) const = default;
};
[[nodiscard]] bool valid_planar_crops(const PlanarTransform&, std::span<const PlanarCrop>) noexcept;
[[nodiscard]] std::int32_t launch_planar_crops(const std::uint8_t* const* source, const PlanarTransform&, const PlanarCrop* device_crops, std::uintptr_t stream, PlanarSampling);
struct PlanarRgbNormalization {
 std::span<const float, 3> mean;
 std::span<const float, 3> stddev;
};
[[nodiscard]] std::int32_t launch_bgr_to_normalized_planar_rgb(const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height, void* dst,
 std::uint32_t dst_width, std::uint32_t dst_height, PlanarRgbType type, PlanarRgbNormalization normalization, std::uintptr_t stream,
 frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr);
[[nodiscard]] std::int32_t launch_bgr_vertical_flip_in_place_pitched(std::uint8_t* buffer, std::size_t pitch_bytes, std::uint32_t width, std::uint32_t height, std::uintptr_t stream);
[[nodiscard]] const char* validate_bgr_split_to_planar_float_args(
 std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height, std::uint32_t dst_width, std::uint32_t dst_height, std::uintptr_t stream);
}  // namespace mmltk::backend::imaging::raster
