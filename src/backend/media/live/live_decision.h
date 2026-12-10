#pragma once
#include "live_candidate_facts.h"
#include "live_display_settings.h"
#include "live_detection_policy.h"
#include "live_frame_id.h"
#include "src/backend/ml/runtime/analysis_catalog.h"
#include "src/backend/ml/runtime/analysis_storage.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/imaging/visual_geometry.h"
#include "src/backend/imaging/raster/image_assist.h"
#include "src/frameworks/reflection/reflected_declarations.h"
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
struct LivePolicyRead final {
 std::uint64_t settings_version{}, edit_revision{};
 float inherited_confidence = kDefaultLiveConfidence;
 LiveDetectionPolicy policy{};
 bool operator==(const LivePolicyRead&) const = default;
 [[nodiscard]] bool SameReceipt(const LivePolicyRead& other) const noexcept {
  return settings_version == other.settings_version && edit_revision == other.edit_revision && inherited_confidence == other.inherited_confidence;
 }
};
enum class LiveAssistView : std::uint8_t { Off, Combined, Layer, Selection, Edges, EdgesBlackWhite, Suppression };
struct LiveAssistPreview final {
 LiveAssistView view = LiveAssistView::Off;
 LiveLayerId layer{};
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float opacity = 0.5F;
 MMLTK_MAX_ITEMS(kLiveLayerCapacity) std::vector<LiveLayerId> hidden {};
 bool operator==(const LiveAssistPreview&) const = default;
};
struct LiveViewRequest final {
 std::uint64_t revision{};
 LiveAssistPreview preview{};
 bool operator==(const LiveViewRequest&) const = default;
};
MMLTK_REFLECT_ENUM(LiveAssistView)
MMLTK_REFLECT_FIELDS(LiveAssistPreview)
MMLTK_REFLECT_FIELDS(LiveViewRequest)
struct LiveRegionPolicy final {
 imaging::VisualRegion area;
 bool allow_cutoff = false;
};
struct LiveClassPolicy final {
 float threshold{};
 std::uint32_t maximum_detections{};
 std::uint32_t mask_order{};
 std::vector<LiveRegionPolicy> allowed, background;
 std::vector<imaging::VisualRegion> cutoff;
 std::uint16_t layers{};
};
class LiveCompiledPolicy final {
public:
 LiveCompiledPolicy(std::uint64_t, std::shared_ptr<const LivePolicyRead>, ml::runtime::AnalysisCatalog, LiveSpatialBinding);
 const std::uint64_t revision;
 [[nodiscard]] bool Matches(const std::shared_ptr<const LivePolicyRead>&, const ml::runtime::AnalysisCatalog&, const LiveSpatialBinding&) const;
 [[nodiscard]] const LiveDetectionPolicy& Policy() const noexcept { return meaning_->policy; }
 const ml::runtime::AnalysisCatalog catalog;
 const LiveSpatialBinding binding;
 [[nodiscard]] const LiveClassPolicy& Class(std::int32_t reference) const;
 [[nodiscard]] bool MasksStacked() const noexcept { return masks_stacked_; }
 [[nodiscard]] LiveDecision Decide(std::int32_t reference, const std::array<float, 4>& proposal, float raw, std::optional<float> evidence) const;
 [[nodiscard]] std::span<const imaging::VisualRegion> Cutoff(std::int32_t reference, const std::array<float, 4>& proposal) const;
 [[nodiscard]] imaging::raster::AssistInstance Instance(const LiveAnalysisRegion&, std::size_t) const;
 [[nodiscard]] std::span<const imaging::VisualRegion> Clip() const { return clip_; }
 [[nodiscard]] static LiveClassKey Key(const data::catalog::ClassCatalog&, std::size_t);
 void DetectionDomain(LiveLayerId, std::span<const LiveAnalysisRegion>, std::vector<imaging::raster::AssistInstance>&) const;

private:
 const std::shared_ptr<const LivePolicyRead> meaning_;
 LiveClassPolicy fallback_;
 std::vector<LiveClassPolicy> classes_;
 std::vector<imaging::VisualRegion> clip_;
 bool masks_stacked_{};
};
// One domain spans runs, source devices and retained selections. Live products
// pin their meaning; only entries with no outside owner may be replaced.
class LivePolicyCompiler final {
public:
 [[nodiscard]] std::shared_ptr<const LiveCompiledPolicy> Resolve(const std::shared_ptr<const LivePolicyRead>&, const ml::runtime::AnalysisCatalog&, const LiveSpatialBinding&);

private:
 std::mutex mutex_;
 std::uint64_t revision_{};
 std::array<std::shared_ptr<const LiveCompiledPolicy>, 64> entries_{};
 std::size_t recent_{};
 std::shared_ptr<const LivePolicyRead> recent_request_;
 ml::runtime::AnalysisCatalog recent_catalog_;
};
class LiveCandidateProduct;
struct LiveRefinedMasks;
struct LiveAuthoredMask final {
 LiveLayerId layer{};
 std::int32_t class_reference{};
 imaging::raster::AssistRefinement mask{};
 [[nodiscard]] imaging::raster::AssistInstance Instance() const {
  const auto b = mask.bounds;
  return {
   {float(b.x), float(b.y), float(b.x + b.width), float(b.y + b.height)}, mask.mask, mask.mask_bytes, imaging::raster::AssistMaskFormat::Binary8, {mask.area.width, mask.area.height}, mask.area
  };
 }
};
// Display-only grouping; original candidates remain the training authority.
struct LiveDetectionGroup final {
 std::uint32_t representative{};
 std::array<float, 4> box{};
 std::uint32_t member_begin{}, member_count{};
};
struct LiveFrameDecisions final {
 LiveFrameId frame{};
 std::uint64_t model{};
 std::shared_ptr<const LiveCompiledPolicy> policy;
 std::weak_ptr<const LiveCandidateProduct> source;
 std::vector<LiveDecision> candidates{};
 std::string assist_failure{};
 bool refinement_complete = true;
 LiveViewRequest view{};
 std::shared_ptr<const LivePolicyRead> request{};
 bool preview_applied{};
 LiveTrackingSettings tracking{};
 std::vector<LiveDetectionGroup> groups{};
 std::vector<std::uint32_t> group_members{};
 std::shared_ptr<const LiveRefinedMasks> refined{};
 std::vector<LiveAuthoredMask> authored{};
 [[nodiscard]] const imaging::raster::AssistRefinement* Refinement(std::size_t) const;
 std::vector<imaging::VisualRegion> background{};
 std::inplace_vector<std::uint16_t, ml::runtime::kMaximumAnalysisRegions> negative_crops{};
 [[nodiscard]] std::span<const imaging::VisualRegion> Clip() const noexcept { return background.empty() ? policy->Clip() : std::span<const imaging::VisualRegion>{background}; }
 [[nodiscard]] std::span<const std::uint32_t> Members(const LiveDetectionGroup& group) const noexcept { return std::span{group_members}.subspan(group.member_begin, group.member_count); }
};
}  // namespace mmltk::backend::media::live
