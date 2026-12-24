#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>
#include "live_capture_geometry.h"
#include "live_display_settings.h"
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/imaging/image_assist_settings.h"
#include "src/backend/ml/runtime/analysis_shape.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::media::live {
struct LiveClassKey final {
 // Identity of the named class/joint meaning, independent of frame or model generation.
 std::uint64_t catalog{};
 data::catalog::ClassName name{};
 [[nodiscard]] bool valid() const noexcept { return catalog != 0 && name.valid(); }
 bool operator==(const LiveClassKey&) const = default;
};
struct LiveRuleId final {
 std::uint32_t value{};
 bool operator==(const LiveRuleId&) const = default;
};
struct LiveLayerId final {
 std::uint32_t value{};
 bool operator==(const LiveLayerId&) const = default;
};
struct LiveClassOverride final {
 LiveClassKey key{};
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float threshold = kDefaultLiveConfidence;
 std::uint32_t maximum_detections = 0;  // Zero keeps all qualifying stitched detections.
 std::uint32_t mask_order = 0;          // Equal orders overlap; higher orders cut masks behind them.
 bool operator==(const LiveClassOverride&) const = default;
};
enum class LiveRuleKind : std::uint8_t { Allowed, Background };
struct LivePolicyRegion final {
 LiveRuleId id{};
 LiveRuleKind kind = LiveRuleKind::Allowed;
 bool enabled = true;
 // An allowed region requires a class. A background region may designate all classes.
 std::optional<LiveClassKey> target{};
 LiveSpatialBinding binding{};
 imaging::VisualRegion area{};  // Source coordinates
 bool allow_cutoff = false;     // Admit overlap; allowed regions clip the resulting box and mask.
 bool operator==(const LivePolicyRegion&) const = default;
};
struct LiveAssistLayer final {
 LiveLayerId id{};
 bool enabled = true;
 std::optional<LiveClassKey> target{};
 std::optional<LiveSpatialBinding> binding{};
 std::optional<imaging::VisualRegion> domain{};  // Source coordinates, absent for the full image
 imaging::AssistPolarity polarity = imaging::AssistPolarity::Amplify;
 bool inverted = false;
 bool outside_domain = false;  // Select the complement of the rectangle within the capture crop.
 bool allow_cutoff = false;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float strength = 1;
 imaging::ImageAssistRecipe recipe{};  // Seeds are local to the sampled crop.
 MMLTK_MAX_BYTES(128) std::string name {};
 bool detection_domain = false;
 bool create_mask = false;
 imaging::AssistMaskOperation mask_operation = imaging::AssistMaskOperation::None;
 bool touching_mask_only = false;  // Whole selected components must touch the prior mask, or prior suppression for Subtract.
 [[nodiscard]] static constexpr bool suppresses_color(imaging::AssistPolarity effect, bool color) noexcept { return color && effect == imaging::AssistPolarity::Suppress; }
 [[nodiscard]] bool suppresses_color() const noexcept { return suppresses_color(polarity, recipe.color.enabled); }
 [[nodiscard]] imaging::AssistMaskOperation mask_effect() const noexcept { return suppresses_color() ? imaging::AssistMaskOperation::Subtract : mask_operation; }
 bool operator==(const LiveAssistLayer&) const = default;
};
inline constexpr std::size_t kLiveRegionCapacity = 64, kLiveLayerCapacity = 16;
inline constexpr float kDefaultLiveGain = 2;
struct LiveCropRule final {
 bool background = false;
 bool save_false_positives = false;
 bool operator==(const LiveCropRule&) const = default;
};
struct LiveDetectionPolicy final {
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 8) float gain = kDefaultLiveGain;
 MMLTK_MAX_ITEMS(data::catalog::kClassCatalogCapacity) std::vector<LiveClassOverride> classes {};
 MMLTK_MAX_ITEMS(kLiveRegionCapacity) std::vector<LivePolicyRegion> regions {};
 MMLTK_MAX_ITEMS(kLiveLayerCapacity) std::vector<LiveAssistLayer> layers {};
 // Ordered like the capture crops. An empty list retains whole-sample collection.
 MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<LiveCropRule> crops {};
 bool operator==(const LiveDetectionPolicy&) const = default;
};
// Positions refer to the expected policy revision. Moves specify the final index.
enum class LiveListOperation : std::uint8_t { Insert, Replace, Remove, Move, Reset };
struct LiveOrderedEdit {
 LiveListOperation operation = LiveListOperation::Insert;
 std::uint16_t index{}, destination{};
 bool operator==(const LiveOrderedEdit&) const = default;
};
struct LiveClassEdit final : LiveOrderedEdit {
 std::optional<LiveClassOverride> value{};
 bool operator==(const LiveClassEdit&) const = default;
};
struct LiveRegionEdit final : LiveOrderedEdit {
 std::optional<LivePolicyRegion> value{};
 bool operator==(const LiveRegionEdit&) const = default;
};
struct LiveLayerEdit final : LiveOrderedEdit {
 std::optional<LiveAssistLayer> value{};
 bool operator==(const LiveLayerEdit&) const = default;
};
struct LiveSeedEdit final : LiveOrderedEdit {
 LiveLayerId layer{};
 std::optional<imaging::AssistSeed> value{};
 bool operator==(const LiveSeedEdit&) const = default;
};
struct LiveGainEdit final {
 float gain = kDefaultLiveGain;
 bool operator==(const LiveGainEdit&) const = default;
};
struct LivePolicyReset final {
 bool operator==(const LivePolicyReset&) const = default;
};
struct LiveCropRuleEdit final {
 MMLTK_MAXIMUM(std::uint16_t, ml::runtime::kMaximumAnalysisRegions - 1) std::uint16_t index {};
 LiveCropRule value{};
 bool operator==(const LiveCropRuleEdit&) const = default;
};
using LivePolicyMutation = std::variant<LiveClassEdit, LiveRegionEdit, LiveLayerEdit, LiveSeedEdit, LiveGainEdit, LivePolicyReset, LiveCropRuleEdit>;
enum class LiveEditDelivery : std::uint8_t { Preview, Commit, Cancel, Apply };
struct LivePolicyEdit final {
 std::uint64_t version{};
 LiveEditDelivery delivery = LiveEditDelivery::Commit;
 LivePolicyMutation mutation{};
};
MMLTK_REFLECT_FIELDS(LiveClassKey)
MMLTK_REFLECT_FIELDS(LiveRuleId)
MMLTK_REFLECT_FIELDS(LiveLayerId)
MMLTK_REFLECT_FIELDS(LiveClassOverride)
MMLTK_REFLECT_ENUM(LiveRuleKind)
MMLTK_REFLECT_FIELDS(LivePolicyRegion)
MMLTK_REFLECT_FIELDS(LiveAssistLayer)
MMLTK_REFLECT_FIELDS(LiveDetectionPolicy)
MMLTK_REFLECT_FIELDS(LiveCropRule)
MMLTK_REFLECT_FIELDS(LiveCropRuleEdit)
MMLTK_REFLECT_ENUM(LiveListOperation)
MMLTK_REFLECT_FIELDS(LiveOrderedEdit)
MMLTK_REFLECT_FIELDS(LiveClassEdit)
MMLTK_REFLECT_FIELDS(LiveRegionEdit)
MMLTK_REFLECT_FIELDS(LiveLayerEdit)
MMLTK_REFLECT_FIELDS(LiveSeedEdit)
MMLTK_REFLECT_FIELDS(LiveGainEdit)
MMLTK_REFLECT_FIELDS(LivePolicyReset)
MMLTK_REFLECT_ENUM(LiveEditDelivery)
MMLTK_REFLECT_FIELDS(LivePolicyEdit)
}  // namespace mmltk::backend::media::live
