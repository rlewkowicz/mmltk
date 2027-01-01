#pragma once
#include "backend/media/live/analysis/live_analysis_product.h"
#include "backend/media/live/live_candidate_facts.h"
#include "backend/media/live/live_decision.h"
#include "backend/media/live/live_sample_settings.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/mask_run.h"
#include "backend/data/sample_geometry.h"
#include "backend/imaging/raster/image_assist.h"
#include "backend/imaging/raster/training_sample_image.h"
#include "backend/imaging/visual_geometry.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace mmltk::backend::media::live {
class LiveDetectionCompletion;

/// Retain one complete inference and matching final selection for projection into a training
/// sample.
class LiveTrainingSample final {
public:
  /// Reject incomplete or mismatched decisions, invalid crop geometry and unavailable learning
  /// profiles.
  LiveTrainingSample(std::shared_ptr<const LiveDetectionCompletion>,
                     std::shared_ptr<const LiveFrameDecisions>,
                     std::optional<std::uint16_t> crop = {},
                     LiveCropProfileLookup classes = nullptr);

  /// Borrow the shared source handle retained through preparation.
  [[nodiscard]] const std::shared_ptr<const LiveDetectionCompletion>& source() const noexcept {
    return source_;
  }

  /// Borrow the final decision set bound to this exact candidate product.
  [[nodiscard]] const LiveFrameDecisions& selection() const noexcept { return *selection_; }

  /// Locate the chosen crop or whole frame in sampled-image pixels.
  [[nodiscard]] imaging::VisualRegion region() const noexcept { return region_; }

  /// Describe the retained input image with its crop restricted to the selected rectangle.
  [[nodiscard]] imaging::raster::AssistImage image() const;
  /// Append the resolved profile key to a nonempty base path when using local labels.
  [[nodiscard]] std::string directory(const std::string& base) const;
  /// Return source labels or rebuild the profile's ordered catalog with matching joint schemas.
  [[nodiscard]] std::shared_ptr<const data::catalog::ClassCatalog> catalog() const;

  /// Retain both source and selection together for asynchronous image and mask readers.
  [[nodiscard]] imaging::raster::AssistLease custody() const {
    return imaging::raster::AssistLease::Allocation(
        std::make_shared<std::pair<decltype(source_), decltype(selection_)>>(source_, selection_));
  }

  /// Borrow target-canvas runs, distinguishing an absent plane from an empty projected mask.
  using Runs = std::optional<std::span<const data::RLEPair>>;

  /// Describe a surviving annotation in the geometry and label order of the output image.
  struct Object final {
    /// Trace the label back to a captured candidate or mask author.
    LiveCandidateOrigin origin;
    /// Own the projected spatial and joint annotation for this object.
    data::SampleGeometry::Shape shape;
    /// Index the sample's destination class vocabulary.
    std::int32_t category;
    /// Borrow any surviving mask runs from the raster results during the visit.
    Runs runs;
  };
  class Projection;

  /// Borrow a proposal and device mask descriptors only while their training sample lives.
  struct Candidate final {
    /// Refer to the completion supplying frame identity, catalog and sampled geometry.
    const LiveDetectionCompletion& source;
    /// Refer to the region containing the proposal's original result planes.
    const LiveAnalysisRegion& region;
    /// Copy the applicable stitched or crop-local admission decision.
    LiveDecision decision;
    /// Borrow the decision whose score owns this geometry or use null when another proposal
    /// provides it.
    const LiveDecision* geometry_owner;
    /// Borrow four proposal coordinates, falling back to the visible box when the provider omits
    /// proposals.
    const std::array<float, 4>& proposal;
    /// Borrow the optional edited mask for this candidate while the selection remains alive.
    const imaging::raster::AssistRefinement* refinement{};
    /// Use the output class index after any crop profile remapping.
    std::int32_t category{};
    /// Apply profile-local eligibility and coordinates for a selected learning crop.
    bool local{};
    /// Prefer an edited binary mask when present and otherwise borrow the original instance.
    [[nodiscard]] imaging::raster::AssistInstance Instance() const;
    /// Return the source foreground catalog or throw for incompatible domains, unresolved class or
    /// invalid proposal.
    [[nodiscard]] const data::catalog::ClassCatalog& RequireLabel() const;
    /// Identify the exact frame, model and region-local proposal behind the label.
    [[nodiscard]] LiveCandidateOrigin origin() const;
    /// Copy provenance with the destination category, preserving null coordinates and localizing
    /// profiled regions.
    [[nodiscard]] LiveTrainingCandidateFacts facts() const;
    /// Check class admission, surviving support, duplicate ownership and positive or mask-based
    /// annotation eligibility.
    [[nodiscard]] bool needs_projection() const noexcept;
    /// Count required joint entries from the validated source class schema.
    [[nodiscard]] std::size_t joint_slots() const;
    /// Borrow target-canvas runs and mark finite joints visible at confidence 0.5 or higher,
    /// throwing on incompatible geometry, mask presence, joint counts or unrepresentable positive
    /// labels.
    [[nodiscard]] std::optional<Object> Project(const data::SampleGeometry&, Runs) const;
  };

  /// Visit profile-matching proposals including rejected decisions, throwing on identity,
  /// confidence or count mismatch.
  void VisitCandidates(std::function_ref<void(Candidate)>) const;

private:
  /// Visit supported authored masks intersecting the selected rectangle and remap their categories.
  void VisitAuthored(std::function_ref<void(LiveAuthoredMask)>) const;
  /// Require surviving runs and refit support for nested crops, skipping unrepresentable authored
  /// objects.
  [[nodiscard]] std::optional<Object> ProjectAuthored(const LiveAuthoredMask&,
                                                      const data::SampleGeometry&, Runs) const;
  /// Keep the immutable completion and its source pixels alive across visits.
  std::shared_ptr<const LiveDetectionCompletion> source_;
  /// Retain the exact policy and mask refinements used to produce annotations.
  std::shared_ptr<const LiveFrameDecisions> selection_;
  /// Restrict candidate visitation to one region index when requested.
  std::optional<std::uint16_t> crop_;
  /// Preserve the validated source-local pixel rectangle for preparation.
  imaging::VisualRegion region_{};
  /// Borrow the immutable profile key and ordered names for this sample's lifetime.
  LiveCropProfile profile_{};
  /// Resolve a source reference in the local vocabulary, skipping excluded names and rejecting
  /// invalid profiled references.
  [[nodiscard]] std::optional<std::int32_t> Category(std::int32_t reference) const;
};

/// Keep the sample behind every projected descriptor and report candidate evidence even for
/// whole-crop negatives.
class LiveTrainingSample::Projection final {
public:
  /// Visit candidate evidence before filtering and suppress all object projection for a negative
  /// sample.
  Projection(const LiveTrainingSample&, std::function_ref<void(const Candidate&)> evidence,
             bool negative = false);

  /// Borrow the ordered raster inputs while this projection retains their backing sample.
  [[nodiscard]] std::span<const imaging::raster::AssistInstance> instances() const noexcept {
    return instances_;
  }

  /// Count raster inputs carrying an actual mask for run budgeting.
  [[nodiscard]] std::size_t mask_count() const noexcept { return mask_count_; }

  /// Sum the class schema joint capacities of projected candidates.
  [[nodiscard]] std::size_t joint_slots() const noexcept { return joint_slots_; }

  /// Count layer-created objects admitted to this projection.
  [[nodiscard]] std::size_t authored_count() const noexcept { return authored_count_; }

  /// Require one mask result per prepared object and borrow its runs only during the visitor call.
  void VisitObjects(const data::SampleGeometry&, const imaging::raster::TrainingSampleImage::Masks&,
                    std::function_ref<void(const Object&)>) const;

private:
  /// Retain source and selection ownership behind all queued projection inputs.
  LiveTrainingSample sample_;
  /// Keep candidate and authored geometry in the order expected from rasterization.
  std::vector<std::variant<Candidate, LiveAuthoredMask>> objects_;
  /// Store parallel device instance descriptors for the selected objects.
  std::vector<imaging::raster::AssistInstance> instances_;
  /// Track how many prepared descriptors reference mask planes.
  std::size_t mask_count_{};
  /// Accumulate joint storage demand independently of the surviving annotation count.
  std::size_t joint_slots_{};
  /// Track how many projected descriptors originated from authored layers.
  std::size_t authored_count_{};
};
}  // namespace mmltk::backend::media::live
