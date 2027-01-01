#pragma once
#include "benchmark_dataset_compiler.h"
#include "annotations/benchmark_annotation_cache.h"
#include "pipeline/detail/benchmark_trace.h"
#include "compile_resources.h"
#include "common/types/cancellation_observation.h"
#include "annotations/benchmark_annotations.h"
#include "benchmark_catalog.h"
#include "benchmark_sampling.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Passes reserved preparation capacity to independently admitted sources.
using detail::CompileAllowance;
class BenchmarkCompilePipeline;
class ProgressReporter;
struct BenchmarkCacheLayout;

/// Groups required metadata and image artifacts for the balanced COCO training recipe.
struct CustomRecipeCatalog {
  /// Supplies the shared train2017 and val2017 instances archive.
  CatalogArtifact coco_annotations;
  /// Supplies the COCO training JPEG collection.
  CatalogArtifact coco_train_images;
  /// Supplies the COCO validation JPEG collection.
  CatalogArtifact coco_val_images;
  /// Supplies the Objects365 training annotation archive.
  CatalogArtifact objects_annotations;
  /// Supplies the Open Images training bounding-box CSV.
  CatalogArtifact open_images_boxes;
  /// Supplies the class descriptions required to validate mapped Open Images labels.
  CatalogArtifact open_images_classes;
  /// Indexes training patch artifacts by the shard numbers used in Objects365 metadata.
  std::vector<CatalogArtifact> objects_images;
  /// Checks source training image count before dropping empty rows.
  std::uint32_t coco_train_images_count = 118287U;
  /// Requires this many normalized validation images after indexing.
  std::uint32_t coco_validation_images_count = 5000U;
};

/// Returns the default stock artifact set and expected COCO image counts.
[[nodiscard]] CustomRecipeCatalog custom_recipe_catalog();

/// Retains normalized selections, source cache locations and sampling evidence for output planning.
struct CustomRecipePreparation {
  /// Locates the full normalized COCO training cache.
  std::filesystem::path coco_train_index_path;
  /// Locates the full normalized COCO validation cache.
  std::filesystem::path coco_val_index_path;
  /// Locates the complete Objects365 index underlying its sample.
  std::filesystem::path objects_index_path;
  /// Locates the complete Open Images index underlying its sample.
  std::filesystem::path open_images_index_path;
  /// Retains training rows with mapped COCO annotations.
  std::optional<NormalizedAnnotationReadView> coco_train;
  /// Retains every required COCO validation row including empty images.
  std::optional<NormalizedAnnotationReadView> coco_val;
  /// Retains the selected Objects365 rows with full index custody.
  std::optional<NormalizedAnnotationReadView> objects;
  /// Retains the selected Open Images rows with full index custody.
  std::optional<NormalizedAnnotationReadView> open_images;
  /// Indicates whether discovery admitted both stock COCO indexes.
  bool coco_indexes_cache_hit;
  /// Indicates reuse of the Objects365 annotation index.
  bool objects_index_cache_hit;
  /// Indicates reuse of the Open Images annotation index.
  bool open_images_index_cache_hit;
  /// Preserves joint targets, source limits and chosen shard costs after moving out per-source
  /// selections.
  CombinedSupplementalSamplingResult combined_sampling;
  /// Owns the Objects365 sample and class coverage totals.
  SupplementalSamplingResult objects_sampling;
  /// Owns the Open Images sample and class coverage totals.
  SupplementalSamplingResult open_images_sampling;
  /// Retains the ordered patch descriptors supplying the sampler's byte costs.
  std::vector<CatalogArtifact> sampling_object_artifacts;
};

/// Prepares three sources independently, rejects overlapping COCO splits and publishes settled
/// supplemental views concurrently after balanced selection.
[[nodiscard]] CustomRecipePreparation prepare_custom_recipe(
    const BenchmarkCompilerConfig&, const BenchmarkCacheLayout&, const CustomRecipeCatalog&,
    ProgressReporter&, std::size_t, mmltk::common::concurrency::CancellationObservation,
    const BenchmarkTraceSink&, std::span<const int> worker_cpus = {},
    BenchmarkCompilePipeline* execution = nullptr, CompileAllowance preparation = {},
    CocoAnnotationSplitSink coco_ready = {},
    std::function<void(const NormalizedAnnotationReadView&)> selected_ready = {});
}  // namespace mmltk::backend::data::benchmark_internal
