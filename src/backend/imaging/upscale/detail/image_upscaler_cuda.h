#pragma once
#include "upscale_geometry.h"
#include "frameworks/gpu/image/image_types.h"
#include <cuda_runtime_api.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>

namespace mmltk::backend::imaging::upscale {
/// Use a square 256-pixel input tile including model context on each edge.
inline constexpr std::uint32_t kImageUpscalerInputExtent = 256U;
/// Process one tile per tensor invocation.
inline constexpr std::uint32_t kUpscalerTileBatch = 1U;
/// Use three planar channels in red, green, blue order.
inline constexpr std::uint32_t kUpscalerRgbChannels = 3U;
/// Describe batch, channels, height and width as four signed tensor dimensions.
using UpscalerTileShape = std::array<std::int64_t, 4U>;

/// Derive a fixed square float tensor layout with compile-time checks on plane indices and byte
/// size.
template <std::uint64_t Extent>
struct UpscalerTileTensor final {
  static_assert(sizeof(float) == 4U);
  static_assert(Extent > 0U && Extent <= std::numeric_limits<std::int32_t>::max());
  static_assert(kUpscalerTileBatch == 1U && kUpscalerRgbChannels > 0U &&
                kUpscalerRgbChannels <= std::numeric_limits<std::int32_t>::max());
  static_assert(Extent * Extent <= std::numeric_limits<std::uint32_t>::max());
  /// Positive side length in pixels shared by both spatial axes.
  static constexpr auto extent = static_cast<std::uint32_t>(Extent);
  /// NCHW dimensions for one RGB tile.
  static constexpr UpscalerTileShape shape{kUpscalerTileBatch, kUpscalerRgbChannels, extent,
                                           extent};
  /// Number of floats separating neighboring channel starts.
  static constexpr auto plane = static_cast<std::uint32_t>(Extent * Extent);
  static_assert(plane <= std::numeric_limits<std::size_t>::max() / sizeof(float) /
                             kUpscalerTileBatch / kUpscalerRgbChannels);
  /// Total float samples across all batches and channels.
  static constexpr std::size_t elements =
      std::size_t{plane} * kUpscalerTileBatch * kUpscalerRgbChannels;
  /// Device bytes required for the entire contiguous tensor.
  static constexpr std::size_t bytes = elements * sizeof(float);
};

/// Fix the input shape and allocation size for every model tile.
using UpscalerInputTile = UpscalerTileTensor<kImageUpscalerInputExtent>;
/// Derive the model output tensor from the scaled input tile extent.
using UpscalerOutputTile = UpscalerTileTensor<upscaled_extent(kImageUpscalerInputExtent)>;

/// Compare four axes after rank validation, accepting nonpositive actual entries as dynamic.
[[nodiscard]] constexpr bool tile_axes_match(std::span<const std::int64_t> actual,
                                             const UpscalerTileShape& expected) noexcept {
  for (std::size_t axis = 0U; axis < expected.size(); ++axis)
    if (actual[axis] > 0 && actual[axis] != expected[axis])
      return false;
  return true;
}

/// Enqueue CUDA conversions between clean image crops, model tiles and opaque RGBA output.
namespace image_upscaler_cuda {
/// Locate the usable core of a model input tile in crop-relative pixel coordinates.
struct Tile {
  /// Column of the first core pixel relative to the crop's left edge.
  std::uint32_t origin_x = 0U;
  /// Row of the first core pixel relative to the crop's top edge.
  std::uint32_t origin_y = 0U;
  /// Usable input columns after excluding halo and clipping at the crop edge.
  std::uint32_t core_width = 0U;
  /// Usable input rows after excluding halo and clipping at the crop edge.
  std::uint32_t core_height = 0U;
};

/// Reject invalid clean crops and enqueue reflected planar RGB floats on the supplied stream.
/// ShiftLUT uses zero through 255 and other models use unit values.
void prepare_tile(frameworks::gpu::ImagePlaneView source, std::uint32_t crop_x,
                  std::uint32_t crop_y, std::uint32_t crop_width, std::uint32_t crop_height,
                  Tile tile, bool shift_lut, std::uint32_t halo, float* input, cudaStream_t stream);
/// Enqueue the enlarged core without its halo into byte-pitched opaque RGBA storage, keeping the
/// tile and destination alive through stream completion.
void stitch_tile(const float* output, Tile tile, bool shift_lut, std::uint32_t halo,
                 std::uint8_t* restored, std::size_t restored_pitch, std::uint32_t restored_width,
                 std::uint32_t restored_height, cudaStream_t stream);
}  // namespace image_upscaler_cuda
}  // namespace mmltk::backend::imaging::upscale
