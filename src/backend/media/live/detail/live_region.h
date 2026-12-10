#pragma once
#include "src/backend/media/capture/status.h"
#include "src/backend/media/live/live_capture.h"
#include "src/backend/media/capture/screen_capture_session.h"
#include <optional>
namespace mmltk::backend::media::live {
// Coordinate revisions belong to the source's pixel coordinate system, independently
// of the capture transport's physical buffer generations.
class LiveRegion final {
public:
 explicit LiveRegion(VisualExtent capacity, LiveSource source = LiveSource::Screen, VisualExtent preferred = kDefaultLiveCrop, std::vector<LiveCropPlacement> placements = {})
     : capacity_(capacity), preferred_(preferred), placements_(std::move(placements)), facts_(LiveCaptureFacts::initial(source)) {}
 void authorize() noexcept { facts_.mode = LiveCaptureMode::WaitingForSource; }
 bool observe(const capture::ScreenGeometry&);
 bool observe(capture::CaptureSessionIdentity, VisualExtent);
 capture::Status edit(const LiveCropCommand&);
 const LiveCaptureFacts& facts() const noexcept { return facts_; }
 LiveOutputGeometry output() const noexcept;

private:
 void update(std::uint64_t session, VisualExtent bounds);
 VisualExtent capacity_{}, preferred_{};
 std::vector<LiveCropPlacement> placements_;
 std::optional<capture::ScreenGeometry> mapping_;
 LiveCaptureFacts facts_{};
 bool initial_edit_ = true;
};
}  // namespace mmltk::backend::media::live
