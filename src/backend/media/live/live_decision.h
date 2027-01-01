#pragma once
#include "live_candidate_facts.h"
#include "live_display_settings.h"
#include "live_detection_policy.h"
#include "live_frame_id.h"
#include "backend/ml/runtime/analysis_catalog.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/imaging/visual_geometry.h"
#include "backend/imaging/raster/image_assist.h"
#include "frameworks/reflection/reflected_declarations.h"
#include <cstddef>
#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <cstdint>
#include <span>
#include <inplace_vector>

namespace mmltk::backend::media::live {
struct LiveAnalysisRegion;

/// Snapshot effective detection policy together with the settings and draft revisions it
/// represents.
struct LivePolicyRead final {
  /// Identify the installed settings version underlying this read.
  std::uint64_t settings_version{};
  /// Distinguish transient policy edits against the same settings version.
  std::uint64_t edit_revision{};
  /// Supply the confidence cutoff used by classes without an override.
  float inherited_confidence = kDefaultLiveConfidence;
  /// Retain the actual effective rules for compilation or replay.
  LiveDetectionPolicy policy{};
  /// Compare the full policy, revision pair and inherited confidence.
  bool operator==(const LivePolicyRead&) const = default;

  /// Check the installed and edit versions without inspecting confidence or rules.
  [[nodiscard]] bool SameVersions(std::uint64_t settings, std::uint64_t edit) const noexcept {
    return settings_version == settings && edit_revision == edit;
  }

  /// Require matching version numbers and exactly equal inherited confidence.
  [[nodiscard]] bool SameReceipt(std::uint64_t settings, std::uint64_t edit,
                                 float confidence) const noexcept {
    return SameVersions(settings, edit) && inherited_confidence == confidence;
  }

  /// Compare two receipt identities without traversing their policy contents.
  [[nodiscard]] bool SameReceipt(const LivePolicyRead& other) const noexcept {
    return SameReceipt(other.settings_version, other.edit_revision, other.inherited_confidence);
  }
};
/// Select an optional diagnostic visualization independently of detection admission.
enum class LiveAssistView : std::uint8_t {
  /// Draw the ordinary output without an assist preview plane.
  Off,
  /// Combine eligible layer effects including targeted classes with no current detections.
  Combined,
  /// Inspect the heatmap for one selected layer.
  Layer,
  /// Show the selected layer's monochrome selection.
  Selection,
  /// Inspect the selected layer's edges over the underlying image.
  Edges,
  /// Render the selected layer's edges in black and white.
  EdgesBlackWhite,
  /// Inspect suppression contributed by the selected layer.
  Suppression
};

/// Request a transient assist overlay for the active or retained frame.
struct LiveAssistPreview final {
  /// Choose the diagnostic rendering mode, disabled by default.
  LiveAssistView view = LiveAssistView::Off;
  /// Identify the selected layer for modes other than combined or off.
  LiveLayerId layer{};
  /// Blend the preview using a finite fraction from zero to one.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float opacity = 0.5F;
  /// Hide specified layers in the preview while preserving their policy effects.
  MMLTK_MAX_ITEMS(kLiveLayerCapacity) std::vector<LiveLayerId> hidden {};
  /// Match visualization settings including opacity and the hidden layer list.
  bool operator==(const LiveAssistPreview&) const = default;
};

/// Pair a preview configuration with its revision for asynchronous evaluation.
struct LiveViewRequest final {
  /// Identify which requested visualization an evaluated frame reflects.
  std::uint64_t revision{};
  /// Carry diagnostic layer visibility and rendering choices independently of detection policy.
  LiveAssistPreview preview{};
  /// Match the request revision and complete preview contents.
  bool operator==(const LiveViewRequest&) const = default;
};
MMLTK_REFLECT_ENUM(LiveAssistView)
MMLTK_REFLECT_FIELDS(LiveAssistPreview)
MMLTK_REFLECT_FIELDS(LiveViewRequest)

/// Represent one applicable spatial rule after resolving class and capture bindings.
struct LiveRegionPolicy final {
  /// Locate the qualifying rectangle in source pixel coordinates.
  imaging::VisualRegion area;
  /// Accept overlap in place of full containment when qualifying proposals.
  bool allow_cutoff = false;
};

/// Precompute admission, clipping and assist settings for a resolved class or the fallback.
struct LiveClassPolicy final {
  /// Require this confidence for eligible labels and displayed detections.
  float threshold{};
  /// Limit visible stitched representatives per class, with zero leaving them uncapped.
  std::uint32_t maximum_detections{};
  /// Give higher-priority masks precedence when removing occluded support.
  std::uint32_t mask_order{};
  /// Test proposals against these applicable source-space inclusion regions.
  std::vector<LiveRegionPolicy> allowed;
  /// Classify qualifying proposals as background within these source-space rules.
  std::vector<LiveRegionPolicy> background;
  /// Keep the union of overlap-admitting allowed rectangles in local sample pixels.
  std::vector<imaging::VisualRegion> cutoff;
  /// Select applicable assist layers by bit position in the compiled policy.
  std::uint16_t layers{};
};

/// Freeze resolved class and spatial rules against a specific catalog and source mapping.
class LiveCompiledPolicy final {
public:
  /// Compile class overrides, applicable regions and layer masks from a nonnull policy read.
  LiveCompiledPolicy(std::uint64_t, std::shared_ptr<const LivePolicyRead>,
                     ml::runtime::AnalysisCatalog, LiveSpatialBinding);
  /// Distinguish this compiled meaning within its compiler's revision domain.
  const std::uint64_t revision;
  /// Compare effective rules, confidence, ordered catalog, artifact identity and geometry for safe
  /// reuse.
  [[nodiscard]] bool Matches(const std::shared_ptr<const LivePolicyRead>&,
                             const ml::runtime::AnalysisCatalog&, const LiveSpatialBinding&) const;

  /// Borrow the effective rules retained by this compilation.
  [[nodiscard]] const LiveDetectionPolicy& Policy() const noexcept { return meaning_->policy; }

  /// Retain the class reference domain and artifact used to resolve policy targets.
  const ml::runtime::AnalysisCatalog catalog;
  /// Fix the capture mapping against which spatial rules were admitted.
  const LiveSpatialBinding binding;
  /// Borrow the resolved class row or the fallback for an unrecognized reference.
  [[nodiscard]] const LiveClassPolicy& Class(std::int32_t reference) const;

  /// Indicate that a resolved class requests nonzero mask priority.
  [[nodiscard]] bool MasksStacked() const noexcept { return masks_stacked_; }

  /// Evaluate a source-space proposal and raw confidence, retaining invalid inputs without
  /// admitting them or changing scores from assist evidence.
  [[nodiscard]] LiveDecision Decide(std::int32_t reference, const std::array<float, 4>& proposal,
                                    float raw, std::optional<float> evidence) const;
  /// Borrow the local clipping union when overlap qualifies and no containment-only region already
  /// admits the proposal.
  [[nodiscard]] std::span<const imaging::VisualRegion> Cutoff(
      std::int32_t reference, const std::array<float, 4>& proposal) const;
  /// Build the indexed region instance with a box bounding its admitted parts and retain disjoint
  /// clip regions.
  [[nodiscard]] imaging::raster::AssistInstance Instance(const LiveAnalysisRegion&,
                                                         std::size_t) const;

  /// Borrow applicable background intersections expressed in local sample pixels.
  [[nodiscard]] std::span<const imaging::VisualRegion> Clip() const { return clip_; }

  /// Derive a stable nonzero key from the name and complete joint schema at a valid catalog index.
  [[nodiscard]] static LiveClassKey Key(const data::catalog::ClassCatalog&, std::size_t);
  /// Resolve a matching name and schema in a foreground catalog or return no reference.
  [[nodiscard]] std::optional<std::int32_t> ResolveTarget(const LiveClassKey&) const;
  /// Replace the output with qualifying layer boxes or clear it for an invalid or unrestricted
  /// layer.
  void DetectionDomain(std::size_t layer_position, std::span<const LiveAnalysisRegion>,
                       std::vector<imaging::raster::AssistInstance>&) const;

private:
  /// Keep the policy read alive for all borrowed rules and semantic comparisons.
  const std::shared_ptr<const LivePolicyRead> meaning_;
  /// Preserve inherited confidence and untargeted rules for unresolved classes.
  LiveClassPolicy fallback_;
  /// Index compiled rows by foreground reference when the catalog is available.
  std::vector<LiveClassPolicy> classes_;
  /// Own local background intersections used to clip annotation geometry.
  std::vector<imaging::VisualRegion> clip_;
  /// Remember whether any matching class override enables mask stacking.
  bool masks_stacked_{};
};

/// Share compiled meanings across runs and retained products, replacing only entries without
/// outside owners.
class LivePolicyCompiler final {
public:
  /// Reuse matching rules or allocate a new revision, rejecting absent requests and a cache full of
  /// pinned entries.
  [[nodiscard]] std::shared_ptr<const LiveCompiledPolicy> Resolve(
      const std::shared_ptr<const LivePolicyRead>&, const ml::runtime::AnalysisCatalog&,
      const LiveSpatialBinding&);

private:
  /// Serialize cache lookup, replacement and revision allocation.
  std::mutex mutex_;
  /// Advance the identity counter only after a new compilation succeeds.
  std::uint64_t revision_{};
  /// Retain up to 64 compiled policies, including any pinned by outstanding products.
  std::array<std::shared_ptr<const LiveCompiledPolicy>, 64> entries_{};
  /// Probe the most recently resolved slot before searching the rest of the cache.
  std::size_t recent_{};
  /// Remember the latest request pointer for the identity-based fast path.
  std::shared_ptr<const LivePolicyRead> recent_request_;
  /// Pair that request with the most recently resolved catalog.
  ml::runtime::AnalysisCatalog recent_catalog_;
};
class LiveCandidateProduct;
struct LiveRefinedMasks;

/// Represent a layer-created mask independently of model proposal indices.
struct LiveAuthoredMask final {
  /// Identify the layer whose recipe supplied this mask.
  LiveLayerId layer{};
  /// Resolve the authored label in the compiled foreground catalog.
  std::int32_t class_reference{};
  /// Borrow binary pixels and support bounds from retained refinement storage.
  imaging::raster::AssistRefinement mask{};

  /// Require both a mask pointer and valid nonempty support bounds.
  [[nodiscard]] bool HasSupport() const noexcept { return mask.mask && mask.bounds.valid(); }

  /// Expose a borrowed binary mask with its support box and original placement in sample pixels.
  [[nodiscard]] imaging::raster::AssistInstance Instance() const {
    const auto b = mask.bounds;
    return {{float(b.x), float(b.y), float(b.x + b.width), float(b.y + b.height)},
            mask.mask,
            mask.mask_bytes,
            imaging::raster::AssistMaskFormat::Binary8,
            {mask.area.width, mask.area.height},
            mask.area};
  }
};

/// Group stitched proposals for display while preserving individual candidates as training
/// evidence.
struct LiveDetectionGroup final {
  /// Select the candidate ordinal providing this group's displayed decision.
  std::uint32_t representative{};
  /// Bound the grouped detection in local sample pixel corners before temporal smoothing.
  std::array<float, 4> box{};
  /// Offset into the frame's flat list of candidate ordinals.
  std::uint32_t member_begin{};
  /// Count contiguous members beginning at the group's offset.
  std::uint32_t member_count{};
  /// Carry the internal tracking association independently of user-visible ID labels.
  std::uint64_t association{};
};

/// Retain evaluated policy, presentation grouping and training decisions for one analyzed frame.
struct LiveFrameDecisions final {
  /// Tie every local proposal index to the same captured frame identity.
  LiveFrameId frame{};
  /// Identify the inference generation that supplied these candidates.
  std::uint64_t model{};
  /// Pin the compiled class and geometry meaning through display and review.
  std::shared_ptr<const LiveCompiledPolicy> policy;
  /// Refer back to the candidate product without extending its physical lifetime.
  std::weak_ptr<const LiveCandidateProduct> source;
  /// Keep decisions in region and proposal order even for excluded classes.
  std::vector<LiveDecision> candidates{};
  /// Explain a failed edit or preview without discarding the original model facts.
  std::string assist_failure{};
  /// Require successful uncancelled edits before publishing refined results while allowing
  /// preview-only refusal.
  bool refinement_complete = true;
  /// Remember the requested overlay even when preview rendering failed.
  LiveViewRequest view{};
  /// Retain the exact policy receipt independently of reused compiled rules.
  std::shared_ptr<const LivePolicyRead> request{};
  /// Report whether the evaluation actually produced a preview plane.
  bool preview_applied{};
  /// Preserve the tracking configuration associated with these displayed results.
  LiveTrackingSettings tracking{};
  /// Describe stitched display representatives and their membership ranges.
  std::vector<LiveDetectionGroup> groups{};
  /// Store concatenated candidate ordinals addressed by group ranges.
  std::vector<std::uint32_t> group_members{};
  /// Map geometry contributors to their scoring decisions only when proposals from different models
  /// share segmentation.
  std::vector<std::uint32_t> geometry_owner{};

  /// Restore crop-local eligibility for a proposal hidden by another crop's representative.
  struct CropWinner {
    /// Mark the highest-scoring duplicate for local use in each crop other than the
    /// representative's crop.
    bool selected{};
    /// Remember positive annotation eligibility before cross-crop duplicate suppression.
    bool training{};
    /// Remember collection eligibility before cross-crop duplicate suppression.
    bool collect{};
  };

  /// Retain local exceptions by candidate ordinal, leaving ordinary stitched decisions unchanged by
  /// default.
  std::vector<CropWinner> crop_winners{};

  /// Copy the indexed decision with local eligibility restored when selected, throwing on an
  /// invalid ordinal.
  [[nodiscard]] LiveDecision CropDecision(std::size_t ordinal) const {
    auto decision = candidates.at(ordinal);
    if (!crop_winners.empty()) {
      const auto winner = crop_winners.at(ordinal);
      if (winner.selected) {
        decision.duplicate = false;
        decision.training = winner.training;
        decision.collect = winner.collect;
      }
    }
    return decision;
  }

  /// Borrow the decision owning this geometry, returning null for a score represented by another
  /// mask and throwing on invalid indices.
  [[nodiscard]] const LiveDecision* GeometryDecision(std::size_t ordinal) const {
    const auto owner = geometry_owner.empty() ? ordinal : geometry_owner.at(ordinal);
    return owner == UINT32_MAX ? nullptr : &candidates.at(owner);
  }

  /// Keep device refinement storage alive for candidate and authored mask views.
  std::shared_ptr<const LiveRefinedMasks> refined{};
  /// Retain masks created by layers without an admitted model base.
  std::vector<LiveAuthoredMask> authored{};
  /// Report whether any member has a refinement constrained by hard clipping.
  [[nodiscard]] bool Clipped(const LiveDetectionGroup&) const;
  /// Borrow an indexed refinement or return null for missing masks or invalid ordinals.
  [[nodiscard]] const imaging::raster::AssistRefinement* Refinement(std::size_t) const;
  /// Extend policy background clips with local rectangles of background crops.
  std::vector<imaging::VisualRegion> background{};
  /// Identify zero-based background crop indices with qualifying false positives for separate
  /// collection.
  std::inplace_vector<std::uint16_t, ml::runtime::kMaximumAnalysisRegions> negative_crops{};

  /// Borrow frame-specific clipping regions or fall back to the compiled policy's clip list.
  [[nodiscard]] std::span<const imaging::VisualRegion> Clip() const noexcept {
    return background.empty() ? policy->Clip() : std::span<const imaging::VisualRegion>{background};
  }

  /// Borrow the candidate ordinals for a valid group belonging to this frame.
  [[nodiscard]] std::span<const std::uint32_t> Members(
      const LiveDetectionGroup& group) const noexcept {
    return std::span{group_members}.subspan(group.member_begin, group.member_count);
  }
};
}  // namespace mmltk::backend::media::live
