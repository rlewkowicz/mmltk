#pragma once
#include <algorithm>
#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::imaging {
// Shared HSV value. The name and field order are also the persistent Annotation vocabulary.
struct AnnotationColor final {
 float hue = 0.0F;
 float saturation = 0.0F;
 float value = 0.0F;
 // Semantic admission belongs to the ordered edit owner after the request is decoded.
 template <float AnnotationColor::* Channel>
 [[nodiscard]] static consteval frameworks::reflection::FieldConstraint authoring_bounds() {
  return {.finite = true, .has_minimum = true, .has_maximum = true, .minimum = 0, .maximum = Channel == &AnnotationColor::hue ? 360.0L : 1.0L};
 }
 [[nodiscard]] bool valid() const noexcept;
 auto operator<=>(const AnnotationColor&) const = default;
};
MMLTK_REFLECT_FIELDS(AnnotationColor)
inline bool AnnotationColor::valid() const noexcept {
 bool valid = true;
 frameworks::reflection::visit_materialized_members<AnnotationColor>(
  [&]<class Channel>(const auto&) { valid = valid && frameworks::reflection::satisfies(this->*Channel::pointer, authoring_bounds<Channel::pointer>()); });
 return valid;
}
enum class AssistEdgeAlgorithm : std::uint8_t { Bypass, Canny, Sobel, Scharr };
enum class AssistConnectivity : std::uint8_t { Four, Eight };
enum class AssistSeedShape : std::uint8_t { Connected, Brush };
MMLTK_REFLECT_ENUM(AssistSeedShape)
enum class AssistSeedOperation : std::uint8_t { Add, Subtract };
enum class AssistMorphology : std::uint8_t { None, Grow, Shrink, Close };
enum class AssistPolarity : std::uint8_t { Amplify, Suppress };
enum class AssistMaskOperation : std::uint8_t { None, Add, Subtract, Intersect, Replace };
MMLTK_REFLECT_ENUM(AssistEdgeAlgorithm)
MMLTK_REFLECT_ENUM(AssistConnectivity)
MMLTK_REFLECT_ENUM(AssistSeedOperation)
MMLTK_REFLECT_ENUM(AssistMorphology)
MMLTK_REFLECT_ENUM(AssistPolarity)
MMLTK_REFLECT_ENUM(AssistMaskOperation)
struct AssistColorSelection final {
 bool enabled = false;
 // Asymmetric channel distances from the swatch. Hue follows signed circular
 // degrees; an achromatic pixel or swatch uses the saturation and value axes.
 AnnotationColor swatch{}, core_minus{}, core_plus{}, outer_minus{}, outer_plus{};
 [[nodiscard]] bool valid() const noexcept {
  const auto ordered = [](const AnnotationColor& core, const AnnotationColor& outer) {
   return core.valid() && outer.valid() && core.hue <= outer.hue && core.saturation <= outer.saturation && core.value <= outer.value;
  };
  return swatch.valid() && ordered(core_minus, outer_minus) && ordered(core_plus, outer_plus);
 }
 bool operator==(const AssistColorSelection&) const = default;
};
struct AssistEdgeSelection final {
 AssistEdgeAlgorithm algorithm = AssistEdgeAlgorithm::Bypass;
 // Gaussian prefilter radius in pixels. Thresholds are fractions of the selected
 // derivative's full-contrast axial step. Canny uses both, Sobel/Scharr use high.
 MMLTK_MINIMUM(std::uint8_t, 0) MMLTK_MAXIMUM(std::uint8_t, 8) std::uint8_t smoothing = 0;
 MMLTK_MINIMUM(std::uint8_t, 0) MMLTK_MAXIMUM(std::uint8_t, 8) std::uint8_t gap_radius = 0;
 bool fill_white = false;
 std::uint8_t kernel = 3;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float low = 0.1F;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float high = 0.3F;
 [[nodiscard]] static constexpr std::span<const std::uint8_t> kernels(AssistEdgeAlgorithm algorithm) noexcept {
  static constexpr std::array<std::uint8_t, 2> sizes{3, 5};
  return std::span{sizes}.first(algorithm == AssistEdgeAlgorithm::Sobel ? sizes.size() : 1);
 }
 [[nodiscard]] bool valid() const noexcept { return std::ranges::contains(kernels(algorithm), kernel) && (algorithm != AssistEdgeAlgorithm::Canny || low <= high); }
 bool operator==(const AssistEdgeSelection&) const = default;
};
struct AssistSeed final {
 AssistSeedOperation operation = AssistSeedOperation::Add;
 std::uint32_t x{}, y{};
 AssistSeedShape shape = AssistSeedShape::Connected;
 bool operator==(const AssistSeed&) const = default;
};
inline constexpr std::size_t kAssistSeedCapacity = 48;
struct AssistHintFill final {
 bool enabled = false;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float color_tolerance = 0.12F;
 MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 64) std::uint16_t growth = 16;
 bool dominant_component = true;
 bool operator==(const AssistHintFill&) const = default;
};
MMLTK_REFLECT_FIELDS(AssistHintFill)
struct ImageAssistRecipe final {
 AssistColorSelection color{};
 AssistEdgeSelection edge{};
 AssistHintFill hint{};
 bool connected = false;
 AssistConnectivity connectivity = AssistConnectivity::Four;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float spread = 1;
 MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 128) std::uint16_t brush_radius = 8;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float brush_hardness = 0.75F;
 bool include_edges = false;
 bool closed_only = false;  // Wand components touching the active domain boundary are excluded.
 bool smooth_mask = false;
 MMLTK_MINIMUM(std::uint8_t, 1) MMLTK_MAXIMUM(std::uint8_t, 4) std::uint8_t contour_radius = 1;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0.01F) MMLTK_MAXIMUM(float, 1) float density_threshold = 0.5F;
 bool remove_islands = false;
 MMLTK_MINIMUM(std::uint16_t, 1) MMLTK_MAXIMUM(std::uint16_t, 256) std::uint16_t maximum_islands = 1;
 MMLTK_MINIMUM(std::uint32_t, 1) MMLTK_MAXIMUM(std::uint32_t, 4096) std::uint32_t minimum_island_area = 1;
 bool fill_holes = false;
 MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 32) std::uint16_t feather = 0;
 MMLTK_MAX_ITEMS(kAssistSeedCapacity) std::vector<AssistSeed> seeds {};
 // Grow/shrink/close use a square pixel radius and replicate the active domain border.
 AssistMorphology morphology = AssistMorphology::None;
 MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 64) std::uint16_t radius = 0;
 // Remove narrow features before limiting the final band, in full-resolution mask pixels.
 MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 128) std::uint16_t minimum_segment_width = 0;
 MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 128) std::uint16_t maximum_segment_width = 0;
 bool width_from_inside = false;
 [[nodiscard]] bool valid() const noexcept;
 [[nodiscard]] bool needs_cleanup_labels() const noexcept { return hint.enabled || remove_islands || fill_holes || maximum_segment_width != 0; }
 [[nodiscard]] bool cleans_mask() const noexcept { return smooth_mask || minimum_segment_width > 1 || needs_cleanup_labels(); }
 [[nodiscard]] bool has_criteria() const noexcept {
  return color.enabled || edge.algorithm != AssistEdgeAlgorithm::Bypass || (connected && std::ranges::any_of(seeds, [](const auto& seed) { return seed.shape == AssistSeedShape::Brush; }));
 }
 bool operator==(const ImageAssistRecipe&) const = default;
};
MMLTK_REFLECT_FIELDS(AssistColorSelection)
MMLTK_REFLECT_FIELDS(AssistEdgeSelection)
MMLTK_REFLECT_FIELDS(AssistSeed)
MMLTK_REFLECT_FIELDS(ImageAssistRecipe)
inline bool ImageAssistRecipe::valid() const noexcept {
 return !frameworks::reflection::validate_reflected_fields(*this) && color.valid() && edge.valid() && (morphology == AssistMorphology::None || radius > 0);
}
}  // namespace mmltk::backend::imaging
