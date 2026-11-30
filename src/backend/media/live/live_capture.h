#pragma once
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/media/capture/status.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <string>
#include <variant>
namespace mmltk::backend::media::live {
using imaging::VisualExtent;
using imaging::VisualRegion;
enum class LiveModelPhase : std::uint8_t { Disabled, Preparing, Ready, Failed };
struct LiveModelState {
 LiveModelPhase phase = LiveModelPhase::Disabled;
 std::string error;
 bool has_masks{}, has_keypoints{};
 bool operator==(const LiveModelState&) const = default;
};
enum class LiveSource : std::uint8_t { Screen, VideoDevice };
enum class LiveCaptureMode : std::uint8_t { Selecting, Editing, Processing, WaitingForSource, Failed };
struct LiveGeometryIdentity final {
 std::uint64_t session{}, generation{};
 bool operator==(const LiveGeometryIdentity&) const = default;
};
struct LiveCrop final {
 LiveGeometryIdentity identity{};
 VisualRegion region{};
};
struct BeginLiveCrop {};
struct CancelLiveCrop {};
using LiveCropCommand = std::variant<BeginLiveCrop, LiveCrop, CancelLiveCrop>;
struct LiveCaptureFacts final {
 LiveSource source = LiveSource::Screen;
 LiveCaptureMode mode = LiveCaptureMode::Selecting;
 LiveGeometryIdentity identity{};
 VisualExtent source_extent{}, maximum_crop{};
 VisualRegion committed{}, default_crop{};
 bool operator==(const LiveCaptureFacts&) const = default;
 static LiveCaptureFacts initial(LiveSource);
 [[nodiscard]] capture::Status check(const LiveCropCommand&) const;
};
struct LiveFrameGeometry final {
 LiveSource source = LiveSource::VideoDevice;
 LiveGeometryIdentity identity{};
 VisualExtent source_extent{};
 VisualRegion sampled{};
 bool preview = false;
 bool operator==(const LiveFrameGeometry&) const = default;
};
struct LiveDisplaySettings final {
 MMLTK_MINIMUM(float, 0.0F) MMLTK_MAXIMUM(float, 1.0F) MMLTK_FINITE float confidence = 0.25F;
 bool labels = true, masks = true, boxes = true, skeletons = true, uncertainty = false;
 bool operator==(const LiveDisplaySettings&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDisplaySettings)
struct LiveOutputGeometry final {
 VisualExtent extent{};
 LiveFrameGeometry capture{};
 std::uint64_t model_generation{};
 LiveDisplaySettings display{};
};
MMLTK_REFLECT_ENUM(LiveModelPhase)
MMLTK_REFLECT_ENUM(LiveSource)
MMLTK_REFLECT_ENUM(LiveCaptureMode)
MMLTK_REFLECT_FIELDS(LiveGeometryIdentity)
MMLTK_REFLECT_FIELDS(LiveCrop)
MMLTK_REFLECT_FIELDS(LiveCaptureFacts)
MMLTK_REFLECT_FIELDS(LiveFrameGeometry)
}  // namespace mmltk::backend::media::live
