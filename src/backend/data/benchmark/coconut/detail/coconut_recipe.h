#pragma once
#include "benchmark_dataset_compiler.h"
#include "annotations/benchmark_annotation_cache.h"
#include "pipeline/detail/benchmark_trace.h"
#include "compile_resources.h"
#include "common/types/cancellation_observation.h"
#include "coconut/annotations/coconut_annotations.h"
#include "coconut_catalog.h"
#include "compiled/compiled_format.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include <nlohmann/json.hpp>

namespace mmltk::backend::data::benchmark_internal {
/// Carries protected preparation resources through source acquisition and assembly.
using detail::CompileAllowance;
class BenchmarkCompilePipeline;
class ProgressReporter;
struct BenchmarkCacheLayout;
class CoconutPhysicalMembership;
struct CoconutPhysicalImage;
struct AdmittedRecipeArchive;
struct CoconutRecipeInputs;
/// Reserves pipeline transport when available before release acquisition and borrows the cache,
/// catalog, progress and optional pipeline until all controllers settle.
[[nodiscard]] std::shared_ptr<CoconutRecipeInputs> acquire_coconut_recipe_inputs(
    const BenchmarkCacheLayout&, const CoconutRecipeCatalog&, ProgressReporter&, std::size_t,
    mmltk::common::concurrency::CancellationObservation, const BenchmarkTraceSink&,
    std::size_t download_connections = 0, std::span<const int> cpus = {},
    std::function<void(std::exception_ptr)> failed = {},
    BenchmarkCompilePipeline* execution = nullptr);

/// Collects settled release and stock labels, storage totals and manifest evidence.
struct CoconutRecipePreparation {
  /// Retains source preparation state across the recipe handoff.
  std::shared_ptr<CoconutRecipeInputs> inputs;
  /// Owns admitted per-namespace views after extension overlap reconciliation.
  std::vector<CoconutComponent> components;
  /// Retains original COCO split snapshots for stock labels alongside cached and newly published
  /// native inputs.
  std::vector<CocoAnnotationSplit> stock_splits;
  /// Reports whether the participating annotation preparations all reused cache data.
  bool annotation_cache_hit = true;
  /// Totals retained annotation artifacts, normalized products, inventories and proofs in bytes.
  std::uint64_t annotation_storage_bytes = 0;
  /// Counts extra-large rows removed because the large release already supplied those images.
  std::uint64_t duplicate_xl_images = 0;
  /// Counts admitted validation images across stock and relabeled sources.
  std::uint64_t validation_images = 0;
  /// Records release identities, component provenance and final membership statistics.
  nlohmann::json manifest;
};

/// Appends omitted-object diagnostics in bounded JSON line batches without making reporting
/// failures fatal.
class CoconutFailureReport {
public:
  /// Selects failed.txt under the nearest cache ancestor or supplied root and borrows the progress
  /// reporter.
  CoconutFailureReport(const std::filesystem::path& cache_root, ProgressReporter& progress);
  /// Attempts to flush pending diagnostics before closing the report.
  ~CoconutFailureReport();
  /// Writes pending records without propagating reporting errors.
  void flush() noexcept;
  /// Appends one omission with source and object identity and warns once even if opening the report
  /// fails.
  void reject(const CoconutPhysicalImage&, std::uint64_t release_image_id, std::string_view release,
              std::uint64_t object_id, std::uint64_t category_id, std::string_view reason) noexcept;

private:
  /// Names the append-only failure report for this cache.
  std::filesystem::path path_;
  /// Borrows the reporter used to announce omissions or an unwritable report.
  ProgressReporter& progress_;
  /// Writes and clears pending data while the owner holds the report mutex.
  void flush_unlocked();
  /// Opens lazily on the first rejected object and appends subsequent records.
  std::ofstream stream_;
  /// Reuses up to 64 KiB of pending lines and writes individual records of at least 64 KiB
  /// directly.
  std::string pending_;
  /// Allows idle flush calls to return immediately while all state transitions remain locked.
  std::atomic<bool> dirty_{false};
  /// Serializes pending bytes, stream writes and warning state.
  std::mutex mutex_;
  /// Prevents repeated attempts to open the same failure report.
  bool attempted_ = false;
  /// Limits user-visible omission warnings to one per report.
  bool warned_ = false;
};

/// Derives pinned annotation releases and distinct image archives from the effective dataset
/// selection.
[[nodiscard]] CoconutRecipeCatalog coconut_recipe_catalog(BenchmarkDatasetSelection);
/// Settles original and release labels, reconciles overlap and rejects physical identity conflicts
/// across training and validation.
[[nodiscard]] CoconutRecipePreparation prepare_coconut_recipe(
    const BenchmarkCompilerConfig&, const BenchmarkCacheLayout&, const CoconutRecipeCatalog&,
    std::span<const AdmittedRecipeArchive>, const CoconutPhysicalMembership&, ProgressReporter&,
    CoconutFailureReport&, std::size_t, mmltk::common::concurrency::CancellationObservation,
    const BenchmarkTraceSink&, std::shared_ptr<CoconutRecipeInputs> inputs = {},
    BenchmarkCompilePipeline* execution = nullptr, CompileAllowance preparation = {},
    CocoAnnotationInputObserver stock_input = {});
/// Recognizes relabeled COCO and Objects365 validation releases.
[[nodiscard]] bool coconut_validation_component(CoconutEdition) noexcept;
/// Maps a physical namespace to its compiled annotation provenance or rejects an invalid namespace.
[[nodiscard]] AnnotationSource coconut_annotation_source(CoconutImageNamespace);
}  // namespace mmltk::backend::data::benchmark_internal
