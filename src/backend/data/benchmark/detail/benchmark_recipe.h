#pragma once
#include "src/backend/data/benchmark/detail/benchmark_cache.h"
#include "src/backend/data/benchmark/detail/benchmark_trace.h"
#include "src/backend/data/benchmark/detail/benchmark_archive.h"
#include "src/backend/data/detail/compile_resources.h"
#include "src/backend/data/benchmark/detail/benchmark_annotations.h"
#include "src/backend/data/benchmark/detail/benchmark_annotation_cache.h"
#include "src/backend/data/benchmark/detail/benchmark_sampling.h"
#include "src/backend/data/benchmark/detail/benchmark_progress.h"
#include "src/backend/data/benchmark/detail/benchmark_catalog.h"
#include "src/backend/data/benchmark/detail/benchmark_download.h"
#include "src/backend/data/benchmark/detail/benchmark_images.h"
#include "src/backend/data/benchmark/detail/benchmark_writer.h"
#include <span>
#include "src/backend/data/benchmark/coconut/detail/coconut_annotations.h"
#include "src/backend/data/benchmark/coconut/detail/coconut_catalog.h"
#include "src/backend/data/benchmark/coconut/detail/coconut_inventory.h"
#include "src/backend/data/benchmark/benchmark_dataset_compiler.h"
#include "src/common/types/cancellation_observation.h"
#include <optional>
#include "src/common/io/file_digest.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <exception>
#include <fstream>
#include <mutex>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <stdexcept>
#include <vector>
#include <nlohmann/json.hpp>
namespace mmltk::backend::data::benchmark_internal {
using mmltk::backend::data::detail::CompileAllowance;
using mmltk::backend::data::detail::CompileExecutionLimits;
using mmltk::backend::data::detail::CompileResources;
class BenchmarkCompilePipeline;
class CoconutPhysicalMembership;
struct AdmittedRecipeArchive;
[[nodiscard]] CompileResources custom_annotation_resources();
struct CustomRecipeCatalog {
 CatalogArtifact coco_annotations, coco_train_images, coco_val_images, objects_annotations, open_images_boxes, open_images_classes;
 std::vector<CatalogArtifact> objects_images;
 std::uint32_t coco_train_images_count = 118287U;
 std::uint32_t coco_validation_images_count = 5000U;
};
[[nodiscard]] CustomRecipeCatalog custom_recipe_catalog();
struct CustomRecipePreparation {
 std::filesystem::path coco_train_index_path, coco_val_index_path, objects_index_path, open_images_index_path;
 std::optional<NormalizedAnnotationReadView> coco_train, coco_val, objects, open_images;
 bool coco_indexes_cache_hit, objects_index_cache_hit, open_images_index_cache_hit;
 CombinedSupplementalSamplingResult combined_sampling;
 SupplementalSamplingResult objects_sampling, open_images_sampling;
 std::vector<CatalogArtifact> sampling_object_artifacts;
};
[[nodiscard]] CustomRecipePreparation prepare_custom_recipe(const BenchmarkCompilerConfig&, const BenchmarkCacheLayout&, const CustomRecipeCatalog&, ProgressReporter&, std::size_t,
 mmltk::common::concurrency::CancellationObservation, const BenchmarkTraceSink&, std::span<const int> worker_cpus = {}, BenchmarkCompilePipeline* execution = nullptr,
 CompileAllowance preparation = {}, CocoAnnotationSplitSink coco_ready = {}, std::function<void(const NormalizedAnnotationReadView&)> selected_ready = {});
}  // namespace mmltk::backend::data::benchmark_internal
namespace mmltk::backend::data::benchmark_internal {
struct CoconutRecipeInputs;
[[nodiscard]] std::shared_ptr<CoconutRecipeInputs> acquire_coconut_recipe_inputs(const BenchmarkCacheLayout&, const CoconutRecipeCatalog&, ProgressReporter&, std::size_t,
 mmltk::common::concurrency::CancellationObservation, const BenchmarkTraceSink&, std::size_t download_connections = 0, std::span<const int> cpus = {},
 std::function<void(std::exception_ptr)> failed = {}, BenchmarkCompilePipeline* execution = nullptr);
struct CoconutRecipePreparation {
 std::shared_ptr<CoconutRecipeInputs> inputs;
 std::vector<CoconutComponent> components;
 // Cached components need publication; freshly imported native images already published.
 std::optional<NormalizedAnnotationIndex> stock_validation;
 bool annotation_cache_hit = true;
 std::uint64_t annotation_storage_bytes = 0;
 std::uint64_t stock_validation_generation = 0;
 std::uint64_t duplicate_xl_images = 0;
 std::uint64_t validation_images = 0;
 nlohmann::json manifest;
};
class CoconutFailureReport {
public:
 CoconutFailureReport(const std::filesystem::path& cache_root, ProgressReporter& progress);
 ~CoconutFailureReport();
 void flush() noexcept;
 void reject(const CoconutPhysicalImage&, std::uint64_t release_image_id, std::string_view release, std::uint64_t object_id, std::uint64_t category_id, std::string_view reason) noexcept;

private:
 std::filesystem::path path_;
 ProgressReporter& progress_;
 void flush_unlocked();
 std::ofstream stream_;
 std::string pending_;
 // Fast path only; pending bytes and every dirty transition stay under mutex_.
 std::atomic<bool> dirty_{false};
 std::mutex mutex_;
 bool attempted_ = false;
 bool warned_ = false;
};
[[nodiscard]] CoconutRecipeCatalog coconut_recipe_catalog(CoconutValidation);
[[nodiscard]] CoconutRecipePreparation prepare_coconut_recipe(const BenchmarkCompilerConfig&, const BenchmarkCacheLayout&, const CoconutRecipeCatalog&, std::span<const AdmittedRecipeArchive>,
 const CoconutPhysicalMembership&, ProgressReporter&, CoconutFailureReport&, std::size_t, mmltk::common::concurrency::CancellationObservation, const BenchmarkTraceSink&,
 std::shared_ptr<CoconutRecipeInputs> inputs = {}, BenchmarkCompilePipeline* execution = nullptr, CompileAllowance preparation = {}, CocoAnnotationInputObserver stock_input = {});
[[nodiscard]] bool coconut_validation_component(CoconutEdition) noexcept;
[[nodiscard]] AnnotationSource coconut_annotation_source(CoconutImageNamespace);
// Same compiler entry with explicit private source catalog, not a second execution path.
// Optional effect-only notifications and private execution limits support
// bounded local catalogs. Membership and scheduling remain compiler-owned.
std::optional<common::io::FileSnapshot> compile_benchmark_recipe(BenchmarkCompilerConfig, const CoconutRecipeCatalog*, const CustomRecipeCatalog* = nullptr,
 const std::function<void(BenchmarkDatasetSource, std::string_view)>& source_labels_started = {}, const BenchmarkImageReadObserver& image_opened = {}, CompileExecutionLimits = {},
 CocoAnnotationInputObserver stock_input = {}, const std::function<void()>& selection_started = {}, const std::function<void(BenchmarkDatasetSource, std::string_view)>& source_images_acquired = {},
 CompiledPublicationDirectory* staging = nullptr);
}  // namespace mmltk::backend::data::benchmark_internal
