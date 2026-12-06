#pragma once
#include "src/backend/media/live/live_display_settings.h"
#include "live_device_types.h"
#include "../live_decision.h"
#include "../live_analysis_product.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include <cstdint>
#include "src/frameworks/gpu/cuda/device_execution.h"
#include <memory>
namespace mmltk::backend::media::live {
struct LiveAssistPlane final {
 explicit LiveAssistPlane(int device, std::shared_ptr<LiveCudaReleaseStatus> release) : storage(device,std::move(release)) {}
 LiveRetainedCudaStorage storage;
 std::size_t capacity{};
 std::uint8_t* rgba{};
};
struct LiveManualLayer final {
 LiveManualLayer(int device,std::shared_ptr<LiveCudaReleaseStatus> release) : storage(device,std::move(release)) {}
 LiveRetainedCudaStorage storage;
 OverlayView view;
};
struct LiveAnalysisOrigin final {
 int device;
 gpu::DeviceExecution execution;
 std::shared_ptr<LiveCudaReleaseStatus> release;
 std::shared_ptr<LivePolicyCompiler> policies;
};
struct LiveAnalyzedInput {
 DeviceFrameLease source;
 std::shared_ptr<const ml::runtime::AnalysisAnnotationStorage> annotations{};
 std::uint64_t generation{}, display_revision{};
 LiveDisplaySettings display{};
 std::shared_ptr<const LiveAnalysisProduct> raw;
 std::shared_ptr<const LiveFrameDecisions> decisions;
 std::shared_ptr<const LiveAssistPlane> preview;
 std::shared_ptr<const LiveAnalysisOrigin> origin;
 std::shared_ptr<const LiveManualLayer> manual;
 std::string decision_failure;  // Required decision storage was refused; raw input remains observable.
};
}  // namespace mmltk::backend::media::live
