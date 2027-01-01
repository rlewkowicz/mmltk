#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "backend/media/live/live_candidate_facts.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/live_detection_policy.h"
#include "backend/media/live/live_frame_id.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/presentation/runtime/visual_diagnostics.h"
#include "controller/presentation/visual/visual_document.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller {
/// Exposes the source and crop geometry attached to each Live image.
using backend::media::live::LiveFrameGeometry;
/// Identifies capture frames independently of presentation revisions.
using backend::media::live::LiveFrameId;

/// Carries display facts and decision evidence for one published Live image.
struct LiveImageMetadata final {
  /// Records the source mapping and crop used for this output.
  LiveFrameGeometry capture{};
  /// Identifies the presented image and its pixel dimensions.
  VisualFrame frame{};
  /// Binds metadata to the reserved document available for subsequent inspection.
  VisualDocumentFacts document{};
  /// Distinguishes completed inference from capture without model results.
  bool analyzed = false;
  /// Identifies the model installation responsible for the published analysis.
  std::uint64_t model_generation{};
  /// Links redraws of the same acquisition to its original source identity.
  LiveFrameId capture_frame{};
  /// Records the policy revision used to calculate candidate decisions.
  std::uint64_t decision_revision{};
  /// Indicates whether the decision pass applied a preview.
  bool preview_applied{};
  /// Preserves the view requested for this decision result.
  backend::media::live::LiveViewRequest view{};
  /// Contains a byte-limited explanation when assist processing failed.
  MMLTK_MAX_BYTES(kVisualFailureByteCapacity) std::string assist_failure {};
  /// Describes the background clipping regions in the projected view.
  MMLTK_MAX_ITEMS(backend::media::live::kLiveRegionCapacity +
                  backend::ml::runtime::kMaximumAnalysisRegions)
  std::vector<VisualRegion> background{};
  /// Preserves original per-region candidate ordinals across display filtering. Held policy edits
  /// retain every decision.
  MMLTK_MAX_ITEMS(backend::ml::runtime::kMaximumAnalysisRegions)
  std::vector<std::uint32_t> region_candidate_counts{};
  /// Indicates that held edits can inspect hidden as well as displayed decisions.
  bool complete_decisions{};
  /// Contains displayed candidate evidence or the complete set requested for held editing.
  MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity)
  std::vector<backend::media::live::LiveDecision> decisions{};
  /// Supplies optional display labels for admitted detections and authored objects.
  MMLTK_MAX_ITEMS(contracts::kAnnotationObjectCapacity) std::vector<VisualObjectLabel> labels {};
};
MMLTK_REFLECT_FIELDS(LiveImageMetadata)
}  // namespace mmltk::controller
