#pragma once
#include "src/backend/media/capture/status.h"
#include "src/backend/media/live/live_capture.h"
#include "src/backend/media/capture/screen_capture_session.h"
#include <optional>
namespace mmltk::backend::media::live {
// Coordinate revisions belong to a selected monitor. PipeWire format generations
// may change without changing its pixel coordinate system.
class LiveScreenRegion final {
public:
 explicit LiveScreenRegion(VisualExtent capacity) : capacity_(capacity) {}
 void authorize() noexcept { facts_.mode = LiveCaptureMode::WaitingForSource; }
 bool observe(const capture::ScreenGeometry&);
 capture::Status edit(const LiveCropCommand&);
 const LiveCaptureFacts& facts() const noexcept { return facts_; }
 LiveOutputGeometry output() const noexcept;

private:
 VisualExtent capacity_{};
 std::optional<capture::ScreenGeometry> mapping_;
 LiveCaptureFacts facts_{};
 bool initial_edit_ = true;
};
}  // namespace mmltk::backend::media::live
