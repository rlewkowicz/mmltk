#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include "backend/imaging/annotation/manual_mask_mapping.h"
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace mmltk::backend::media::live {
/// Choose which presentation path draws manual geometry alongside native mask rasterization.
enum class SemanticRenderer : std::uint8_t {
  /// Leave vector geometry and brush feedback to Iced while the worker still renders masks.
  Iced = 0U,
  /// Draw geometry and masks natively for the image-view presentation.
  NativeImageView = 1U,
  /// Enable native geometry and masks for a tile-atlas presentation.
  NativeTileAtlas = 2U,
};

/// Correlate a document snapshot with an acknowledged interaction update.
struct LiveInteractionAck final {
  /// Identify the interaction whose update is represented.
  std::uint64_t interaction = 0U;
  /// Identify the acknowledged step within that interaction.
  std::uint64_t sequence = 0U;

  /// Require nonzero interaction and sequence identifiers.
  [[nodiscard]] bool valid() const noexcept { return interaction != 0U && sequence != 0U; }

  /// Match the same interaction and acknowledged step.
  bool operator==(const LiveInteractionAck&) const noexcept = default;
};

/// Specify opposing overlay corners in signed capture pixels.
struct ManualOverlayBox {
  /// Locate the left edge of a drawable box.
  int x1 = 0;
  /// Locate the upper edge of a drawable box.
  int y1 = 0;
  /// Require a right edge beyond the left coordinate to draw an outline.
  int x2 = 0;
  /// Require a lower edge beyond the upper coordinate to draw an outline.
  int y2 = 0;
  /// Compare all four box coordinates exactly.
  bool operator==(const ManualOverlayBox&) const noexcept = default;
};

/// Place a rectangular mask within the capture pixel grid.
struct ManualOverlayMaskRegion {
  /// Offset the mask's first column from the capture origin in pixels.
  std::uint32_t capture_x = 0;
  /// Offset the mask's first row from the capture origin in pixels.
  std::uint32_t capture_y = 0;
  /// Specify the positive number of pixels in each mask row.
  std::uint32_t width = 0;
  /// Specify the positive number of rows in the mask.
  std::uint32_t height = 0;
  /// Match mask placement and dimensions in the capture.
  bool operator==(const ManualOverlayMaskRegion&) const noexcept = default;
};

/// Encode one nonempty contiguous range of mask pixels.
struct ManualOverlayMaskRun {
  /// Index the first linear pixel at or after the preceding run's exclusive end.
  std::uint32_t offset = 0;
  /// Count covered pixels without extending past the source image.
  std::uint32_t length = 0;
  /// Match both the start and extent of the encoded run.
  bool operator==(const ManualOverlayMaskRun&) const noexcept = default;
};

/// Reuse the annotation source-crop and output-view transform for deferred mask rasterization.
using ManualOverlayDeferredMaskMapping = mmltk::backend::imaging::annotation::ManualMaskMapping;

/// Carry validated geometry and packed input sizes for projecting source runs at draw time.
struct ManualOverlayDeferredMaskProjection {
  /// Describe how the original mask crop maps to the output view.
  ManualOverlayDeferredMaskMapping mapping{};
  /// Bound the projected output inside the capture surface.
  ManualOverlayMaskRegion region{};
  /// Count validated runs for the device rasterizer.
  std::uint32_t run_count = 0;
  /// Reserve two unsigned scalar values per run for upload.
  std::size_t run_value_count = 0;
};

/// Require positive dimensions and check both region ends against the target without wrapping.
[[nodiscard]] bool manual_overlay_mask_region_contained(const ManualOverlayMaskRegion& region,
                                                        std::uint32_t target_width,
                                                        std::uint32_t target_height) noexcept;
/// Return checked projection facts only for representable in-bounds geometry and nonempty ordered
/// nonoverlapping source runs.
[[nodiscard]] std::optional<ManualOverlayDeferredMaskProjection>
validate_manual_overlay_deferred_mask(const ManualOverlayDeferredMaskMapping& mapping,
                                      const ManualOverlayMaskRegion& region,
                                      std::span<const ManualOverlayMaskRun> runs,
                                      std::uint32_t target_width,
                                      std::uint32_t target_height) noexcept;

/// Supply a signed capture-pixel position for a path or keypoint.
struct ManualOverlayPoint {
  /// Place the point horizontally in capture pixels.
  int x = 0;
  /// Place the point vertically in capture pixels.
  int y = 0;
  /// Compare the two integer pixel coordinates.
  bool operator==(const ManualOverlayPoint&) const noexcept = default;
};

/// Connect two entries of one overlay instance's point list.
struct ManualOverlayEdge {
  /// Index the first endpoint within the instance's points.
  std::uint32_t source_index = 0;
  /// Index the second endpoint within the same points.
  std::uint32_t target_index = 0;
  /// Compare both endpoint indices in their recorded order.
  bool operator==(const ManualOverlayEdge&) const noexcept = default;
};

/// Show the current paint or erase footprint without changing the underlying mask.
struct ManualOverlayBrushPreview {
  /// Center the brush horizontally in capture pixels.
  int capture_x = 0;
  /// Center the brush vertically in capture pixels.
  int capture_y = 0;
  /// Set the preview radius in pixels, clamped to at least one for drawing.
  int radius = 1;
  /// Choose the erase outline color instead of the paint color.
  bool erase = false;
  /// Match the brush center, radius and operation.
  bool operator==(const ManualOverlayBrushPreview&) const noexcept = default;
};

/// Override category coloring and native glyph dimensions for one overlay instance.
struct ManualOverlayStyle {
  /// Provide the red color component on the eight-bit scale.
  std::uint8_t r = 255U;
  /// Provide the green color component on the eight-bit scale.
  std::uint8_t g = 255U;
  /// Provide the blue color component on the eight-bit scale.
  std::uint8_t b = 255U;
  /// Control opacity of mask fills, points and styled handles from zero through 255.
  std::uint8_t alpha = 255U;
  /// Draw native outlines and connections at least one pixel thick.
  int line_thickness = 2;
  /// Draw point glyphs with a radius of at least one pixel.
  int point_radius = 3;
  /// Request native selection handles on this instance's positive-area box.
  bool draw_handles = false;
  /// Set the styled handle radius in pixels with a minimum of one.
  int handle_radius = 4;
  /// Compare all color, stroke, glyph and handle settings.
  bool operator==(const ManualOverlayStyle&) const noexcept = default;
};

/// Combine mask data, vector geometry and optional appearance for one document object.
struct ManualOverlayInstance {
  /// Preserve the object's document identity across snapshots.
  std::string instance_id;
  /// Include this object's payloads and primitives in the ordinary draw pass.
  bool enabled = true;
  /// Supply a positive-area rectangle for native outline and handle rendering.
  ManualOverlayBox box{};
  /// Position the dense mask or run projection inside the capture extent.
  ManualOverlayMaskRegion mask_region{};
  /// Supply one byte per region pixel exclusively of runs or deferred mapping.
  std::vector<std::uint8_t> mask;
  /// Represent sparse support as ordered offset and length pairs without a dense mask.
  std::vector<ManualOverlayMaskRun> mask_runs;
  /// Project source-space runs into the target region when a mapping is supplied.
  std::optional<ManualOverlayDeferredMaskMapping> deferred_mask_mapping;
  /// Connect at least two capture points in the listed order for a native path.
  std::vector<ManualOverlayPoint> polyline_points;
  /// Join the last polyline vertex back to the first when enabled.
  bool polyline_closed = false;
  /// Supply individual point glyphs and the endpoint table for skeleton edges.
  std::vector<ManualOverlayPoint> points;
  /// Connect valid point indices when drawing a native skeleton.
  std::vector<ManualOverlayEdge> skeleton_edges;
  /// Select the default overlay palette color when no explicit style is provided.
  std::size_t category_index = 0;
  /// Override palette, alpha and native drawing dimensions for this object.
  std::optional<ManualOverlayStyle> style;
  /// Compare object identity, enabled state, geometry, payloads and style.
  bool operator==(const ManualOverlayInstance&) const = default;
};

/// Publish document and transient interaction geometry as one immutable rendering input.
struct ManualOverlayDocumentSnapshot {
  /// Identify a content-changing publication assigned by the document owner.
  std::uint64_t generation = 0;
  /// Preserve the source document's generation independently of overlay publication numbering.
  std::uint64_t document_generation = 0;
  /// Tie this snapshot to the originating session revision.
  std::uint64_t session_revision = 0;
  /// Carry the interaction update reflected in this publication when known.
  LiveInteractionAck interaction_ack{};
  /// Bound overlay coordinates by this positive capture width in pixels.
  std::uint32_t capture_width = 0;
  /// Bound overlay coordinates by this positive capture height in pixels.
  std::uint32_t capture_height = 0;
  /// Draw persistent document objects in their supplied order.
  std::vector<ManualOverlayInstance> instances;
  /// Draw transient objects after the persistent list under the same combined capacity.
  std::vector<ManualOverlayInstance> interaction_instances;
  /// Index only the persistent instance list for additional selection handles.
  std::optional<std::size_t> selected_instance;
  /// Supply an optional transient native paint or erase cursor.
  std::optional<ManualOverlayBrushPreview> brush_preview;
  /// Select native geometry rendering by default or delegate vector primitives to Iced.
  SemanticRenderer renderer_mode = SemanticRenderer::NativeImageView;

  /// Compare all content and origin metadata while ignoring the publication generation.
  [[nodiscard]] bool same_content(const ManualOverlayDocumentSnapshot& other) const {
    return document_generation == other.document_generation &&
           session_revision == other.session_revision && interaction_ack == other.interaction_ack &&
           capture_width == other.capture_width && capture_height == other.capture_height &&
           instances == other.instances && interaction_instances == other.interaction_instances &&
           selected_instance == other.selected_instance && brush_preview == other.brush_preview &&
           renderer_mode == other.renderer_mode;
  }
};

/// Publish immutable overlay snapshots atomically for readers that can retain earlier versions.
class ManualOverlayDocument {
public:
  /// Create an empty generation-zero document ready for readers.
  ManualOverlayDocument();
  /// Transfer a value snapshot into shared storage and publish only changed content.
  void publish_snapshot(ManualOverlayDocumentSnapshot snapshot);
  /// Reject null, leave equal content untouched and assign a new generation before publication,
  /// requiring callers to stop mutating shared aliases.
  void publish_snapshot(std::shared_ptr<ManualOverlayDocumentSnapshot> snapshot);
  /// Replace content with an empty snapshot carrying the requested capture dimensions.
  void clear(std::uint32_t capture_width, std::uint32_t capture_height);
  /// Acquire shared immutable ownership of the currently published snapshot.
  [[nodiscard]] std::shared_ptr<const ManualOverlayDocumentSnapshot> snapshot() const;
  /// Return the current snapshot only if its publication generation differs from the caller's.
  [[nodiscard]] std::shared_ptr<const ManualOverlayDocumentSnapshot> snapshot_if_changed(
      std::uint64_t last_seen_generation) const;

private:
  /// Keep the latest immutable snapshot available independently of prior readers.
  std::atomic<std::shared_ptr<const ManualOverlayDocumentSnapshot>> snapshot_;
};
}  // namespace mmltk::backend::media::live
