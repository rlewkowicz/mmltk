#pragma once
#include "capture_transport.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/reflection/reflected_declarations.h"

/// Acquires camera and desktop frames and coordinates their handoff to GPU consumers.
namespace mmltk::backend::media::capture {
/// Pairs the preferred camera and desktop routes with the required clean image channel order.
struct CaptureSelection final {
  /// Camera acquisition path, initially selected automatically.
  CaptureTransport camera = CaptureTransport::Auto;
  /// Desktop capture path, initially chosen by admission checks.
  DesktopTransport desktop = DesktopTransport::Auto;
  /// Packed color order for clean images, defaulting to BGR.
  frameworks::gpu::SourceChannels clean_order = frameworks::gpu::SourceChannels::Bgr;

  /// Accept only three-channel RGB or BGR output.
  [[nodiscard]] constexpr bool valid_order() const noexcept {
    return clean_order == frameworks::gpu::SourceChannels::Rgb ||
           clean_order == frameworks::gpu::SourceChannels::Bgr;
  }

  /// Compare both requested routes and the clean channel order.
  bool operator==(const CaptureSelection&) const = default;
};
MMLTK_REFLECT_FIELDS(CaptureSelection)
}  // namespace mmltk::backend::media::capture
