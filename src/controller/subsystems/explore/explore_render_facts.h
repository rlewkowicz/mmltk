#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/catalog/keypoint_schema.h"
#include "controller/contracts/workspace/annotation.h"
#include "controller/contracts/workflow/explore_filter.h"
#include "controller/presentation/visual/visual_system_types.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller {
/// Bounds a single visible gallery window to 256 image positions.
inline constexpr std::size_t kExploreVisibleItemCapacity = 256U;
/// Explains whether a requested viewport fits item and texture capacities.
enum class ExploreViewportOutcome : std::uint8_t {
  /// Accepts a square-card grid within configured dimensions and item count.
  Ready,
  /// Rejects invalid grid geometry or more than 256 visible positions.
  VisibleCapacityExceeded,
  /// Rejects an otherwise valid grid exceeding maximum pixel dimensions.
  AtlasExtentExceeded
};
/// Selects the presentation granularity of Explore output.
enum class ExploreMode : std::uint8_t {
  /// Arranges multiple images as square cards in an atlas.
  Gallery,
  /// Displays one selected compiled image and its annotations.
  Detail
};

/// Defines a row-aligned window into the filtered image order.
struct ExploreViewport final {
  /// Compares pixel size, starting row and grid dimensions.
  bool operator==(const ExploreViewport&) const = default;
  /// Specifies the visible grid's width and height in pixels.
  VisualExtent extent{};
  /// Locates the first visible row in the order starting at zero.
  std::uint32_t first_row = 0U;
  /// Requests the number of visible rows, defaulting to one.
  std::uint32_t row_count = 1U;
  /// Sets the number of equal-width cards per row.
  std::uint32_t columns = 1U;

  /// Requires positive dimensions evenly divisible into equal square cards.
  [[nodiscard]] bool square_geometry() const noexcept {
    return extent.valid() && row_count != 0U && columns != 0U && extent.width % columns == 0U &&
           extent.height % row_count == 0U && extent.width / columns == extent.height / row_count;
  }

  /// Returns the zero-based order position of the first card.
  [[nodiscard]] constexpr std::size_t FirstPosition() const noexcept {
    return static_cast<std::size_t>(first_row) * columns;
  }

  /// Counts grid positions before clipping to the matching dataset population.
  [[nodiscard]] constexpr std::size_t VisibleCapacity() const noexcept {
    return static_cast<std::size_t>(row_count) * columns;
  }

  /// Limits rows by available pixel height and item capacity, returning zero for no columns.
  [[nodiscard]] constexpr std::uint32_t MaximumRows(std::uint32_t maximum_height) const noexcept;

  /// Checks square-card geometry and the visible item budget.
  [[nodiscard]] bool valid() const noexcept {
    return square_geometry() && VisibleCapacity() <= kExploreVisibleItemCapacity;
  }

  /// Distinguishes invalid grid capacity from excessive atlas dimensions.
  [[nodiscard]] ExploreViewportOutcome Capacity(VisualExtent maximum) const noexcept {
    if (!valid())
      return ExploreViewportOutcome::VisibleCapacityExceeded;
    if (extent.width > maximum.width || extent.height > maximum.height)
      return ExploreViewportOutcome::AtlasExtentExceeded;
    return ExploreViewportOutcome::Ready;
  }
};

/// Computes the smaller per-cell pixel dimension with a minimum of one.
[[nodiscard]] constexpr std::uint32_t explore_atlas_card_extent(
    const ExploreViewport& viewport) noexcept {
  return std::max(1U, std::min(viewport.extent.width / std::max(1U, viewport.columns),
                               viewport.extent.height / std::max(1U, viewport.row_count)));
}

constexpr std::uint32_t ExploreViewport::MaximumRows(std::uint32_t maximum_height) const noexcept {
  if (columns == 0U)
    return 0U;
  return std::min(maximum_height / explore_atlas_card_extent(*this),
                  static_cast<std::uint32_t>(kExploreVisibleItemCapacity / columns));
}

/// Summarizes compiled dimensions, eligible population and class meaning.
struct ExploreDatasetFacts final {
  /// Correlates browsing state with the admitted source and image summaries.
  std::uint64_t identity = 0U;
  /// Counts eligible images in the compiled dataset.
  std::uint32_t image_count = 0U;
  /// Bounds physical compiled indices including slots excluded from browsing.
  std::uint32_t slot_count = 0U;
  /// Specifies the stored image width in pixels.
  std::uint32_t image_width = 0U;
  /// Specifies the stored image height in pixels.
  std::uint32_t image_height = 0U;
  /// Binds class selections to the catalog from which they were resolved.
  ExploreClassCatalogIdentity class_catalog_identity = 0U;
  /// Lists category names in compiled class order.
  MMLTK_MAX_ITEMS(kExploreClassCapacity)
  std::vector<mmltk::backend::data::catalog::ClassName> class_names{};
  /// Provides annotation colors aligned with the dataset categories.
  MMLTK_MAX_ITEMS(kExploreClassCapacity) std::vector<contracts::AnnotationColor> palette {};
  /// Supplies available joint names and connections by class.
  MMLTK_MAX_ITEMS(kExploreClassCapacity)
  std::vector<mmltk::backend::data::catalog::ClassKeypointSchema> keypoint_schemas{};
};

/// Locates one class annotation within an Explore image product.
struct ExploreLabel final {
  /// Provides opposing corners of the label's display rectangle.
  contracts::AnnotationBox box{};
  /// Indexes the class name and color in dataset order.
  std::uint16_t category = 0U;
  /// Identifies the compiled image slot that contributed this annotation.
  std::uint32_t compiled_index = 0U;
};

/// Summarizes a filtered order and its bounded visible subset.
struct ExploreOrderFacts final {
  /// Counts all matches including images outside the viewport.
  std::uint32_t matching_count = 0U;
  /// Identifies the ordering permutation, with zero selecting unshuffled order.
  std::uint64_t shuffle_seed = 0U;
  /// Lists physical dataset indices in visible card order.
  MMLTK_MAX_ITEMS(kExploreVisibleItemCapacity) std::vector<std::uint32_t> visible_indices {};
};

/// Digests the ordered 32-bit indices and count in little-endian byte order.
[[nodiscard]] constexpr std::uint64_t explore_visible_indices_digest(
    const std::span<const std::uint32_t> visible_indices) noexcept {
  constexpr std::uint64_t offset = 14'695'981'039'346'656'037ULL;
  constexpr std::uint64_t prime = 1'099'511'628'211ULL;
  std::uint64_t digest = offset;
  const auto append = [&](const std::uint32_t value) {
    for (unsigned shift = 0U; shift != 32U; shift += 8U) {
      digest ^= (value >> shift) & 0xffU;
      digest *= prime;
    }
  };
  for (const auto compiled_index : visible_indices)
    append(compiled_index);
  append(static_cast<std::uint32_t>(visible_indices.size()));
  return digest;
}

/// Controls reproducible augmentation of browsed images.
struct ExploreAugmentationPreview final {
  /// Checks whether preview enablement and seed are unchanged.
  bool operator==(const ExploreAugmentationPreview&) const = default;
  /// Requests augmentation of displayed imagery when true.
  bool enabled = false;
  /// Selects the random transformation sequence for repeatable previews.
  std::uint64_t seed = 0U;
};

/// Configures presentation of original geometry in detail mode.
struct ExploreDetailView final {
  /// Requests original dimensions alongside compiled detail geometry.
  bool show_original_dimensions = false;
};

/// Maps logical gallery rows to a circular physical atlas.
struct ExploreAtlasLayout final {
  /// Identifies the first logical row represented in the current view.
  std::uint32_t first_row = 0U;
  /// Counts logical rows exposed by the current layout.
  std::uint32_t row_count = 0U;
  /// Reports how many physical rows fit in the backing atlas.
  std::uint32_t row_capacity = 0U;
  /// Identifies the physical row corresponding to the first logical row.
  std::uint32_t row_origin = 0U;
  /// Sets the card positions available across each stored row.
  std::uint32_t columns = 0U;
  /// Measures the square card side length in pixels.
  std::uint32_t card_extent = 0U;
  /// Compares logical row coverage and physical placement together.
  bool operator==(const ExploreAtlasLayout&) const = default;
};
MMLTK_REFLECT_ENUM(ExploreViewportOutcome)
MMLTK_REFLECT_ENUM(ExploreMode)
MMLTK_REFLECT_FIELDS(ExploreViewport)
MMLTK_REFLECT_FIELDS(ExploreDatasetFacts)
MMLTK_REFLECT_FIELDS(ExploreLabel)
MMLTK_REFLECT_FIELDS(ExploreOrderFacts)
MMLTK_REFLECT_FIELDS(ExploreAugmentationPreview)
MMLTK_REFLECT_FIELDS(ExploreDetailView)
MMLTK_REFLECT_FIELDS(ExploreAtlasLayout)
}  // namespace mmltk::controller
