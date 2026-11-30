#pragma once
#include "src/backend/media/live/live_display_settings.h"
#include "live_device_types.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include <cstdint>
#include <memory>
namespace mmltk::backend::media::live {
struct LiveAnalyzedInput {
 DeviceFrameLease source;
 std::shared_ptr<const ml::runtime::AnalysisAnnotationStorage> annotations{};
 std::uint64_t generation{}, display_revision{};
 LiveDisplaySettings display{};
};
}  // namespace mmltk::backend::media::live
