module;
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>
/// Share annotation frame storage and capture geometry with scene consumers.
export module mmltk.backend.imaging.annotation.common;
export import mmltk.backend.imaging.annotation.semantic_scene;

/// Keep editable shapes, source frames and persisted scene data together.
export namespace mmltk::backend::imaging::annotation {
/// Color sample with hue in degrees and normalized saturation and value.
using AnnotationHsv = Hsv;
/// Asymmetric tolerance window around a sampled color.
using AnnotationColorRange = ColorRange;
/// Integer pixel bounds with exclusive right and bottom edges.
using AnnotationBox = Box;

/// Identify a capture and share the immutable pixels of its current view.
struct AnnotationFrame {
  /// Source label copied into scene and entity manifests.
  std::string source_name;
  /// Origin used to match saved scenes when available.
  std::filesystem::path source_path;
  /// Frame number used with the source path for persisted lookup.
  std::uint64_t frame_id = 0;
  /// Optional content identity of the originating live frame.
  std::optional<ContentIdentity> live_frame_id;
  /// Number of pixels per stored scanline.
  std::uint32_t width = 0;
  /// Number of stored scanlines.
  std::uint32_t height = 0;
  /// Horizontal capture offset of the first stored pixel.
  std::uint32_t view_x = 0;
  /// Vertical capture offset of the first stored row.
  std::uint32_t view_y = 0;
  /// Full capture width in pixels, defaulting to the view width when zero.
  std::uint32_t capture_width = 0;
  /// Full capture height in pixels, defaulting to the view height when zero.
  std::uint32_t capture_height = 0;
  /// Shared tightly packed BGR bytes in row order, optionally absent.
  std::shared_ptr<const std::vector<std::uint8_t>> pixels_bgr;
};

/// Borrow pixels while their shared storage lives, or a static empty vector when absent.
[[nodiscard]] inline const std::vector<std::uint8_t>& annotation_frame_pixels(
    const AnnotationFrame& frame) noexcept {
  static const std::vector<std::uint8_t> kEmptyAnnotationPixels;
  return frame.pixels_bgr != nullptr ? *frame.pixels_bgr : kEmptyAnnotationPixels;
}

/// Move supplied bytes into new immutable shared storage without changing geometry.
inline void set_annotation_frame_pixels(AnnotationFrame& frame, std::vector<std::uint8_t> pixels) {
  frame.pixels_bgr = std::make_shared<const std::vector<std::uint8_t>>(std::move(pixels));
}

/// Locate a rectangular patch of mask pixels within a capture.
using AnnotationMaskRegion = MaskRegion;
}  // namespace mmltk::backend::imaging::annotation
