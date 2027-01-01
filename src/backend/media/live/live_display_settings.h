#pragma once
#include <cmath>
#include <cstdint>
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::media::live {
/// Start inherited detection admission at a confidence of one quarter.
inline constexpr float kDefaultLiveConfidence = 0.25F;
/// Bound box smoothing history to sixty frames.
inline constexpr std::uint32_t kLiveTrackingHistory = 60;

/// Control visible track labels, temporal smoothing and optional annotation-paced output.
struct LiveTrackingSettings final {
  /// Expose tracking identifiers when associated detections are drawn.
  bool enabled = false;
  /// Smooth displayed boxes from tracked observations independently of label visibility.
  bool smooth_boxes = false;
  /// Request annotation pacing for multi-frame smoothing.
  bool pace_to_annotations = false;
  /// Average over one to sixty frames, using five by default.
  MMLTK_MINIMUM(std::uint32_t, 1)
  MMLTK_MAXIMUM(std::uint32_t, kLiveTrackingHistory) std::uint32_t history_frames = 5;
  /// Allow zero to six hundred missing frames before expiring an association.
  MMLTK_MINIMUM(std::uint32_t, 0) MMLTK_MAXIMUM(std::uint32_t, 600) std::uint32_t lost_frames = 30;

  /// Require requested pacing, enabled smoothing and a history longer than one frame.
  [[nodiscard]] bool paced() const noexcept {
    return pace_to_annotations && smooth_boxes && history_frames > 1;
  }

  /// Compare tracking configuration including the association and smoothing windows.
  bool operator==(const LiveTrackingSettings&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveTrackingSettings)

/// Specify confidence defaults, overlay visibility, mask appearance and temporal presentation.
struct LiveDisplaySettings final {
  /// Supply a unit-interval confidence cutoff for detections without an override.
  MMLTK_UNIT_FLOAT float confidence = kDefaultLiveConfidence;
  /// Enable textual annotations for visible detections.
  bool labels = true;
  /// Draw segmentation support for admitted instances.
  bool masks = true;
  /// Draw bounding rectangles for visible detections.
  bool boxes = true;
  /// Render available joints and connecting edges.
  bool skeletons = true;
  /// Show available keypoint uncertainty independently of skeleton visibility.
  bool uncertainty = false;
  /// Select neon mask rendering with adjustable alpha.
  bool neon_masks = false;
  /// Set finite neon opacity between zero and one, defaulting to seventy percent.
  MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) MMLTK_FINITE float mask_opacity = 0.7F;
  /// Carry the association and smoothing settings used for this display.
  LiveTrackingSettings tracking{};

  /// Round neon opacity to an eight-bit alpha or return the ordinary fixed value of 115.
  [[nodiscard]] std::uint8_t mask_alpha() const noexcept {
    return neon_masks ? static_cast<std::uint8_t>(std::lround(mask_opacity * 255))
                      : std::uint8_t{115};
  }

  /// Compare confidence, every overlay choice and tracking settings.
  bool operator==(const LiveDisplaySettings&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDisplaySettings)
}  // namespace mmltk::backend::media::live
