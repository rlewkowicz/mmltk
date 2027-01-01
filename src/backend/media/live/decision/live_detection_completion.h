#pragma once
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/live_capture_geometry.h"
#include "backend/media/live/live_sample_provenance.h"
#include "backend/ml/runtime/detector_execution.h"
#include "backend/media/capture/capture_types.h"
#include "backend/media/live/live_decision.h"
#include "backend/imaging/raster/image_assist.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include "backend/ml/runtime/analysis_storage.h"
#include <cstdint>
#include <functional>
#include "frameworks/gpu/cuda/device_execution.h"
#include <memory>
#include <string>
#include <vector>

namespace mmltk::backend::media::live {
struct DeviceFrameView;
struct LiveAnalysisOrigin;
class LiveClassRouting;

/// Publishes each completed inference before display coalescing, retaining the exact clean image
/// and result context.
class LiveDetectionCompletion final {
public:
  /// Return the analyzed frame identity used by presentation.
  [[nodiscard]] LiveFrameId frame() const noexcept;
  /// Require the same frame, model generation and candidate product as the selection.
  [[nodiscard]] bool Matches(const LiveFrameDecisions&) const noexcept;
  /// Require ready candidates, completed refinement and matching selection and spatial policy
  /// binding.
  [[nodiscard]] bool HasFinalDecisions(const LiveFrameDecisions&) const noexcept;
  /// Read the original capture session and source sequence independently of presentation numbering.
  [[nodiscard]] LiveFrameId capture_frame() const noexcept;
  /// Return the source arrival used to check freshness.
  [[nodiscard]] capture::SourceArrival arrival() const noexcept;

  /// Borrow the measured detector interval when available.
  [[nodiscard]] const ml::runtime::DetectorExecution& detector() const noexcept {
    return detector_;
  }

  /// Read the clean frame production timestamp in nanoseconds.
  [[nodiscard]] std::uint64_t produced_ns() const noexcept;
  /// Borrow the sampled source mapping and crop geometry.
  [[nodiscard]] const LiveFrameGeometry& capture() const noexcept;
  /// Acquire an independent image read lease and keep it alive until all consumer work settles.
  [[nodiscard]] imaging::raster::AssistImage image() const;
  /// Borrow the execution placement associated with these device pixels.
  [[nodiscard]] const frameworks::gpu::DeviceExecution& execution() const noexcept;

  /// Identify the model admission that produced this inference.
  [[nodiscard]] std::uint64_t generation() const noexcept { return generation_; }

  /// Borrow class meaning fixed at model admission or route compilation.
  [[nodiscard]] const ml::runtime::AnalysisCatalog& catalog() const noexcept { return catalog_; }

  /// Borrow the settled compact product when readback succeeded.
  [[nodiscard]] const std::shared_ptr<const LiveCandidateProduct>& candidates() const noexcept {
    return candidates_;
  }

  /// Borrow the original decisions for sampling or held-frame reevaluation when present.
  [[nodiscard]] const std::shared_ptr<const LiveFrameDecisions>& initial() const noexcept {
    return initial_;
  }

  /// Borrow model and crop evidence for a routed completion, empty for an unrouted frame.
  [[nodiscard]] const std::shared_ptr<const LiveSampleProvenance>& provenance() const noexcept {
    return provenance_;
  }

  /// Check whether all routed crops were available without judging later policy outcomes.
  [[nodiscard]] bool complete() const noexcept { return !incomplete_; }

  /// Borrow any reason the completed source could not yield a usable result.
  [[nodiscard]] const std::string& refusal() const noexcept { return refusal_; }

private:
  /// Attach retained pixels, annotations and model origin, preserving route evidence and initial
  /// completeness.
  LiveDetectionCompletion(
      std::shared_ptr<const DeviceFrameView>,
      std::shared_ptr<const std::vector<ml::runtime::AnalysisAnnotationStorage>>,
      std::shared_ptr<const LiveAnalysisOrigin>, std::uint64_t generation,
      ml::runtime::AnalysisCatalog, const LiveClassRouting* = nullptr);
  /// Keeps clean image storage independent of display coalescing.
  std::shared_ptr<const DeviceFrameView> pixels_;
  /// Retains each region's device descriptors and underlying result allocation.
  std::shared_ptr<const std::vector<ml::runtime::AnalysisAnnotationStorage>> annotations_;
  /// Shares device placement, cleanup status and policy resolution with retained consumers.
  std::shared_ptr<const LiveAnalysisOrigin> origin_;
  /// Binds downstream decisions to the original model admission.
  std::uint64_t generation_;
  /// Preserves class definitions even after provider replacement.
  ml::runtime::AnalysisCatalog catalog_;
  /// Keeps the submitted crop assignments and model artifacts for routed samples.
  std::shared_ptr<const LiveSampleProvenance> provenance_;
  /// Marks missing or rejected crop output in an otherwise completed inference.
  bool incomplete_{};
  /// Stores measured detector boundaries on the steady timeline.
  ml::runtime::DetectorExecution detector_{};
  /// Retains readback values and any device masks independently of decision revisions.
  std::shared_ptr<const LiveCandidateProduct> candidates_;
  /// Keeps the first selection separate from later display edits.
  std::shared_ptr<const LiveFrameDecisions> initial_;
  /// Preserves the diagnostic accompanying an unusable completed product.
  std::string refusal_;
  friend struct LiveAnalyzedInput;
  friend class LiveAnalyzerWorker;
  friend class LiveFramePacer;
  friend struct test_support::LiveAnalysisFixture;
};

/// Receives shared ownership of one immutable completion before display selection.
using LiveDetectionCallback = std::function<void(std::shared_ptr<const LiveDetectionCompletion>)>;
}  // namespace mmltk::backend::media::live
