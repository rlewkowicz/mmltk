#pragma once
#include <memory>
#include <stop_token>
#include <utility>
#include <vector>
#include "analysis_frame.h"
#include "../live_decision.h"
#include "live_device_types.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/backend/imaging/raster/image_assist.h"
#include "src/frameworks/gpu/image/image_buffer.h"
namespace mmltk::backend::media::live {
// Device-local workspace and preview allocations are reused by this evaluator.
class LiveDecisionWorker final {
public:
 LiveDecisionWorker(int device, const gpu::DeviceExecution& execution, std::shared_ptr<LiveCudaReleaseStatus> release) : device_(device), execution_(execution), release_(std::move(release)) {}
 void Evaluate(LiveAnalyzedInput&, std::shared_ptr<const LivePolicyRead>, std::stop_token, LiveViewRequest = {});

private:
 [[nodiscard]] std::shared_ptr<LiveAssistPlane> ReservePreview(std::size_t bytes);
 int device_;
 const gpu::DeviceExecution& execution_;
 std::shared_ptr<LiveCudaReleaseStatus> release_;
 std::vector<std::shared_ptr<LiveAssistPlane>> previews_;
 struct GroupedCandidate {
  std::size_t ordinal;
  std::uint16_t layers;
 };
 std::vector<GroupedCandidate> grouped_;
 std::vector<imaging::raster::AssistInstance> instances_;
 std::vector<float> evidence_;
 std::unique_ptr<imaging::raster::ImageAssistWorkspace> workspace_;
};
}  // namespace mmltk::backend::media::live
