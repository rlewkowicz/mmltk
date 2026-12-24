#pragma once
#include <memory>
#include <stop_token>
#include <utility>
#include <vector>
#include "analysis_frame.h"
#include "live_tracker.h"
#include "../live_decision.h"
#include "live_device_types.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/backend/imaging/raster/image_assist.h"
#include "src/frameworks/gpu/image/image_buffer.h"
namespace mmltk::backend::media::live {
// Device-local workspace and preview allocations are reused by this evaluator.
class LiveDecisionWorker final {
public:
 LiveDecisionWorker(int device, const gpu::DeviceExecution& execution, std::shared_ptr<LiveCudaReleaseStatus> release)
     : tracker_(execution.placement.numa_node), device_(device), execution_(execution), release_(std::move(release)) {}
 void Evaluate(LiveAnalyzedInput&, std::shared_ptr<const LivePolicyRead>, std::stop_token, LiveViewRequest = {});

private:
 [[nodiscard]] std::shared_ptr<LiveAssistPlane> ReservePreview(std::size_t bytes);
 void Stitch(LiveFrameDecisions&, std::span<const LiveAnalysisRegion>, imaging::VisualExtent);
 void LimitDetections(LiveFrameDecisions&);
 struct StitchCandidate {
  std::uint32_t ordinal;
  std::array<float, 4> box;
  bool clipped{};
 };
 struct StitchGroup {
  std::uint32_t representative{};
  std::array<float, 4> box{};
  std::size_t parent{}, count{};
 };
 std::vector<StitchCandidate> stitching_;
 std::vector<StitchGroup> merged_;
 std::vector<std::size_t> spatial_;
 std::vector<float> right_;
 LiveTracker tracker_;
 int device_;
 const gpu::DeviceExecution& execution_;
 std::shared_ptr<LiveCudaReleaseStatus> release_;
 std::vector<std::shared_ptr<LiveAssistPlane>> previews_;
 std::vector<std::shared_ptr<LiveRefinedMasks>> refinements_;
 std::array<std::vector<imaging::raster::AssistInstance>, kLiveLayerCapacity> detection_domains_;
 struct GroupedCandidate {
  std::size_t ordinal;
  std::uint16_t layers;
 };
 std::vector<GroupedCandidate> grouped_;
 std::vector<std::size_t> submitted_ordinals_;
 std::vector<imaging::raster::AssistInstance> instances_;
 std::vector<float> evidence_;
 std::vector<imaging::raster::AssistRefinement> targets_;
 std::vector<imaging::raster::AssistMaskOcclusion> occlusion_;
 std::unique_ptr<imaging::raster::ImageAssistWorkspace> workspace_;
};
}  // namespace mmltk::backend::media::live
