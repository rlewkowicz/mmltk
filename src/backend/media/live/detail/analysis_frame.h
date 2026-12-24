#pragma once
#include "src/backend/media/live/live_display_settings.h"
#include "src/backend/imaging/raster/image_assist.h"
#include "live_device_types.h"
#include "../live_detection_completion.h"
#include "../live_decision.h"
#include <cstddef>
#include <utility>
#include <cstdint>
#include "src/frameworks/gpu/cuda/device_execution.h"
#include <memory>
namespace mmltk::backend::media::live {
struct LiveAssistPlane final {
 explicit LiveAssistPlane(int device, std::shared_ptr<LiveCudaReleaseStatus> release) : storage(device, std::move(release)) {}
 LiveRetainedCudaStorage storage;
 std::size_t capacity{};
 std::uint8_t* rgba{};
};
struct LiveRefinedMasks final {
 LiveRefinedMasks(int device, std::shared_ptr<LiveCudaReleaseStatus> release) : storage(device, std::move(release)) {}
 LiveRetainedCudaStorage storage;
 std::size_t capacity{};
 std::vector<imaging::raster::AssistRefinement> targets;
};
struct LiveManualLayer final {
 LiveManualLayer(int device, std::shared_ptr<LiveCudaReleaseStatus> release) : storage(device, std::move(release)) {}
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
 DeviceFrameLease raw_frame{};
 std::shared_ptr<const LiveDetectionCompletion> completion{};
 std::uint64_t display_revision{};
 LiveDisplaySettings display{};
 std::shared_ptr<const LiveFrameDecisions> decisions{};
 std::shared_ptr<const LiveAssistPlane> preview{};
 std::shared_ptr<const LiveManualLayer> manual{};
 // A rendered analysis carries permanent clean custody for Hold, assist
 // and samples. Raw-only overlay work has no detector input to preserve.
 [[nodiscard]] const DeviceFrameLease& source() const noexcept { return completion ? completion->pixels_ : raw_frame; }
 [[nodiscard]] std::uint64_t generation() const noexcept { return completion ? completion->generation() : 0; }
 [[nodiscard]] const auto& origin() const noexcept { return completion->origin_; }
 [[nodiscard]] const auto& annotations() const noexcept { return completion->annotations_; }
 [[nodiscard]] bool HasFinalDecisions() const noexcept {
  return completion && completion->candidates() && completion->candidates()->ready() && decisions && decisions->refinement_complete && decisions->policy && decisions->frame == completion->frame() &&
         decisions->model == generation() && decisions->source.lock() == completion->candidates() && decisions->policy->binding == spatial_binding(completion->capture());
 }
};
}  // namespace mmltk::backend::media::live
