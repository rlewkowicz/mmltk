#include "live_training_sample.h"
#include "analysis/live_analysis_product.h"
#include "live_decision.h"
#include "decision/live_detection_completion.h"
#include "backend/data/catalog/keypoint_schema.h"
#include "backend/imaging/visual_geometry.h"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <ranges>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

namespace mmltk::backend::media::live {
LiveTrainingSample::LiveTrainingSample(std::shared_ptr<const LiveDetectionCompletion> source,
                                       std::shared_ptr<const LiveFrameDecisions> selection,
                                       std::optional<std::uint16_t> crop,
                                       LiveCropProfileLookup classes)
    : source_(std::move(source)), selection_(std::move(selection)), crop_(crop) {
  if (!source_ || !selection_ || !selection_->policy || !selection_->request)
    throw std::invalid_argument("Live training decisions are unavailable for this frame");
  if (!source_->complete() || !selection_->refinement_complete)
    throw std::invalid_argument("Live training requires complete inference and mask refinement");
  const auto& actual = source_->candidates();
  const auto& bound = selection_->source;
  if (!source_->HasFinalDecisions(*selection_) || bound.owner_before(actual) ||
      actual.owner_before(bound) || actual->frame() != source_->frame())
    throw std::invalid_argument("Live training decisions are unavailable for this frame");
  const auto& frame = source_->capture().sampled;
  region_ = {0, 0, frame.width, frame.height};
  if (crop_) {
    if (*crop_ >= actual->regions().size())
      throw std::invalid_argument("Live sample crop is unavailable");
    const auto& r = actual->regions()[*crop_].source_region;
    region_ = {r.x, r.y, r.width, r.height};
    if (!region_.fits_within({frame.width, frame.height}))
      throw std::invalid_argument("Live sample crop exceeds its frame");
    const auto& layout = source_->capture().crop_regions;
    if (!layout.empty() &&
        (*crop_ >= layout.size() ||
         layout[*crop_] != imaging::VisualRegion{frame.x + r.x, frame.y + r.y, r.width, r.height}))
      throw std::invalid_argument("Live sample crop does not match the captured layout");
  }
  if (classes) {
    if (!crop_ || source_->catalog().domain != data::catalog::ClassReferenceDomain::Foreground ||
        !source_->catalog().catalog)
      throw std::invalid_argument("A learning crop needs an identified foreground catalog");
    profile_ = classes({region_.width, region_.height});
    if (profile_.classes.empty() || profile_.key.empty() || profile_.key == "." ||
        profile_.key == ".." || profile_.key.contains('/') || profile_.key.contains('\0'))
      throw std::invalid_argument("No learning profile matches the selected Live crop");
  }
}

imaging::raster::AssistImage LiveTrainingSample::image() const {
  auto result = source_->image();
  result.crop = region_;
  return result;
}

std::string LiveTrainingSample::directory(const std::string& base) const {
  if (profile_.key.empty() || base.empty())
    return base;
  return (std::filesystem::path(base) / profile_.key).string();
}

std::shared_ptr<const data::catalog::ClassCatalog> LiveTrainingSample::catalog() const {
  const auto& input = source_->catalog().catalog;
  if (profile_.classes.empty())
    return input;
  data::catalog::OrderedClassCatalog result;
  if (input->has_keypoints())
    result.keypoints.emplace(profile_.classes.size());
  result.names.reserve(profile_.classes.size());
  for (const auto& name : profile_.classes) {
    if (result.keypoints)
      if (const auto i = input->resolve(name))
        (*result.keypoints)[result.names.size()] = input->keypoints(*i);
    result.names.push_back({std::string(name)});
  }
  return std::make_shared<const data::catalog::ClassCatalog>(result);
}

std::optional<std::int32_t> LiveTrainingSample::Category(std::int32_t reference) const {
  if (profile_.classes.empty())
    return reference;
  const auto names = source_->catalog().catalog->names();
  if (reference < 0 || std::size_t(reference) >= names.size())
    throw std::invalid_argument("Live training class cannot be resolved");
  const auto found = std::ranges::find(profile_.classes, names[reference]);
  if (found == profile_.classes.end())
    return {};
  return static_cast<std::int32_t>(found - profile_.classes.begin());
}

void LiveTrainingSample::VisitAuthored(std::function_ref<void(LiveAuthoredMask)> visit) const {
  for (auto object : selection_->authored) {
    const auto& b = object.mask.bounds;
    if (!object.HasSupport() || b.x >= region_.x + region_.width ||
        b.y >= region_.y + region_.height || b.x + b.width <= region_.x ||
        b.y + b.height <= region_.y)
      continue;
    const auto category = Category(object.class_reference);
    if (!category)
      continue;
    object.class_reference = *category;
    visit(object);
  }
}

std::optional<LiveTrainingSample::Object> LiveTrainingSample::ProjectAuthored(
    const LiveAuthoredMask& object, const data::SampleGeometry& geometry, Runs runs) const {
  if (!runs || runs->empty())
    return {};
  // Fit clipped support again. The mask may cross a nested crop's boundary.
  const auto box = crop_ ? std::array<float, 4>{} : object.Instance().box;
  auto shape = geometry.Project({box[0], box[1], box[2], box[3]}, runs, {}, 0);
  if (!shape)
    return {};
  return Object{{source_->frame(), source_->generation(), {}, object.layer.value},
                std::move(*shape),
                object.class_reference,
                runs};
}

void LiveTrainingSample::VisitCandidates(std::function_ref<void(Candidate)> visit) const {
  const auto regions = source_->candidates()->regions();
  const auto& decisions = selection_->candidates;
  std::size_t ordinal = 0;
  for (std::size_t r = 0; r < regions.size(); ++r) {
    const auto& region = regions[r];
    if (crop_ && *crop_ != r) {
      ordinal += region.count;
      continue;
    }
    for (std::size_t i = 0; i < region.count; ++i, ++ordinal) {
      if (ordinal >= decisions.size())
        throw std::invalid_argument("Training candidate is missing a decision");
      const auto& d = decisions[ordinal];
      if (d.region != r || d.candidate != i || d.class_reference != region.class_references[i] ||
          d.raw != region.confidences[i] || !std::isfinite(d.raw) || d.raw < 0 || d.raw > 1)
        throw std::invalid_argument("Training candidate identity or class cannot be resolved");
      const auto category = Category(d.class_reference);
      if (!category)
        continue;
      const bool local = !profile_.classes.empty();
      visit({*source_, region, local ? selection_->CropDecision(ordinal) : d,
             selection_->GeometryDecision(ordinal), region.Proposal(i),
             selection_->Refinement(ordinal), *category, local});
    }
  }
  if (ordinal != decisions.size())
    throw std::invalid_argument("Training decisions differ from the source candidates");
}

namespace {
/// Require four finite proposal coordinates with strictly positive width and height.
bool positive_proposal(const std::array<float, 4>& box) {
  return std::ranges::all_of(box, [](float v) { return std::isfinite(v); }) && box[2] > box[0] &&
         box[3] > box[1];
}
}  // namespace

const data::catalog::ClassCatalog& LiveTrainingSample::Candidate::RequireLabel() const {
  const auto& catalog = source.catalog();
  if (catalog.domain != data::catalog::ClassReferenceDomain::Foreground ||
      region.class_domain != catalog.domain || !catalog.catalog)
    throw std::invalid_argument("Training needs an identified foreground catalog");
  if (decision.class_reference < 0 ||
      std::size_t(decision.class_reference) >= catalog.catalog->size())
    throw std::invalid_argument("Training candidate identity or class cannot be resolved");
  if (!positive_proposal(proposal))
    throw std::invalid_argument("Training proposal geometry cannot be resolved");
  return *catalog.catalog;
}

LiveCandidateOrigin LiveTrainingSample::Candidate::origin() const {
  return {source.frame(), source.generation(), {decision.region, decision.candidate}};
}

LiveTrainingCandidateFacts LiveTrainingSample::Candidate::facts() const {
  const auto& r = region.source_region;
  LiveTrainingCandidateFacts result{decision,
                                    {local ? 0U : r.x, local ? 0U : r.y, r.width, r.height}};
  result.decision.class_reference = category;
  if (local)
    result.decision.display_box.reset();
  const auto& box = region.boxes_xyxy[decision.candidate];
  for (std::size_t i = 0; i < box.size(); ++i) {
    if (std::isfinite(proposal[i]))
      result.proposal_xyxy[i] = proposal[i];
    if (std::isfinite(box[i]))
      result.visible_xyxy[i] = box[i];
  }
  return result;
}

bool LiveTrainingSample::Candidate::needs_projection() const noexcept {
  if (!region.accepts(decision.candidate) || (refinement && !refinement->bounds.valid()))
    return false;
  const auto* owner = local ? &decision : geometry_owner;
  return owner && !owner->duplicate && source.catalog().catalog &&
         source.catalog().domain == data::catalog::ClassReferenceDomain::Foreground &&
         (owner->training || (positive_proposal(proposal) && !decision.background &&
                              decision.adjusted >= decision.threshold && region.masks_available));
}

imaging::raster::AssistInstance LiveTrainingSample::Candidate::Instance() const {
  if (!refinement)
    return region.Instance(decision.candidate);
  return LiveAuthoredMask{.mask = *refinement}.Instance();
}

std::size_t LiveTrainingSample::Candidate::joint_slots() const {
  return RequireLabel().keypoints(decision.class_reference).names.size();
}

std::optional<LiveTrainingSample::Object> LiveTrainingSample::Candidate::Project(
    const data::SampleGeometry& geometry, Runs runs) const {
  if (!needs_projection())
    return {};
  const auto& crop = source.capture().sampled;
  const auto& r = region.source_region;
  const auto extent = local ? imaging::VisualExtent{r.width, r.height}
                            : imaging::VisualExtent{crop.width, crop.height};
  if (geometry.source != extent || (local && geometry.target != extent) ||
      runs.has_value() != (Instance().mask != nullptr))
    throw std::invalid_argument("Training geometry or mask differs from the source candidate");
  const auto i = decision.candidate;
  const auto slots = joint_slots();
  std::vector<data::catalog::KeypointAnnotation> joints;
  if (region.keypoints_available) {
    const auto count = region.keypoint_counts[i];
    if (count < 0 || (count != 0 && std::size_t(count) != slots))
      throw std::invalid_argument("Training joints disagree with the class schema");
    joints.resize(static_cast<std::size_t>(count));
    const auto points =
        region.keypoints.subspan(std::size_t(i) * region.keypoint_capacity, joints.size());
    for (std::size_t j = 0; j < points.size(); ++j) {
      const auto& point = points[j];
      if (std::isfinite(point.x) && std::isfinite(point.y) && std::isfinite(point.confidence) &&
          point.confidence >= .5F)
        joints[j] = {point.x - static_cast<float>(local ? r.x : 0),
                     point.y - static_cast<float>(local ? r.y : 0),
                     data::catalog::KeypointVisibility::Visible};
    }
  }
  auto box = local && !refinement ? region.boxes_xyxy[i] : Instance().box;
  if (local && refinement) {
    for (auto n : {0, 2}) {
      box[n] -= static_cast<float>(r.x);
      box[n + 1] -= static_cast<float>(r.y);
    }
  }
  auto shape = geometry.Project({box[0], box[1], box[2], box[3]}, runs, joints, slots);
  if (!(local ? decision.training : geometry_owner->training) && (!runs || runs->empty()))
    return {};
  if (!shape)
    throw std::invalid_argument(
        "Positive training candidate has no representable intersecting geometry");
  return Object{origin(), std::move(*shape), category, runs};
}

LiveTrainingSample::Projection::Projection(const LiveTrainingSample& sample,
                                           std::function_ref<void(const Candidate&)> evidence,
                                           bool negative)
    : sample_(sample) {
  const auto append = [&](const auto& object) {
    objects_.emplace_back(object);
    instances_.push_back(object.Instance());
    if (instances_.back().mask)
      ++mask_count_;
  };
  sample_.VisitCandidates([&](const Candidate& candidate) {
    evidence(candidate);
    if (negative || !candidate.needs_projection())
      return;
    joint_slots_ += candidate.joint_slots();
    append(candidate);
  });
  if (!negative)
    sample_.VisitAuthored([&](const LiveAuthoredMask& object) {
      ++authored_count_;
      append(object);
    });
}

void LiveTrainingSample::Projection::VisitObjects(
    const data::SampleGeometry& geometry, const imaging::raster::TrainingSampleImage::Masks& masks,
    std::function_ref<void(const Object&)> visit) const {
  if (masks.size() != objects_.size())
    throw std::invalid_argument("Training mask result count differs from the projected instances");
  for (const auto& [source, mask] : std::views::zip(objects_, masks)) {
    const auto* candidate = std::get_if<Candidate>(&source);
    const auto object =
        candidate ? candidate->Project(geometry, mask)
                  : sample_.ProjectAuthored(std::get<LiveAuthoredMask>(source), geometry, mask);
    if (object)
      visit(*object);
  }
}
}  // namespace mmltk::backend::media::live
