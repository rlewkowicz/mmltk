#pragma once
#include "frameworks/gpu/image/image_types.h"
#include <cstddef>
#include <cstdint>
#include <span>

namespace mmltk::backend::imaging::raster {
/// Convert a clean plane into exclusive packed or RGBA storage with optional semantic compositing.
/// Pixels beyond semantic coverage still undergo conversion.
struct BgrComposition {
  /// Borrow the first source pixel through stream completion.
  const std::uint8_t* clean{};
  /// Source scanline spacing in bytes.
  std::size_t clean_pitch{};
  /// Optional RGBA input covering the same image.
  const std::uint8_t* semantic{};
  /// Overlay byte stride, zero when the overlay is absent.
  std::size_t semantic_pitch{};
  /// Writable output, allowing exact in-place editing of a packed source with matching pitch.
  std::uint8_t* destination{};
  /// Destination byte spacing between rows.
  std::size_t pitch{};
  /// Number of pixels to convert across each row.
  unsigned width{};
  /// Number of source and destination rows.
  unsigned height{};
  /// Clean non-RGBA source description including any plane spacing.
  frameworks::gpu::ImagePlaneDescriptor input{.format = frameworks::gpu::ImageFormat::Bgr8};
  /// Choose packed RGB, BGR or RGBA. In-place conversion retains the input format.
  frameworks::gpu::ImageFormat output = frameworks::gpu::ImageFormat::Rgba8;
};

/// Queue conversion and optional blending on a nonzero stream. Invalid layouts or unsupported
/// overlap return invalid-value status.
[[nodiscard]] std::int32_t compose_bgr(const BgrComposition&, std::uintptr_t stream);
/// Scale disjoint clean and RGBA surfaces on a nonzero stream using integer nearest sampling by
/// default or bilinear interpolation.
[[nodiscard]] std::int32_t scale_bgr_to_rgba(const std::uint8_t* input, std::size_t input_pitch,
                                             int width, int height, std::uint8_t* output,
                                             std::size_t output_pitch, int target_width,
                                             int target_height, std::uintptr_t stream,
                                             frameworks::gpu::ImagePlaneDescriptor descriptor =
                                                 {.format = frameworks::gpu::ImageFormat::Bgr8},
                                             bool bilinear = false);

/// Describe producer-pixel coordinates after portal cropping and rotation.
struct TextureSampling {
  /// Texture column corresponding to the transformed origin.
  int x{};
  /// Texture row corresponding to the transformed origin.
  int y{};
  /// Change in source column per horizontal region pixel.
  int dx_x{};
  /// Change in source row per horizontal region pixel.
  int dx_y{};
  /// Change in source column per vertical region pixel.
  int dy_x{};
  /// Change in source row per vertical region pixel.
  int dy_y{};
  /// Transformed region width before output scaling.
  unsigned region_width{};
  /// Transformed region height before output scaling.
  unsigned region_height{};
  /// Select RGB or BGR byte order for the sampled output.
  frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr;
};

/// Sample texture centers into pitched triples on a nonzero stream. All dimensions must be between
/// one and 32768.
[[nodiscard]] std::int32_t sample_texture_packed(std::uint64_t texture, TextureSampling sampling,
                                                 std::uint8_t* output, std::size_t pitch,
                                                 unsigned width, unsigned height,
                                                 std::uintptr_t stream);
/// Stretch pitched BGR bytes into contiguous unit RGB float planes using half-pixel bilinear
/// sampling and clamped edges without padding.
[[nodiscard]] std::int32_t launch_bgr_split_to_planar_float(
    const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width,
    std::uint32_t src_height, float* dst, std::uint32_t dst_width, std::uint32_t dst_height,
    std::uintptr_t stream);
// Normalize unit RGB before the final typed planar store. Channel parameters are consumed by the launch.
/// Choose the destination element precision after normalization.
enum class PlanarRgbType : std::uint8_t {
  /// Store each normalized channel as a single-precision float.
  Float32,
  /// Round each normalized channel to half precision.
  Float16
};
/// Select the spatial sampling rule for batched crops.
enum class PlanarSampling : std::uint8_t {
  /// Interpolate surrounding source samples with replicated borders.
  Bilinear,
  /// Select one source sample per output position.
  Nearest
};

/// Bind a contained source rectangle to a distinct planar destination.
struct PlanarCrop final {
  /// First input column of the crop.
  std::uint32_t x{};
  /// First input row of the crop.
  std::uint32_t y{};
  /// Positive count of source columns.
  std::uint32_t width{};
  /// Positive count of source rows.
  std::uint32_t height{};
  /// Aligned device address for three contiguous square planes.
  void* output{};
  /// Available output storage in bytes.
  std::size_t bytes{};
  /// Compare source geometry, destination address and capacity.
  bool operator==(const PlanarCrop&) const = default;
};

/// Retain crop transformation parameters across publications while updating the source address
/// separately.
struct PlanarTransform final {
  /// Byte pitch of the packed three-channel source.
  std::size_t pitch{};
  /// Pixel width against which every source crop’s right edge is checked.
  std::uint32_t width{};
  /// Number of source rows available to all crops in this batch.
  std::uint32_t height{};
  /// Positive square output side whose pixel count fits 32 bits.
  std::uint32_t target{};
  /// Number of device crop descriptors, one through 65535.
  std::uint32_t count{};
  /// Element precision shared by all destinations.
  PlanarRgbType type{};
  /// Channel order of the packed source.
  frameworks::gpu::SourceChannels order{};
  /// Finite RGB offsets subtracted after conversion to unit range.
  float mean[3]{};
  /// Finite positive per-channel divisors.
  float stddev[3]{};
  /// Compare layout, dimensions, precision, channel order and normalization parameters.
  bool operator==(const PlanarTransform&) const = default;
};

/// Check crop count, source containment, finite normalization and aligned, sufficiently large,
/// disjoint outputs.
[[nodiscard]] bool valid_planar_crops(const PlanarTransform&, std::span<const PlanarCrop>) noexcept;
/// Validate the host crop plan before launching its device copy with a device source pointer slot.
/// Keep all referenced storage alive through stream completion.
[[nodiscard]] std::int32_t launch_planar_crops(const std::uint8_t* const* source,
                                               const PlanarTransform&,
                                               const PlanarCrop* device_crops,
                                               std::uintptr_t stream, PlanarSampling);

/// Borrow three-channel normalization parameters consumed during launch.
struct PlanarRgbNormalization {
  /// Three finite means in RGB order.
  std::span<const float, 3> mean;
  /// Three positive finite standard deviations in RGB order.
  std::span<const float, 3> stddev;
};

/// Stretch packed source bytes, normalize unit RGB and write the requested planar precision on a
/// non-null stream.
[[nodiscard]] std::int32_t launch_bgr_to_normalized_planar_rgb(
    const std::uint8_t* src, std::size_t src_pitch_bytes, std::uint32_t src_width,
    std::uint32_t src_height, void* dst, std::uint32_t dst_width, std::uint32_t dst_height,
    PlanarRgbType type, PlanarRgbNormalization normalization, std::uintptr_t stream,
    frameworks::gpu::SourceChannels order = frameworks::gpu::SourceChannels::Bgr);
/// Swap packed BGR rows in place using the supplied byte pitch. One valid row requires no work.
[[nodiscard]] std::int32_t launch_bgr_vertical_flip_in_place_pitched(std::uint8_t* buffer,
                                                                     std::size_t pitch_bytes,
                                                                     std::uint32_t width,
                                                                     std::uint32_t height,
                                                                     std::uintptr_t stream);
/// Return a static diagnostic for invalid dimensions, stride, address range or stream, otherwise
/// null.
[[nodiscard]] const char* validate_bgr_split_to_planar_float_args(
    std::size_t src_pitch_bytes, std::uint32_t src_width, std::uint32_t src_height,
    std::uint32_t dst_width, std::uint32_t dst_height, std::uintptr_t stream);
}  // namespace mmltk::backend::imaging::raster
