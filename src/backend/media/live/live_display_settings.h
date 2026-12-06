#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::media::live {
inline constexpr float kDefaultLiveConfidence = 0.25F;
struct LiveDisplaySettings final {
 MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE float confidence = kDefaultLiveConfidence;
 bool labels = true, masks = true, boxes = true, skeletons = true, uncertainty = false;
 bool operator==(const LiveDisplaySettings&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDisplaySettings)
}  // namespace mmltk::backend::media::live
