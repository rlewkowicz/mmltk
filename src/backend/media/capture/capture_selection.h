#pragma once
#include "src/backend/media/capture/capture_transport.h"
#include "src/frameworks/gpu/image/image_geometry.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::media::capture {
struct CaptureSelection final {
 CaptureTransport camera = CaptureTransport::Auto;
 DesktopTransport desktop = DesktopTransport::Auto;
 frameworks::gpu::SourceChannels clean_order = frameworks::gpu::SourceChannels::Bgr;
 [[nodiscard]] constexpr bool valid_order() const noexcept {
  return clean_order == frameworks::gpu::SourceChannels::Rgb || clean_order == frameworks::gpu::SourceChannels::Bgr;
 }
 bool operator==(const CaptureSelection&) const = default;
};
MMLTK_REFLECT_FIELDS(CaptureSelection)
}  // namespace mmltk::backend::media::capture
