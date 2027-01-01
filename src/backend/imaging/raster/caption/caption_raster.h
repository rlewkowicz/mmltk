#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include "native_caption_metrics.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/device_context.h"

/// Render image overlays and convert between device pixel layouts.
namespace mmltk::backend::imaging::raster {
/// Place one catalog caption with an optional numeric suffix.
struct NamedCaption final {
  /// Zero-based index into the prepared names.
  std::uint32_t name = 0U;
  /// Signed left position in destination pixels.
  int x = 0;
  /// Signed top position in destination pixels.
  int y = 0;
  /// RGB bytes used for the opaque panel and foreground contrast choice.
  std::array<std::uint8_t, 3> background{};
  /// Borrow at most 32 supported numeric ASCII characters until Draw returns.
  std::string_view suffix{};
};

/// Reuse a prepared glyph atlas and draw buffers. Settle the caller’s stream before another draw,
/// preparation or destruction.
class CaptionRaster final {
public:
  /// Create context-bound resources and validate the bundled face.
  explicit CaptionRaster(mmltk::frameworks::gpu::DeviceContext);
  /// Release owned buffers after the caller settles pending draws.
  ~CaptionRaster();
  /// Prevent copying the font and device resources.
  CaptionRaster(const CaptionRaster&) = delete;
  /// Disallow sharing draw state through assignment.
  CaptionRaster& operator=(const CaptionRaster&) = delete;
  /// Upload and settle one to 65536 UTF-8 names of at most 256 bytes each. Reject atlases above 64
  /// MiB.
  void Prepare(std::span<const std::string> names);
  /// Queue up to 8192 prepared captions, rejecting invalid names and suffixes. Later captions win
  /// overlap.
  void Draw(mmltk::frameworks::gpu::ImagePlaneView, std::span<const NamedCaption>,
            std::uintptr_t stream) const;
  /// Blend semantic pixels into a matching clean plane on the supplied stream, rejecting mismatched
  /// dimensions.
  static void Composite(mmltk::frameworks::gpu::ImagePlaneView clean,
                        mmltk::frameworks::gpu::ImagePlaneView semantic, std::uintptr_t stream);

private:
  struct Impl;
  /// Own the catalog, glyph coverage and reusable draw storage.
  std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::imaging::raster
