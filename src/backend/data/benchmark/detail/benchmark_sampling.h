#pragma once  // backend.data private implementation boundary
#include "compile_execution.h"
#include <array>
#include <atomic>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>
#include "annotations/benchmark_annotations.h"
#include "common/types/cancellation_observation.h"
#include "frameworks/reflection/reflected_field_policy.h"

namespace mmltk::backend::data::benchmark_internal {
/// Provides optional parallel source preparation under one sampler workspace reservation.
using detail::CompileExecution;
/// Versions deterministic class balancing and archive selection in manifests.
inline constexpr std::string_view kSupplementalSamplingRevision =
    "coco80-adaptive-objects-heavy-v2";
/// Divides each supplemental population by six before adding its whole-image contribution.
inline constexpr std::uint32_t kSupplementalBudgetDenominator = 6U;
/// Sets minimum Open Images diversity to one twenty-fourth of the target rounded down, with at
/// least one image.
inline constexpr std::uint32_t kOpenImagesDiversityDenominator = 24U;
/// Limits Open Images to one sixth of the target rounded down, subject to the diversity minimum.
inline constexpr std::uint32_t kOpenImagesMaximumDenominator = 6U;

/// Compares available and selected coverage for one supplemental source.
struct SupplementalSamplingStats {
  /// Counts images in the full source before shard filtering.
  std::uint64_t full_images = 0U;
  /// Counts boxes in the complete source index.
  std::uint64_t full_boxes = 0U;
  /// Counts distinct source images chosen for the sample.
  std::uint64_t selected_images = 0U;
  /// Counts boxes reachable from the chosen image rows.
  std::uint64_t selected_boxes = 0U;
  /// Counts source images containing each target class, counting repeated instances once per image.
  std::array<std::uint64_t, 80> available_class_images{};
  /// Counts selected images containing each target class.
  std::array<std::uint64_t, 80> selected_class_images{};
};
MMLTK_REFLECT_FIELDS(SupplementalSamplingStats)

/// Combines a source-ordered sample view with complete and selected coverage totals.
struct SupplementalSamplingResult {
  /// Retains immutable source backing and exposes only selected image positions.
  NormalizedAnnotationReadView view;
  /// Reports population and sample coverage in image and box units.
  SupplementalSamplingStats stats;
};

/// Returns both balanced supplemental selections and the archive cost of making them available.
struct CombinedSupplementalSamplingResult {
  /// Contains the selected Objects365 training rows and coverage.
  SupplementalSamplingResult objects365;
  /// Contains the selected Open Images training rows and coverage.
  SupplementalSamplingResult open_images;
  /// Sets the exact combined number of supplemental images.
  std::uint64_t target_images = 0U;
  /// Requires at least this many selected Open Images rows.
  std::uint64_t open_images_floor = 0U;
  /// Allows at most this many selected Open Images rows.
  std::uint64_t open_images_ceiling = 0U;
  /// Sums expected download bytes for the chosen Objects365 archives.
  std::uint64_t objects365_archive_bytes = 0U;
  /// Lists selected Objects365 patch IDs in ascending order.
  std::vector<std::uint16_t> objects365_shards;
};

/// Balances image-level class deficits against COCO training, requiring correct source types, at
/// least six images per supplement, shard costs and an attainable exact mix.
[[nodiscard]] CombinedSupplementalSamplingResult sample_combined_supplemental_indices(
    const NormalizedAnnotationIndex& coco_train, const NormalizedAnnotationIndex& objects365,
    const NormalizedAnnotationIndex& open_images,
    std::span<const std::uint64_t> objects365_shard_bytes,
    mmltk::common::concurrency::CancellationObservation cancel_requested = {},
    CompileExecution* execution = nullptr);
}  // namespace mmltk::backend::data::benchmark_internal
