#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/record_projection.h"
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <string>
#include <vector>
#include "backend/data/compiled/compiled_format_limits.h"
#include "controller/contracts/application_boundary.h"
#include "backend/data/catalog/class_catalog.h"

namespace mmltk::controller::contracts {
/// Which compiled dataset supplies the Explore gallery.
enum class ExploreDatasetSource : std::uint8_t {
  /// Use the training split path from dataset settings.
  Train = 0,
  /// Use the validation split configured for training.
  Validation = 1,
  /// Read the configured test split.
  Test = 2,
  /// Use the independently chosen Explore dataset path.
  Custom = 3,
};
MMLTK_REFLECT_ENUM(ExploreDatasetSource)

/// Resolved gallery selection with the configured path and its availability.
struct ExploreSourceFact final {
  /// Split or custom source requested by the user.
  ExploreDatasetSource selection = ExploreDatasetSource::Train;
  /// Bounded path selected for the gallery.
  MMLTK_MAX_PATH_BYTES std::string compiled_source;
  /// Whether a nonempty path is configured. Opening the dataset is a separate check.
  bool available = false;
  /// Compare the selected source, resolved path and availability.
  bool operator==(const ExploreSourceFact&) const = default;
};
MMLTK_REFLECT_FIELDS(ExploreSourceFact)
}  // namespace mmltk::controller::contracts

namespace mmltk::controller {
/// Maximum number of class identifiers supported by dataset filtering.
inline constexpr std::size_t kExploreClassCapacity = mmltk::backend::data::MAX_CLASSES;
/// Order in which matching images appear in the gallery.
enum class ExploreOrder : std::uint8_t {
  /// Keep matching images in compiled order.
  Sequential = 0,
  /// Permute matching images using the configured seed.
  Shuffled = 1,
};
/// Interpretation of the class identifiers supplied for filtering or drawing.
enum class ExploreClassSelectionMode : std::uint8_t {
  /// Enable every class in the current catalog.
  All = 0,
  /// Disable every class.
  None = 1,
  /// Enable only explicitly selected identifiers.
  Subset = 2,
};

/// Class visibility policy shared by the gallery filter and overlay renderer.
struct ExploreClassSelection final {
  /// Determines whether the explicit class list applies.
  ExploreClassSelectionMode mode = ExploreClassSelectionMode::All;
  /// Supply a nonempty, strictly increasing list of in-range class indices for a subset. Leave it
  /// empty for All or None.
  MMLTK_MAX_ITEMS(kExploreClassCapacity) std::vector<std::uint32_t> classes {};
  /// Compare the selection policy and ordered identifiers.
  bool operator==(const ExploreClassSelection&) const = default;

  /// Emit one enabled flag per catalog index and return the enabled count so callers can detect
  /// out-of-range subset entries.
  std::size_t Project(std::size_t count, auto&& sink) const {
    std::size_t visible = 0U;
    for (std::size_t id = 0U; id < count; ++id) {
      const bool enabled = mode == ExploreClassSelectionMode::All ||
                           (mode == ExploreClassSelectionMode::Subset && visible < classes.size() &&
                            classes[visible] == id);
      sink(id, enabled);
      visible += enabled;
    }
    return visible;
  }
};

/// Visibility of native annotation layers and local captions in Explore.
struct ExploreOverlay final {
  /// Limit the annotations drawn to the selected classes.
  ExploreClassSelection class_selection{};
  /// Draw object bounding rectangles.
  bool show_boxes = true;
  /// Display object segmentation regions.
  bool show_masks = true;
  /// Overlay annotated landmark positions.
  bool show_keypoints = true;
  /// Show local captions independently of native rendering.
  bool show_labels = true;
  /// Compare every overlay preference including captions.
  bool operator==(const ExploreOverlay&) const = default;
  /// Compare native pixel requirements while ignoring local caption visibility.
  [[nodiscard]] bool SameSemantics(const ExploreOverlay&) const noexcept;
};

/// Dataset membership, count and ordering criteria for the gallery.
struct ExploreFilter final {
  /// Classes considered when selecting gallery content.
  ExploreClassSelection class_selection{};
  /// Inclusive lower bound on instance count.
  std::uint32_t minimum_instances = 0U;
  /// Inclusive upper bound on instance count.
  std::uint32_t maximum_instances = 10'000U;
  /// First eligible image index in the compiled dataset.
  std::uint64_t minimum_compiled_index = 0U;
  /// Last eligible compiled index, inclusive. The maximum unsigned 64-bit value leaves the upper
  /// bound open.
  std::uint64_t maximum_compiled_index = std::numeric_limits<std::uint64_t>::max();
  /// Choose compiled order or a seeded permutation.
  ExploreOrder order = ExploreOrder::Sequential;
  /// Value used to reproduce shuffled browsing order.
  std::uint64_t shuffle_seed = 0U;
  /// Require bounding box annotations for matching content.
  bool require_boxes = false;
  /// Require mask annotations for matching content.
  bool require_masks = false;
  /// Compare membership criteria, ordering and shuffle seed.
  bool operator==(const ExploreFilter&) const = default;
};

/// Submit gallery membership and drawing preferences together.
struct ExploreFilterUpdate final {
  /// Rules determining which images enter the gallery.
  ExploreFilter filter{};
  /// Annotation layers to display on those images.
  ExploreOverlay overlay{};
};

/// Nonzero fingerprint of an ordered class catalog.
using ExploreClassCatalogIdentity = std::uint64_t;

/// Hash the count, lengths and bytes of borrowed names in order, reserving zero for an absent
/// identity.
[[nodiscard]] inline ExploreClassCatalogIdentity explore_class_catalog_identity(
    const std::span<const mmltk::backend::data::catalog::ClassName> class_names) noexcept {
  constexpr ExploreClassCatalogIdentity offset_basis = 14'695'981'039'346'656'037ULL;
  constexpr ExploreClassCatalogIdentity prime = 1'099'511'628'211ULL;
  ExploreClassCatalogIdentity identity = offset_basis;
  const auto mix = [&identity](const std::uint8_t value) {
    identity ^= value;
    identity *= prime;
  };
  const auto mix_size = [&mix](std::uint64_t value) {
    for (std::size_t byte = 0U; byte != sizeof(value); ++byte) {
      mix(static_cast<std::uint8_t>(value & 0xffU));
      value >>= 8U;
    }
  };
  mix_size(static_cast<std::uint64_t>(class_names.size()));
  for (const auto& class_name : class_names) {
    mix_size(static_cast<std::uint64_t>(class_name.value.size()));
    for (const unsigned char value : class_name.value)
      mix(value);
  }
  return identity == 0U ? 1U : identity;
}

/// Remember filter choices together with the class catalog that gives their indices meaning.
struct ExploreFilterPreferences final {
  /// Catalog fingerprint associated with these choices, zero when unbound.
  ExploreClassCatalogIdentity class_catalog_identity = 0U;
  /// Saved image selection and overlay visibility.
  ExploreFilterUpdate policy{};
};
MMLTK_REFLECT_FIELDS(ExploreClassSelection)
MMLTK_REFLECT_FIELDS(ExploreOverlay)
/// Native overlay comparison excluding labels because caption visibility is local.
using ExplorePixelFields =
    frameworks::reflection::RecordComparison<ExploreOverlay, &ExploreOverlay::show_labels>;

inline bool ExploreOverlay::SameSemantics(const ExploreOverlay& other) const noexcept {
  return ExplorePixelFields::equal(*this, other);
}
MMLTK_REFLECT_FIELDS(ExploreFilter)
MMLTK_REFLECT_FIELDS(ExploreFilterUpdate)
MMLTK_REFLECT_ENUM(ExploreOrder)
MMLTK_REFLECT_ENUM(ExploreClassSelectionMode)
}  // namespace mmltk::controller
