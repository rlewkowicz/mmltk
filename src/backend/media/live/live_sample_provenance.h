#pragma once
#include "live_capture_geometry.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include <array>
#include <memory>
#include <vector>

namespace mmltk::backend::media::live {
/// Preserve routing and model identities for reviews and segments that outlive the active
/// configuration.
struct LiveSampleProvenance final {
  /// Keep model and class selection in captured crop order.
  std::vector<LiveCropRoute> routes;
  /// Share the exact artifact metadata associated with each model slot.
  std::array<std::shared_ptr<const ml::runtime::AnalysisArtifact>, kLiveModelSlots> models{};
};
}  // namespace mmltk::backend::media::live
