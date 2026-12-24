#pragma once
#include "src/backend/media/capture/detail/screencast_portal.h"
#include "src/backend/media/capture/screen_capture_session.h"
#include <functional>
#include <memory>
#include <optional>
namespace mmltk::backend::media::capture::detail {
class PipeWireStream final {
public:
 PipeWireStream(GMainContext*, const ScreenCaptureOptions&, std::function<void(Status)>);
 ~PipeWireStream();
 Status open(AuthorizedMonitor);
 void service();
 Status close();
 CaptureSessionIdentity identity() const noexcept;
 void set_rate_cap(SourceRate);
 SourceCadence rates() const;
 std::optional<ScreenGeometry> geometry() const;
 ScreenFrameLease acquire(std::uint64_t after) const;

private:
 struct Impl;
 std::unique_ptr<Impl> impl_;
};
}  // namespace mmltk::backend::media::capture::detail
