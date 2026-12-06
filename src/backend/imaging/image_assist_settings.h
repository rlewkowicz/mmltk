#pragma once
#include <compare>
#include <cstddef>
#include <cstdint>
#include <vector>
#include "src/frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::imaging {
// Shared HSV value. The name and field order are also the persistent Annotation vocabulary.
struct AnnotationColor final {
 float hue = 0.0F;
 float saturation = 0.0F;
 float value = 0.0F;
 [[nodiscard]] bool valid() const noexcept {
  return hue >= 0.0F && hue <= 360.0F && saturation >= 0.0F && saturation <= 1.0F && value >= 0.0F && value <= 1.0F;
 }
 auto operator<=>(const AnnotationColor&) const = default;
};
MMLTK_REFLECT_FIELDS(AnnotationColor)
enum class AssistEdgeAlgorithm : std::uint8_t { Bypass, Canny, Sobel, Scharr };
enum class AssistConnectivity : std::uint8_t { Four, Eight };
enum class AssistSeedOperation : std::uint8_t { Add, Subtract };
enum class AssistMorphology : std::uint8_t { None, Grow, Shrink, Close };
enum class AssistPolarity : std::uint8_t { Amplify, Suppress };
MMLTK_REFLECT_ENUM(AssistEdgeAlgorithm)
MMLTK_REFLECT_ENUM(AssistConnectivity)
MMLTK_REFLECT_ENUM(AssistSeedOperation)
MMLTK_REFLECT_ENUM(AssistMorphology)
MMLTK_REFLECT_ENUM(AssistPolarity)
struct AssistColorSelection final {
 bool enabled = false;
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
 // Gaussian prefilter radius in pixels. Thresholds use normalized luminance-gradient magnitude.
 MMLTK_MAXIMUM(std::uint8_t, 8) std::uint8_t smoothing = 0;
 std::uint8_t kernel = 3;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float low = 0.1F;
 MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float high = 0.3F;
 [[nodiscard]] bool valid() const noexcept {
  return (kernel == 3 || (kernel == 5 && algorithm == AssistEdgeAlgorithm::Sobel)) && (algorithm != AssistEdgeAlgorithm::Canny || low <= high);
 }
 bool operator==(const AssistEdgeSelection&) const = default;
};
struct AssistSeed final {
 AssistSeedOperation operation = AssistSeedOperation::Add;
 std::uint32_t x{}, y{};
 bool operator==(const AssistSeed&) const = default;
};
inline constexpr std::size_t kAssistSeedCapacity = 48;
struct ImageAssistRecipe final {
 AssistColorSelection color{};
 AssistEdgeSelection edge{};
 bool connected = false;
 AssistConnectivity connectivity = AssistConnectivity::Four;
 MMLTK_MAX_ITEMS(kAssistSeedCapacity) std::vector<AssistSeed> seeds{};
 AssistMorphology morphology = AssistMorphology::None;
 MMLTK_MAXIMUM(std::uint16_t, 64) std::uint16_t radius = 0;
 [[nodiscard]] bool valid() const noexcept;
 [[nodiscard]] bool has_criteria() const noexcept { return color.enabled || edge.algorithm != AssistEdgeAlgorithm::Bypass; }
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
