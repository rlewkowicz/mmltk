#pragma once
#include "live_detection_policy.h"
#include "live_frame_id.h"
#include "src/backend/ml/runtime/analysis_catalog.h"
#include <array>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <cstdint>
#include <span>

namespace mmltk::backend::media::live {
struct LivePolicyRead final {
 std::uint64_t settings_version{}, edit_revision{};
 float inherited_confidence = kDefaultLiveConfidence;
 LiveDetectionPolicy policy{};
 bool operator==(const LivePolicyRead&) const = default;
 [[nodiscard]] bool SameReceipt(const LivePolicyRead& other) const noexcept {
  return settings_version==other.settings_version && edit_revision==other.edit_revision && inherited_confidence==other.inherited_confidence;
 }
};
enum class LiveAssistView : std::uint8_t { Off, Combined, Layer, Selection };
struct LiveAssistPreview final {
 LiveAssistView view = LiveAssistView::Off;
 std::optional<LiveClassKey> target;
 LiveLayerId layer{};
 MMLTK_FINITE MMLTK_MINIMUM(float,0) MMLTK_MAXIMUM(float,1) float opacity = 0.5F;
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
struct LiveDecision final {
 std::uint32_t region{}, candidate{};
 std::int32_t class_reference{};
 float raw{}, evidence{}, adjusted{}, threshold{};
 bool allowed{}, background{}, overlap{}, display{}, training{}, collect{};
 bool evidence_available{};
 bool operator==(const LiveDecision&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveDecision)
struct LiveClassPolicy final {
 float threshold{};
 std::vector<imaging::VisualRegion> allowed, background;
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
 [[nodiscard]] LiveDecision Decide(std::int32_t reference, const std::array<float,4>& proposal, float raw, std::optional<float> evidence) const;
 [[nodiscard]] std::span<const imaging::VisualRegion> Clip() const { return clip_; }
 [[nodiscard]] static LiveClassKey Key(const data::catalog::ClassCatalog&, std::size_t);
private:
 const std::shared_ptr<const LivePolicyRead> meaning_;
 LiveClassPolicy fallback_;
 std::vector<LiveClassPolicy> classes_;
 std::vector<imaging::VisualRegion> clip_;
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
struct LiveFrameDecisions final {
 LiveFrameId frame{};
 std::uint64_t model{};
 std::shared_ptr<const LiveCompiledPolicy> policy;
 std::vector<LiveDecision> candidates;
 std::string assist_failure;
 LiveViewRequest view{};
 std::shared_ptr<const LivePolicyRead> request;
 bool preview_applied{};
};
}  // namespace mmltk::backend::media::live
