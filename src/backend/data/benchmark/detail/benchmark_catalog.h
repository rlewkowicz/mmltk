#pragma once  // backend.data private implementation boundary
#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include "backend/data/benchmark/benchmark_dataset_compiler.h"

namespace mmltk::backend::data::benchmark_internal {
/// Versions the pinned source descriptors recorded in benchmark manifests.
inline constexpr std::string_view kBenchmarkCatalogRevision = "benchmark-sources-v1";
/// Versions the target category mapping used to admit normalized indexes.
inline constexpr std::string_view kBenchmarkMappingRevision = "coco80-faithful-annotations-v3";

/// Describes one downloadable benchmark artifact and its expected verification evidence.
struct CatalogArtifact {
  /// Identifies the artifact across cache records and progress updates.
  std::string artifact_id;
  /// Provides the upstream location used for acquisition.
  std::string url;
  /// Names the local download within its source cache.
  std::string filename;
  /// Specifies the expected length in bytes or zero when unspecified.
  std::uint64_t expected_size = 0U;
  /// Specifies a pinned hexadecimal digest when available.
  std::string expected_sha256;
  /// Identifies the originating dataset for acquisition and reporting.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
};

/// Maps a nonzero numeric source category to a checked target class.
struct NumericCategoryMapping {
  /// Identifies the unique positive category number in source metadata.
  std::uint32_t source_id = 0U;
  /// Indexes one of the eighty COCO target classes.
  std::uint8_t target_id = 0U;
  /// Borrows the exact category name expected in the source.
  std::string_view expected_name;
};

/// Provides direct numeric class translation and required source names.
struct CategoryLookup {
  /// Indexes target classes by source ID, using negative one for unmapped entries.
  std::vector<std::int16_t> target_by_id;
  /// Borrows mapped source names for metadata verification.
  std::unordered_map<std::uint32_t, std::string_view> expected_names;
};

/// Requires unique positive source IDs and valid targets and returns a lookup borrowing the
/// supplied names.
[[nodiscard]] CategoryLookup make_numeric_lookup(std::span<const NumericCategoryMapping> mappings);

/// Checks mapped source categories exactly once while allowing unrelated source labels.
class NumericCategoryAdmission final {
public:
  /// Borrows the expected mapping throughout metadata admission.
  explicit NumericCategoryAdmission(const CategoryLookup& lookup) : lookup_(lookup) {}

  /// Ignores unmapped IDs and rejects repeated mapped IDs or mismatched names.
  void observe(std::optional<std::uint32_t> id, std::optional<std::string_view> name);
  /// Rejects a document missing any required mapped category.
  void complete() const;

private:
  /// Borrows the target and expected-name lookup used during observation.
  const CategoryLookup& lookup_;
  /// Tracks mapped source IDs whose names were accepted.
  std::unordered_set<std::uint32_t> matched_;
};

/// Maps an Open Images identifier and its expected description to a target class.
struct StringCategoryMapping {
  /// Borrows the source machine identifier found in bounding-box rows.
  std::string_view source_id;
  /// Indexes the mapped COCO target class.
  std::uint8_t target_id = 0U;
  /// Borrows the required Open Images class description.
  std::string_view expected_name;
};

/// Borrows the eighty class names in compiled target order.
[[nodiscard]] const std::array<std::string_view, 80>& coco80_class_names() noexcept;
/// Borrows fixed COCO category numbers, target IDs and expected names.
[[nodiscard]] std::span<const NumericCategoryMapping> coco_category_mappings() noexcept;
/// Borrows the fixed Objects365 categories mapped into COCO targets.
[[nodiscard]] std::span<const NumericCategoryMapping> objects365_category_mappings() noexcept;
/// Borrows Open Images machine identifiers and expected descriptions for mapped classes.
[[nodiscard]] std::span<const StringCategoryMapping> open_images_category_mappings() noexcept;
/// Borrows the shared archive descriptor for COCO training and validation annotations.
[[nodiscard]] const CatalogArtifact& coco_annotations_artifact() noexcept;
/// Borrows the pinned COCO train2017 image archive descriptor.
[[nodiscard]] const CatalogArtifact& coco_train_images_artifact() noexcept;
/// Borrows the pinned COCO val2017 image archive descriptor.
[[nodiscard]] const CatalogArtifact& coco_val_images_artifact() noexcept;
/// Borrows the Objects365 version-two training annotation descriptor.
[[nodiscard]] const CatalogArtifact& objects365_annotations_artifact() noexcept;
/// Returns owned download descriptors for patches zero through fifty in numeric order.
[[nodiscard]] std::vector<CatalogArtifact> objects365_train_image_artifacts();
/// Borrows the version-six training box CSV descriptor used for Open Images.
[[nodiscard]] const CatalogArtifact& open_images_boxes_artifact() noexcept;
/// Borrows the version-seven boxable class description descriptor.
[[nodiscard]] const CatalogArtifact& open_images_classes_artifact() noexcept;
/// Borrows the training JPEG URL pattern containing the hexadecimal ID placeholder.
[[nodiscard]] std::string_view open_images_train_image_url_template() noexcept;
/// Formats a training JPEG URL using sixteen lowercase hexadecimal digits including leading zeros.
[[nodiscard]] std::string open_images_train_image_url(std::uint64_t image_id);
/// Borrows the stable dataset name or returns the unknown spelling for invalid sources.
[[nodiscard]] std::string_view benchmark_source_name(BenchmarkDatasetSource source) noexcept;
/// Borrows the release version or returns the unknown spelling for invalid sources.
[[nodiscard]] std::string_view benchmark_source_version(BenchmarkDatasetSource source) noexcept;
}  // namespace mmltk::backend::data::benchmark_internal
