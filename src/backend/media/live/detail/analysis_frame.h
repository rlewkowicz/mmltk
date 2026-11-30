#pragma once
#include "live_device_types.h"
#include "src/backend/ml/runtime/analysis_provider.h"
#include <memory>
namespace mmltk::backend::media::live {
struct LiveAnalyzedInput {
 DeviceFrameLease source;
 std::shared_ptr<const ml::runtime::AnalysisAnnotationStorage> annotations;
 std::uint64_t generation{};
};
}
