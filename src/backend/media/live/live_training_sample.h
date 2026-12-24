#pragma once
#include "live_analysis_product.h"
#include "live_candidate_facts.h"
#include "live_decision.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/data/mask_run.h"
#include "src/backend/data/sample_geometry.h"
#include <array>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <span>
namespace mmltk::backend::media::live {
class LiveDetectionCompletion;
class LiveTrainingSample final {
public:
 LiveTrainingSample(std::shared_ptr<const LiveDetectionCompletion>, std::shared_ptr<const LiveFrameDecisions>);
 [[nodiscard]] const std::shared_ptr<const LiveDetectionCompletion>& source() const noexcept { return source_; }
 [[nodiscard]] const LiveFrameDecisions& selection() const noexcept { return *selection_; }
 [[nodiscard]] imaging::raster::AssistLease custody() const {
  return imaging::raster::AssistLease::Allocation(std::make_shared<std::pair<decltype(source_), decltype(selection_)>>(source_, selection_));
 }
 struct Object final {
  LiveCandidateOrigin origin;
  data::SampleGeometry::Shape shape;
 };
 // References and device mask descriptors may be borrowed while the sample lives.
 struct Candidate final {
  const LiveDetectionCompletion& source;
  const LiveAnalysisRegion& region;
  const LiveDecision& decision;
  const std::array<float, 4>& proposal;
  const imaging::raster::AssistRefinement* refinement{};
  [[nodiscard]] imaging::raster::AssistInstance Instance() const;
  [[nodiscard]] const data::catalog::ClassCatalog& RequireLabel() const;
  [[nodiscard]] LiveCandidateOrigin origin() const;
  [[nodiscard]] LiveTrainingCandidateFacts facts() const;
  [[nodiscard]] bool needs_projection() const noexcept;
  [[nodiscard]] std::size_t joint_slots() const;
  // Runs must address the supplied target canvas. An absent plane and a plane
  // with no surviving pixels have distinct training meaning.
  [[nodiscard]] std::optional<Object> Project(const data::SampleGeometry&, std::optional<std::span<const data::RLEPair>>) const;
 };
 [[nodiscard]] static std::optional<data::SampleGeometry::Shape> ProjectAuthored(const LiveAuthoredMask&, const data::SampleGeometry&, std::optional<std::span<const data::RLEPair>>);
 void VisitCandidates(std::function_ref<void(Candidate)>) const;

private:
 std::shared_ptr<const LiveDetectionCompletion> source_;
 std::shared_ptr<const LiveFrameDecisions> selection_;
};
}  // namespace mmltk::backend::media::live
