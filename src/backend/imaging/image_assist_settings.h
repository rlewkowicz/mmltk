#pragma once
#include <algorithm>
#include <array>
#include "annotation_color.h"
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::imaging {
/// Choose the derivative operator used to detect selection boundaries.
enum class AssistEdgeAlgorithm : std::uint8_t {
  /// Disable derivative filtering.
  Bypass,
  /// Use directional suppression and connected threshold hysteresis.
  Canny,
  /// Use a three- or five-pixel derivative kernel.
  Sobel,
  /// Use a three-by-three Scharr stencil for edge gradients.
  Scharr
};
/// Select which neighbors can join a connected component.
enum class AssistConnectivity : std::uint8_t {
  /// Connect pixels sharing an edge.
  Four,
  /// Include diagonally adjacent pixels.
  Eight
};
/// Choose the footprint affected by a selection seed.
enum class AssistSeedShape : std::uint8_t {
  /// Apply the seed to a reachable component.
  Connected,
  /// Apply a radial dab with configurable hardness.
  Brush
};
MMLTK_REFLECT_ENUM(AssistSeedShape)
/// Choose how a seed changes existing selection coverage.
enum class AssistSeedOperation : std::uint8_t {
  /// Include the seeded region.
  Add,
  /// Remove coverage from the seeded region.
  Subtract
};
/// Choose a square-neighborhood mask operation with replicated active borders.
enum class AssistMorphology : std::uint8_t {
  /// Preserve coverage without a morphology pass.
  None,
  /// Expand foreground by neighborhood maxima.
  Grow,
  /// Contract foreground by neighborhood minima.
  Shrink,
  /// Grow then shrink to bridge narrow gaps.
  Close
};
/// Choose how selection coverage influences a response.
enum class AssistPolarity : std::uint8_t {
  /// Increase the contribution of selected pixels.
  Amplify,
  /// Reduce the contribution of selected pixels.
  Suppress
};
/// Combine computed coverage with an existing mask.
enum class AssistMaskOperation : std::uint8_t {
  /// Request no explicit mask combination.
  None,
  /// Combine foreground from either mask.
  Add,
  /// Remove selected foreground from the existing mask.
  Subtract,
  /// Keep only shared foreground.
  Intersect,
  /// Use the newly computed mask as the result.
  Replace
};
MMLTK_REFLECT_ENUM(AssistEdgeAlgorithm)
MMLTK_REFLECT_ENUM(AssistConnectivity)
MMLTK_REFLECT_ENUM(AssistSeedOperation)
MMLTK_REFLECT_ENUM(AssistMorphology)
MMLTK_REFLECT_ENUM(AssistPolarity)
MMLTK_REFLECT_ENUM(AssistMaskOperation)

/// Control edge detection and which side acts as a selection barrier.
struct AssistEdgeSelection final {
  /// Derivative or bypass mode used before region selection.
  AssistEdgeAlgorithm algorithm = AssistEdgeAlgorithm::Bypass;
  // Gaussian prefilter radius in pixels. Thresholds are fractions of the selected
  // derivative's full-contrast axial step. Canny uses both, Sobel/Scharr use high.
  /// Gaussian prefilter radius from zero to eight pixels.
  MMLTK_MINIMUM(std::uint8_t, 0) MMLTK_MAXIMUM(std::uint8_t, 8) std::uint8_t smoothing = 0;
  /// Closing radius from zero to eight pixels for bridging edge gaps.
  MMLTK_MINIMUM(std::uint8_t, 0) MMLTK_MAXIMUM(std::uint8_t, 8) std::uint8_t gap_radius = 0;
  /// Treat zero-valued pixels as barriers instead of nonzero edges.
  bool fill_white = false;
  /// Derivative width in pixels, normally three and optionally five for Sobel.
  std::uint8_t kernel = 3;
  /// Weak Canny cutoff as a unit fraction of a full-contrast axial step.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float low = 0.1F;
  /// Strong edge cutoff on the same unit scale, also used alone by Sobel and Scharr.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float high = 0.3F;

  /// Borrow the static list of allowed derivative widths for the chosen operator.
  [[nodiscard]] static constexpr std::span<const std::uint8_t> kernels(
      AssistEdgeAlgorithm algorithm) noexcept {
    static constexpr std::array<std::uint8_t, 2> sizes{3, 5};
    return std::span{sizes}.first(algorithm == AssistEdgeAlgorithm::Sobel ? sizes.size() : 1);
  }

  /// Check kernel compatibility and require ordered thresholds for Canny.
  [[nodiscard]] bool valid() const noexcept {
    return std::ranges::contains(kernels(algorithm), kernel) &&
           (algorithm != AssistEdgeAlgorithm::Canny || low <= high);
  }

  /// Compare operator, radii, barrier polarity, kernel and thresholds.
  bool operator==(const AssistEdgeSelection&) const = default;
};

/// An ordered selection edit anchored at one image pixel.
struct AssistSeed final {
  /// Choose whether this seed adds or removes coverage.
  AssistSeedOperation operation = AssistSeedOperation::Add;
  /// Horizontal pixel coordinate of the edit.
  std::uint32_t x{};
  /// Vertical pixel coordinate of the edit.
  std::uint32_t y{};
  /// Apply connected selection or a local brush footprint.
  AssistSeedShape shape = AssistSeedShape::Connected;
  /// Compare edit direction, location and selection footprint.
  bool operator==(const AssistSeed&) const = default;
};

/// Maximum number of ordered edits accepted by a recipe.
inline constexpr std::size_t kAssistSeedCapacity = 48;

/// Guide foreground expansion using color and component overlap.
struct AssistHintFill final {
  /// Enable color-guided expansion of a supplied hint.
  bool enabled = false;
  /// Allowed normalized color difference from zero to one.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float color_tolerance = 0.12F;
  /// Maximum expansion radius from zero to 64 pixels.
  MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 64) std::uint16_t growth = 16;
  /// Prefer the component with the greatest hint overlap.
  bool dominant_component = true;
  /// Compare activation, tolerance, growth and component policy.
  bool operator==(const AssistHintFill&) const = default;
};
MMLTK_REFLECT_FIELDS(AssistHintFill)

/// Describe a reproducible selection, cleanup and mask refinement pass.
struct ImageAssistRecipe final {
  /// Optional asymmetric HSV criteria.
  AssistColorSelection color{};
  /// Boundary detector and barrier settings.
  AssistEdgeSelection edge{};
  /// Optional expansion driven by an existing mask.
  AssistHintFill hint{};
  /// Use seed-driven selection with the specified neighborhood.
  bool connected = false;
  /// Pixel adjacency rule for component labeling.
  AssistConnectivity connectivity = AssistConnectivity::Four;
  /// Scale soft matches toward full coverage within eligible components, keeping the original
  /// weight at zero and saturating at one.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float spread = 1;
  /// Radial brush extent from zero to 128 pixels.
  MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 128) std::uint16_t brush_radius = 8;
  /// Unit fraction controlling the solid core of a dab.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0) MMLTK_MAXIMUM(float, 1) float brush_hardness = 0.75F;
  /// Extend selected coverage onto neighboring edge pixels.
  bool include_edges = false;
  /// Exclude wand components touching the active domain boundary.
  bool closed_only = false;
  /// Apply local foreground density filtering.
  bool smooth_mask = false;
  /// Density neighborhood radius from one to four pixels.
  MMLTK_MINIMUM(std::uint8_t, 1) MMLTK_MAXIMUM(std::uint8_t, 4) std::uint8_t contour_radius = 1;
  /// Minimum foreground fraction from 0.01 through one for smoothing.
  MMLTK_FINITE MMLTK_MINIMUM(float, 0.01F) MMLTK_MAXIMUM(float, 1) float density_threshold = 0.5F;
  /// Filter disconnected foreground components by area and rank.
  bool remove_islands = false;
  /// Maximum number of retained components, from one through 256.
  MMLTK_MINIMUM(std::uint16_t, 1)
  MMLTK_MAXIMUM(std::uint16_t, 256) std::uint16_t maximum_islands = 1;
  /// Discard islands below this minimum area, configurable from one through 4096 pixels.
  MMLTK_MINIMUM(std::uint32_t, 1)
  MMLTK_MAXIMUM(std::uint32_t, 4096) std::uint32_t minimum_island_area = 1;
  /// Fill enclosed background components.
  bool fill_holes = false;
  /// Boundary softening radius from zero to 32 pixels.
  MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 32) std::uint16_t feather = 0;
  /// Up to 48 selection edits applied in order.
  MMLTK_MAX_ITEMS(kAssistSeedCapacity) std::vector<AssistSeed> seeds {};
  /// Apply square growth, shrinkage or closing with replicated domain borders.
  AssistMorphology morphology = AssistMorphology::None;
  /// Morphology radius in pixels, positive when active and at most 64.
  MMLTK_MINIMUM(std::uint16_t, 0) MMLTK_MAXIMUM(std::uint16_t, 64) std::uint16_t radius = 0;
  /// Remove narrow features before limiting the band, using zero through 128 full-resolution
  /// pixels.
  MMLTK_MINIMUM(std::uint16_t, 0)
  MMLTK_MAXIMUM(std::uint16_t, 128) std::uint16_t minimum_segment_width = 0;
  /// Final band width limit from zero to 128 full-resolution pixels, disabled at zero.
  MMLTK_MINIMUM(std::uint16_t, 0)
  MMLTK_MAXIMUM(std::uint16_t, 128) std::uint16_t maximum_segment_width = 0;
  /// Measure the limited band from the interior side.
  bool width_from_inside = false;
  /// Validate reflected ranges, color and edge consistency and positive active morphology radius.
  [[nodiscard]] bool valid() const noexcept;

  /// Require labels for hints, island removal, hole filling or a width limit.
  [[nodiscard]] bool needs_cleanup_labels() const noexcept {
    return hint.enabled || remove_islands || fill_holes || maximum_segment_width != 0;
  }

  /// Report whether smoothing, narrow-feature removal or label-based cleanup is needed.
  [[nodiscard]] bool cleans_mask() const noexcept {
    return smooth_mask || minimum_segment_width > 1 || needs_cleanup_labels();
  }

  /// Recognize enabled color, a derivative operator or a brush seed in connected mode.
  [[nodiscard]] bool has_criteria() const noexcept {
    return color.enabled || edge.algorithm != AssistEdgeAlgorithm::Bypass ||
           (connected && std::ranges::any_of(seeds, [](const auto& seed) {
              return seed.shape == AssistSeedShape::Brush;
            }));
  }

  /// Compare the complete recipe including ordered seeds.
  bool operator==(const ImageAssistRecipe&) const = default;
};
MMLTK_REFLECT_FIELDS(AssistEdgeSelection)
MMLTK_REFLECT_FIELDS(AssistSeed)
MMLTK_REFLECT_FIELDS(ImageAssistRecipe)

inline bool ImageAssistRecipe::valid() const noexcept {
  return !frameworks::reflection::validate_reflected_fields(*this) && color.valid() &&
         edge.valid() && (morphology == AssistMorphology::None || radius > 0);
}
}  // namespace mmltk::backend::imaging
