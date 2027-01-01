#pragma once  // backend.data private implementation boundary
#include "detail/benchmark_catalog.h"
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Identifies a pinned COCONut release in persisted inventory and completion records.
enum class CoconutEdition : std::uint8_t {
  /// Combines relabeled COCO training and unlabeled 2017 images.
  Base = 0,
  /// Supplies replacement labels for COCO validation images.
  RelabeledValidation = 1,
  /// Adds training annotations for the large release's Objects365 patches.
  Large = 2,
  /// Adds the extra-large Objects365 training extension subject to overlap reconciliation.
  XLarge = 3,
  /// Supplies validation annotations for Objects365 version one.
  ObjectsValidation = 4,
  /// Supplies COCO training labels without adding the unlabeled split.
  Small = 5
};

/// Reports whether an edition supplies COCO training annotations from the small or base release.
[[nodiscard]] constexpr bool coconut_coco_training(CoconutEdition edition) noexcept {
  return edition == CoconutEdition::Base || edition == CoconutEdition::Small;
}
/// Identifies a physical image domain using stable persisted numeric values.
enum class CoconutImageNamespace : std::uint8_t {
  /// Resolves images in the COCO 2017 training archive.
  CocoTrain = 0,
  /// Resolves additional training images in the COCO 2017 unlabeled archive.
  CocoUnlabeled = 1,
  /// Resolves images in the COCO 2017 validation archive.
  CocoValidation = 2,
  /// Separates the original Objects365 validation images from version-two patches.
  Objects365V1 = 3,
  /// Identifies the patched Objects365 training image collection.
  Objects365V2 = 4
};
// Persisted inventory and completion identities retain these numeric meanings.
static_assert(static_cast<std::uint8_t>(CoconutEdition::Base) == 0 &&
              static_cast<std::uint8_t>(CoconutEdition::RelabeledValidation) == 1 &&
              static_cast<std::uint8_t>(CoconutEdition::Large) == 2 &&
              static_cast<std::uint8_t>(CoconutEdition::XLarge) == 3 &&
              static_cast<std::uint8_t>(CoconutEdition::ObjectsValidation) == 4 &&
              static_cast<std::uint8_t>(CoconutEdition::Small) == 5);
static_assert(static_cast<std::uint8_t>(CoconutImageNamespace::CocoTrain) == 0 &&
              static_cast<std::uint8_t>(CoconutImageNamespace::CocoUnlabeled) == 1 &&
              static_cast<std::uint8_t>(CoconutImageNamespace::CocoValidation) == 2 &&
              static_cast<std::uint8_t>(CoconutImageNamespace::Objects365V1) == 3 &&
              static_cast<std::uint8_t>(CoconutImageNamespace::Objects365V2) == 4);

/// Pins the repository revision and artifacts that constitute one annotation release.
struct CoconutReleaseComponent {
  /// Selects the release's expected input layout and physical sources.
  CoconutEdition edition;
  /// Borrows the repository name used in download paths and cache ownership.
  std::string_view name;
  /// Borrows the immutable revision used for downloads and release identity.
  std::string_view revision;
  /// Requires this many offered rows for complete import, with zero deriving the count from input.
  std::uint64_t expected_rows;
  /// Owns the ordered descriptors for the release's raw annotation and mask files.
  std::vector<CatalogArtifact> annotations;
};

/// Associates an image archive with its physical namespace and cache location.
struct RecipeImageArchive {
  /// Selects the physical image IDs served by this archive.
  CoconutImageNamespace source;
  /// Identifies the source patch, using zero for unpartitioned inputs.
  std::uint16_t shard = 0;
  /// Names the cache partition holding this archive's images.
  std::string cache_shard;
  /// Specifies download identity and integrity expectations for the image archive.
  CatalogArtifact artifact;
};
/// Identifies observable release preparation boundaries.
enum class CoconutReleaseBoundary {
  /// Signals that the release has supplied its metadata.
  MetadataConsumed,
  /// Signals entry into mask processing for the release or part.
  MasksStarted
};

/// Collects the concrete source recipe shared by production and bounded local release fixtures.
struct CoconutRecipeCatalog {
  /// Lists the selected annotation releases in preparation order.
  std::vector<CoconutReleaseComponent> releases;
  /// Lists the image archives needed for selected physical namespaces.
  std::vector<RecipeImageArchive> images;
  /// Identifies original COCO annotations for stock labels or optional recovery.
  CatalogArtifact stock_annotations;
  /// Sets the expected COCO validation image count, normally 5000.
  std::uint64_t coco_validation_images = 5000U;
  /// Observes release activity outside owner and reporter locks without controlling readiness, work
  /// selection or cache admission.
  std::function<void(CoconutEdition, CoconutReleaseBoundary)> release_observer;
};

/// Versions exact RGB segment decoding and run normalization in release identities.
inline constexpr std::string_view kCoconutNormalizationRevision = "coconut-exact-rgb-rle-v1";
/// Borrows the process-lifetime table of pinned annotation releases.
[[nodiscard]] std::span<const CoconutReleaseComponent> coconut_release_catalog();
/// Borrows the pinned release for an edition or throws for an unknown edition.
[[nodiscard]] const CoconutReleaseComponent& coconut_release_component(CoconutEdition edition);
/// Borrows the catalog descriptor for additional unlabeled COCO 2017 images.
[[nodiscard]] const CatalogArtifact& coconut_unlabeled_images_artifact();
/// Borrows the catalog descriptor for the Objects365 validation image archive.
[[nodiscard]] const CatalogArtifact& coconut_validation_images_artifact();
/// Borrows training patch numbers for large or extra-large editions and rejects unrelated editions.
[[nodiscard]] std::span<const unsigned> coconut_objects_training_shards(CoconutEdition edition);
/// Returns the stable physical namespace name or throws for an unknown value.
[[nodiscard]] std::string_view coconut_namespace_name(CoconutImageNamespace source);
}  // namespace mmltk::backend::data::benchmark_internal
