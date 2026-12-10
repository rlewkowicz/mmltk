#pragma once
#include <cstdint>
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::media::live {
inline constexpr float kDefaultLiveConfidence = 0.25F;
inline constexpr std::uint32_t kLiveTrackingHistory = 60;
struct LiveTrackingSettings final {
 bool enabled = false;
 bool smooth_boxes = false;
 MMLTK_MINIMUM(std::uint32_t, 1) MMLTK_MAXIMUM(std::uint32_t, kLiveTrackingHistory) std::uint32_t history_frames = 5;
 MMLTK_MINIMUM(std::uint32_t, 0) MMLTK_MAXIMUM(std::uint32_t, 600) std::uint32_t lost_frames = 30;
 bool operator==(const LiveTrackingSettings&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveTrackingSettings)
struct LiveDisplaySettings final {
 MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE float confidence = kDefaultLiveConfidence;
 bool labels = true, masks = true, boxes = true, skeletons = true, uncertainty = false;
 bool neon_masks = false;
 MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) MMLTK_FINITE float mask_opacity = 0.7F;
 LiveTrackingSettings tracking{};
 bool operator==(const LiveDisplaySettings&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDisplaySettings)
}  // namespace mmltk::backend::media::live
