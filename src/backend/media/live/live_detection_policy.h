#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>
#include "live_capture_geometry.h"
#include "live_display_settings.h"
#include "backend/data/catalog/class_catalog.h"
#include "backend/imaging/image_assist_settings.h"
#include "backend/ml/runtime/analysis_shape.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::media::live {
/// Identify a named class and joint schema independently of model generation or neighboring slots.
struct LiveClassKey final {
  /// Preserve the nonzero fingerprint of the class name and reflected joint definitions.
  std::uint64_t catalog{};
  /// Keep the exact catalog name for lookup before checking schema identity.
  data::catalog::ClassName name{};

  /// Require a nonzero fingerprint and a valid class name.
  [[nodiscard]] bool valid() const noexcept { return catalog != 0 && name.valid(); }

  /// Match both the stored name and its semantic fingerprint.
  bool operator==(const LiveClassKey&) const = default;
};

/// Identify a region rule across edits and changes in list order.
struct LiveRuleId final {
  /// Use a nonzero value unique among regions in the policy.
  std::uint32_t value{};
  /// Match spatial rule identities independently of their current rectangles.
  bool operator==(const LiveRuleId&) const = default;
};

/// Identify an assist layer independently of its current position in the stack.
struct LiveLayerId final {
  /// Use a nonzero value unique among layers in the policy.
  std::uint32_t value{};
  /// Match layer identities independently of their recipes and positions.
  bool operator==(const LiveLayerId&) const = default;
};

/// Override admission and display behavior for one catalog meaning.
struct LiveClassOverride final {
  /// Select a valid class key unique within the override list.
  LiveClassKey key{};
  /// Replace inherited confidence with a finite cutoff from zero to one.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0)
      MMLTK_MAXIMUM(float, 1) float threshold = kDefaultLiveConfidence;
  /// Cap qualifying stitched detections shown for the class, keeping all when zero.
  std::uint32_t maximum_detections = 0;
  /// Allow equal-priority masks to overlap and let higher orders cut masks behind them.
  std::uint32_t mask_order = 0;
  /// Compare the class identity, admission threshold, display cap and mask priority.
  bool operator==(const LiveClassOverride&) const = default;
};
/// Choose how a qualifying source rectangle affects candidate admission.
enum class LiveRuleKind : std::uint8_t {
  /// Restrict display of a targeted class to proposals qualifying in an allowed region.
  Allowed,
  /// Treat qualifying detections as background for display and training decisions.
  Background
};

/// Attach an editable admission rule to a source-space rectangle and capture mapping.
struct LivePolicyRegion final {
  /// Preserve a unique rule identity across replacement or movement.
  LiveRuleId id{};
  /// Choose class inclusion or background treatment for the rectangle.
  LiveRuleKind kind = LiveRuleKind::Allowed;
  /// Skip this rule during compilation when disabled.
  bool enabled = true;
  /// Require a class for allowed regions and permit untargeted background rules for all classes.
  std::optional<LiveClassKey> target{};
  /// Activate the region only for its matching bound capture mapping.
  LiveSpatialBinding binding{};
  /// Keep the rectangle wholly inside the sampled area in original source pixels.
  imaging::VisualRegion area{};
  /// Admit partial overlaps and clip resulting boxes and masks for allowed regions.
  bool allow_cutoff = false;
  /// Match spatial placement, binding and complete rule behavior including identity.
  bool operator==(const LivePolicyRegion&) const = default;
};

/// Configure one ordered image selection, preview or mask operation.
struct LiveAssistLayer final {
  /// Preserve a unique layer identity across recipe edits and reordering.
  LiveLayerId id{};
  /// Exclude the layer from evaluation when disabled without losing its configuration.
  bool enabled = true;
  /// Limit the effect to a class key and require a target for mask creation.
  std::optional<LiveClassKey> target{};
  /// Pin spatial recipes to a capture mapping, required for rectangle domains and seeds.
  std::optional<LiveSpatialBinding> binding{};
  /// Constrain selection to a source-space rectangle within the sample or omit it for the full
  /// image.
  std::optional<imaging::VisualRegion> domain{};
  /// Choose amplification or suppression for the selected image evidence.
  imaging::AssistPolarity polarity = imaging::AssistPolarity::Amplify;
  /// Invert the layer's selection before applying its effect.
  bool inverted = false;
  /// Use the rectangle's complement within the sampled crop, requiring a domain.
  bool outside_domain = false;
  /// Allow partial objects to participate at a domain boundary with applicable clipping.
  bool allow_cutoff = false;
  /// Scale the layer's effect by a finite value between zero and one.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float strength = 1;
  /// Define image criteria and mask processing with seed coordinates local to the sampled crop.
  imaging::ImageAssistRecipe recipe{};
  /// Store up to 128 bytes of editable display text for the layer.
  MMLTK_MAX_BYTES(128) std::string name {};
  /// Restrict processing using qualifying detections independently of preview visibility.
  bool detection_domain = false;
  /// Allow a new class mask in an interior rectangle without a model base, excluding detection
  /// domains.
  bool create_mask = false;
  /// Choose how selected pixels modify masks unless color suppression forces subtraction.
  imaging::AssistMaskOperation mask_operation = imaging::AssistMaskOperation::None;
  /// Require whole selected components to touch the prior mask or prior suppression for
  /// subtraction.
  bool touching_mask_only =
      false;  // Whole selected components must touch the prior mask, or prior suppression for Subtract.

  /// Translate a validated domain into current sample pixels or return no rectangle for full-image
  /// scope.
  [[nodiscard]] constexpr std::optional<imaging::VisualRegion> sampled_domain(
      const LiveSpatialBinding& current) const noexcept {
    auto local = domain;
    if (local) {
      local->x -= current.sampled.x;
      local->y -= current.sampled.y;
    }
    return local;
  }

  /// Recognize an enabled color criterion combined with suppressive polarity.
  [[nodiscard]] static constexpr bool suppresses_color(imaging::AssistPolarity effect,
                                                       bool color) noexcept {
    return color && effect == imaging::AssistPolarity::Suppress;
  }

  /// Test this layer's current polarity and color selection together.
  [[nodiscard]] bool suppresses_color() const noexcept {
    return suppresses_color(polarity, recipe.color.enabled);
  }

  /// Force subtraction for color suppression and otherwise preserve the configured mask operation.
  [[nodiscard]] imaging::AssistMaskOperation mask_effect() const noexcept {
    return suppresses_color() ? imaging::AssistMaskOperation::Subtract : mask_operation;
  }

  /// Compare identity, spatial constraints, recipe and all selection and mask controls.
  bool operator==(const LiveAssistLayer&) const = default;
};

/// Find a layer's zero-based index only in this ordered policy or return empty when absent.
[[nodiscard]] constexpr std::optional<std::size_t> live_layer_position(
    std::span<const LiveAssistLayer> layers, LiveLayerId id) noexcept {
  const auto found = std::ranges::find(layers, id, &LiveAssistLayer::id);
  if (found == layers.end())
    return {};
  return static_cast<std::size_t>(found - layers.begin());
}

/// Allow at most 64 spatial rules per detection policy.
inline constexpr std::size_t kLiveRegionCapacity = 64;
/// Limit the assist stack to 16 individually addressable layer positions.
inline constexpr std::size_t kLiveLayerCapacity = 16;
/// Initialize the persisted assist gain and gain edits to two.
inline constexpr float kDefaultLiveGain = 2;

/// Specify whether detections in one capture crop should yield negative samples.
struct LiveCropRule final {
  /// Exclude proposals from this crop from positive annotations and display.
  bool background = false;
  /// Request automatic negative collection for qualifying visible detections on a background crop.
  bool save_false_positives = false;
  /// Compare both background treatment and false-positive collection intent.
  bool operator==(const LiveCropRule&) const = default;
};

/// Keep ordered detection, image-assist and collection rules in one editable configuration.
struct LiveDetectionPolicy final {
  /// Store a finite assist gain from zero to eight independently of model confidence.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 8) float gain = kDefaultLiveGain;
  /// Apply at most one override per valid class identity within catalog capacity.
  MMLTK_MAX_ITEMS(data::catalog::kClassCatalogCapacity) std::vector<LiveClassOverride> classes {};
  /// Keep bounded spatial admission rules with distinct nonzero identities.
  MMLTK_MAX_ITEMS(kLiveRegionCapacity) std::vector<LivePolicyRegion> regions {};
  /// Preserve the execution order of uniquely identified assist layers.
  MMLTK_MAX_ITEMS(kLiveLayerCapacity) std::vector<LiveAssistLayer> layers {};
  /// Follow capture crop order, with an empty list retaining whole-sample collection.
  MMLTK_MAX_ITEMS(ml::runtime::kMaximumAnalysisRegions) std::vector<LiveCropRule> crops {};
  /// Match gain and every ordered class, spatial, layer and crop rule.
  bool operator==(const LiveDetectionPolicy&) const = default;
};
/// Select a mutation of an ordered list against the expected policy revision.
enum class LiveListOperation : std::uint8_t {
  /// Insert a supplied value at a valid position through the current end when capacity permits.
  Insert,
  /// Replace an existing value while preserving its key or identity where applicable.
  Replace,
  /// Erase an existing entry without supplying a replacement value.
  Remove,
  /// Relocate an existing entry to its requested final index.
  Move,
  /// Clear the selected list without requiring an entry index or payload.
  Reset
};

/// Describe a bounded list change using positions from one expected revision.
struct LiveOrderedEdit {
  /// Select the list operation, defaulting to insertion.
  LiveListOperation operation = LiveListOperation::Insert;
  /// Address the existing entry or insertion position with a zero-based index.
  std::uint16_t index{};
  /// Specify the final in-range zero-based position after a move.
  std::uint16_t destination{};
  /// Compare operation and both list positions.
  bool operator==(const LiveOrderedEdit&) const = default;
};

/// Modify the ordered class override list without changing a replaced class key.
struct LiveClassEdit final : LiveOrderedEdit {
  /// Supply an override only for insertion or replacement.
  std::optional<LiveClassOverride> value{};
  /// Compare the class payload and inherited ordering instruction.
  bool operator==(const LiveClassEdit&) const = default;
};

/// Modify the spatial rule list, moving matching layer rectangles when a replacement preserves its
/// binding.
struct LiveRegionEdit final : LiveOrderedEdit {
  /// Supply a region only for insertion or replacement and preserve the replaced rule identity.
  std::optional<LivePolicyRegion> value{};
  /// Compare the region payload and inherited ordering instruction.
  bool operator==(const LiveRegionEdit&) const = default;
};

/// Modify the ordered assist stack while preserving identities on replacement.
struct LiveLayerEdit final : LiveOrderedEdit {
  /// Supply a layer only for insertion or replacement.
  std::optional<LiveAssistLayer> value{};
  /// Compare the layer payload and inherited ordering instruction.
  bool operator==(const LiveLayerEdit&) const = default;
};

/// Edit the seed sequence belonging to a specific assist layer.
struct LiveSeedEdit final : LiveOrderedEdit {
  /// Resolve this stable identifier in the policy being edited before applying seed indices.
  LiveLayerId layer{};
  /// Supply a sample-local seed only for insertion or replacement.
  std::optional<imaging::AssistSeed> value{};
  /// Match the owning layer, seed payload and list operation.
  bool operator==(const LiveSeedEdit&) const = default;
};

/// Request a change to the shared assist gain.
struct LiveGainEdit final {
  /// Provide a finite replacement between zero and eight for policy validation.
  float gain = kDefaultLiveGain;
  /// Compare the requested gain values exactly.
  bool operator==(const LiveGainEdit&) const = default;
};

/// Restore the complete detection policy to its default configuration.
struct LivePolicyReset final {
  /// Treat all payload-free policy reset requests as equivalent.
  bool operator==(const LivePolicyReset&) const = default;
};

/// Replace one crop's collection rule, filling missing positions and trimming trailing defaults.
struct LiveCropRuleEdit final {
  /// Select a zero-based capture crop below the maximum analysis region count.
  MMLTK_MAXIMUM(std::uint16_t, ml::runtime::kMaximumAnalysisRegions - 1) std::uint16_t index {};
  /// Set the background and false-positive behavior at the selected position.
  LiveCropRule value{};
  /// Match both crop position and replacement behavior.
  bool operator==(const LiveCropRuleEdit&) const = default;
};

/// Carry exactly one typed change to policy contents or a full reset.
using LivePolicyMutation = std::variant<LiveClassEdit, LiveRegionEdit, LiveLayerEdit, LiveSeedEdit,
                                        LiveGainEdit, LivePolicyReset, LiveCropRuleEdit>;
/// Choose how a versioned edit interacts with the transient draft and installed settings.
enum class LiveEditDelivery : std::uint8_t {
  /// Update the draft without publishing it to application settings.
  Preview,
  /// Publish the change, recognizing release of an already previewed mutation.
  Commit,
  /// Discard the draft and return to the installed policy without applying the mutation.
  Cancel,
  /// Publish the current draft or installed policy without replaying the supplied mutation.
  Apply
};

/// Submit a policy operation against the expected installed settings version.
struct LivePolicyEdit final {
  /// Reject the edit as stale unless this matches the installed policy candidate's version.
  std::uint64_t version{};
  /// Select preview, commit, cancellation or application of the current draft.
  LiveEditDelivery delivery = LiveEditDelivery::Commit;
  /// Describe the change used by preview and commit deliveries.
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
