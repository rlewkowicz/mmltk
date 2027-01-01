#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stop_token>
#include <utility>
#include <vector>
#include "backend/media/live/analysis/analysis_frame.h"
#include "live_tracker.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/gpu/live_device_types.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "backend/imaging/raster/image_assist.h"

namespace mmltk::backend::media::live {
class LiveFramePacer;

/// Reuses device-local assist storage and tracking state across frame decisions.
class LiveDecisionWorker final {
public:
  /// Borrow the execution placement and share cleanup status for the selected device.
  LiveDecisionWorker(int device, const gpu::DeviceExecution& execution,
                     std::shared_ptr<LiveCudaReleaseStatus> release)
      : tracker_(execution.placement.numa_node),
        device_(device),
        execution_(execution),
        release_(std::move(release)) {}

  /// Evaluate a completed frame against policy, retaining model facts but withholding finality for
  /// cancelled or failed mask edits.
  void Evaluate(LiveAnalyzedInput&, std::shared_ptr<const LivePolicyRead>, std::stop_token,
                LiveViewRequest = {}, const LiveFrameDecisions* rendered = nullptr,
                LiveFramePacer* playback = nullptr);
  /// Sum preview and refinement capacity in bytes, optionally counting only externally retained
  /// slots.
  [[nodiscard]] std::size_t AssistBytes(bool active_only = false) const noexcept;
  /// Drop idle assist slots or retire the entire pool while outstanding readers retain their
  /// allocations.
  void TrimAssist(bool retire = false) noexcept;

private:
  /// Reuse or grow a slot, yielding playback history first and retrying allocation pressure without
  /// optional playback.
  template <class T>
  [[nodiscard]] std::shared_ptr<T> ReserveAssist(std::vector<std::shared_ptr<T>>&,
                                                 std::size_t bytes, LiveFramePacer*);
  /// Merge same-class overlaps and crop seam fragments while preserving every member's mask support
  /// and the strongest proposal.
  void Stitch(LiveFrameDecisions&, std::span<const LiveAnalysisRegion>, imaging::VisualExtent);
  /// Cap visible representatives per class by descending adjusted score with ordinal tie breaks,
  /// preserving training labels.
  void LimitDetections(LiveFrameDecisions&);

  /// Stores one valid observation for spatial merging.
  struct StitchCandidate {
    /// Identifies the original candidate in the flattened decision list.
    std::uint32_t ordinal;
    /// Captures fixed pixel corners for comparisons within a merge pass.
    std::array<float, 4> box;
    /// Marks boxes touching an internal crop edge within one pixel.
    bool clipped{};
  };

  /// Accumulates a connected set of observations during merging.
  struct StitchGroup {
    /// Selects the strongest candidate for confidence, tracking and display limits.
    std::uint32_t representative{};
    /// Expands to the pixel union of connected observations.
    std::array<float, 4> box{};
    /// Links this component to its root for path compression.
    std::size_t parent{};
    /// Weights unions by membership before becoming the flat output insertion cursor.
    std::size_t count{};
  };

  /// Retains eligible observations and frozen group bounds between merge passes.
  std::vector<StitchCandidate> stitching_;
  /// Holds the reusable disjoint sets for connected detection groups.
  std::vector<StitchGroup> merged_;
  /// Orders candidates for spatial searches and later class ranking.
  std::vector<std::size_t> spatial_;
  /// Stores class-local prefix maxima of right edges to skip nonintersecting boxes.
  std::vector<float> right_;
  /// Preserves motion estimates and identities across successive live frames.
  LiveTracker tracker_;
  /// Selects the GPU for preview and refinement allocations.
  int device_;
  /// Borrows the frame execution placement for workspace setup.
  const gpu::DeviceExecution& execution_;
  /// Propagates resource retirement failures to the owning session.
  std::shared_ptr<LiveCudaReleaseStatus> release_;
  /// Reuses RGBA planes once prior rendered frames release them.
  std::vector<std::shared_ptr<LiveAssistPlane>> previews_;
  /// Recycles refined mask allocations when decisions no longer reference them.
  std::vector<std::shared_ptr<LiveRefinedMasks>> refinements_;
  /// Collects admitted detection geometry for the scope of each assist layer.
  std::array<std::vector<imaging::raster::AssistInstance>, kLiveLayerCapacity> detection_domains_;

  /// Associates a candidate with the exact layer subset applied to it.
  struct GroupedCandidate {
    /// Maps a grouped operation back to its decision row.
    std::size_t ordinal;
    /// Encodes selected layer positions for grouping equivalent operations.
    std::uint16_t layers;
  };

  /// Orders candidates by shared assist criteria for batched evaluation.
  std::vector<GroupedCandidate> grouped_;
  /// Maps compact submissions and occlusion results back to retained target positions.
  std::vector<std::size_t> submitted_ordinals_;
  /// Collects the admitted raster instances for one layer group.
  std::vector<imaging::raster::AssistInstance> instances_;
  /// Receives per-instance assist scores independently of detector confidence.
  std::vector<float> evidence_;
  /// Stages output mask slices for refinement and subsequent retention.
  std::vector<imaging::raster::AssistRefinement> targets_;
  /// Orders overlapping masks by policy for device-side occlusion.
  std::vector<imaging::raster::AssistMaskOcclusion> occlusion_;
  /// Owns reusable GPU assist state whose stream must settle before reuse after refusal.
  std::unique_ptr<imaging::raster::ImageAssistWorkspace> workspace_;
};
}  // namespace mmltk::backend::media::live
