#include "live_training_sample.h"
#include "live_detection_completion.h"
#include "src/backend/data/catalog/keypoint_schema.h"
#include "src/backend/imaging/visual_geometry.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>
#include <vector>

namespace mmltk::backend::media::live {
LiveTrainingSample::LiveTrainingSample(std::shared_ptr<const LiveDetectionCompletion> source, std::shared_ptr<const LiveFrameDecisions> selection)
 : source_(std::move(source)), selection_(std::move(selection)) {
 if (!source_ || !selection_ || !selection_->policy || !selection_->request)
  throw std::invalid_argument("Live training decisions are unavailable for this frame");
 const auto& actual = source_->candidates();
 const auto bound = selection_->source.lock();
 if (!actual || !actual->ready() || bound != actual || bound.owner_before(actual) || actual.owner_before(bound) ||
     actual->frame() != source_->frame() || selection_->frame != source_->frame() || selection_->model != source_->generation())
  throw std::invalid_argument("Live training decisions are unavailable for this frame");
}

void LiveTrainingSample::VisitCandidates(std::function_ref<void(Candidate)> visit) const {
 const auto& catalog = source_->catalog();
 if (catalog.domain != data::catalog::ClassReferenceDomain::Foreground || !catalog.catalog)
  throw std::invalid_argument("Training needs an identified foreground catalog");
 const auto regions = source_->candidates()->regions();
 const auto& decisions = selection_->candidates;
 std::size_t ordinal = 0;
 for (std::size_t r = 0; r < regions.size(); ++r) {
  const auto& region = regions[r];
  for (std::size_t i = 0; i < region.count; ++i, ++ordinal) {
   if (ordinal >= decisions.size()) throw std::invalid_argument("Training candidate is missing a decision");
   const auto& d = decisions[ordinal];
   if (d.region != r || d.candidate != i || d.class_reference != region.class_references[i] ||
       d.class_reference < 0 || std::size_t(d.class_reference) >= catalog.catalog->size() ||
       d.raw != region.confidences[i] || !std::isfinite(d.raw) || d.raw < 0 || d.raw > 1)
    throw std::invalid_argument("Training candidate identity or class cannot be resolved");
   const auto& proposal = (region.proposals_xyxy.empty() ? region.boxes_xyxy : region.proposals_xyxy)[i];
   if (!std::ranges::all_of(proposal, [](float v){ return std::isfinite(v); }) || proposal[2] <= proposal[0] || proposal[3] <= proposal[1])
    throw std::invalid_argument("Training proposal geometry cannot be resolved");
   visit({*source_,region,d,proposal,*catalog.catalog});
  }
 }
 if (ordinal != decisions.size()) throw std::invalid_argument("Training decisions differ from the source candidates");
}

LiveCandidateOrigin LiveTrainingSample::Candidate::origin() const {
 return {source.frame(), source.generation(), {decision.region, decision.candidate}};
}
LiveTrainingCandidateFacts LiveTrainingSample::Candidate::facts() const {
 const auto& r = region.source_region;
 LiveTrainingCandidateFacts result{decision, {r.x,r.y,r.width,r.height}, proposal};
 const auto& box = region.boxes_xyxy[decision.candidate];
 for (std::size_t i = 0; i < box.size(); ++i) {
  if (std::isfinite(box[i])) result.visible_xyxy[i] = box[i];
 }
 return result;
}
bool LiveTrainingSample::Candidate::needs_projection() const noexcept {
 return decision.training || (!decision.background && decision.adjusted >= decision.threshold && region.masks_available);
}
std::size_t LiveTrainingSample::Candidate::joint_slots() const {
 return catalog.keypoints(decision.class_reference).names.size();
}
std::optional<LiveTrainingSample::Object> LiveTrainingSample::Candidate::Project(
 const data::SampleGeometry& geometry, std::optional<std::span<const data::RLEPair>> runs) const {
 if (!needs_projection()) return {};
 const auto& crop = source.capture().sampled;
 if (geometry.source != imaging::VisualExtent{crop.width,crop.height} || runs.has_value() != region.masks_available)
  throw std::invalid_argument("Training geometry or mask differs from the source candidate");
 const auto i = decision.candidate;
 const auto slots = joint_slots();
 std::vector<data::catalog::KeypointAnnotation> joints;
 if (region.keypoints_available) {
  const auto count = region.keypoint_counts[i];
  if (count < 0 || (count != 0 && std::size_t(count) != slots)) throw std::invalid_argument("Training joints disagree with the class schema");
  joints.resize(static_cast<std::size_t>(count));
  const auto points = region.keypoints.subspan(std::size_t(i)*region.keypoint_capacity,joints.size());
  for (std::size_t j = 0; j < points.size(); ++j) {
   const auto& point = points[j];
   if (std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.confidence) && point.confidence >= .5F)
    joints[j] = {point.x+static_cast<float>(region.source_region.x),point.y+static_cast<float>(region.source_region.y),data::catalog::KeypointVisibility::Visible};
  }
 }
 const auto box = region.Instance(i).box;
 auto shape = geometry.Project({box[0],box[1],box[2],box[3]},runs,joints,slots);
 if (!decision.training && (!runs || runs->empty())) return {};
 if (!shape) throw std::invalid_argument("Positive training candidate has no representable intersecting geometry");
 return Object{origin(),std::move(*shape)};
}
}  // namespace mmltk::backend::media::live
