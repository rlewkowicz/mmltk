#pragma once
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "compile_resources.h"
#include "common/types/cancellation_observation.h"
#include "acquisition/detail/benchmark_curl.h"
#include "benchmark_annotations.h"
#include "acquisition/detail/benchmark_cache.h"
#include "detail/benchmark_catalog.h"
#include "acquisition/detail/benchmark_download.h"
#include <cstddef>
#include <array>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <utility>

namespace mmltk::backend::data::benchmark_internal {
/// Passes the active compilation grant to nested source operations.
using mmltk::backend::data::detail::CompileAllowance;
/// Describes handle requirements for admitting annotation work.
using mmltk::backend::data::detail::CompileResources;
class BenchmarkCompilePipeline;
class ProgressReporter;
class ArtifactProgressTotals;
/// Invalidates failed metadata and downloads replacements with shared progress accounting and at
/// most three concurrent artifacts.
[[nodiscard]] std::vector<DownloadResult> repair_annotation_artifacts(
    std::vector<DownloadRequest>, BenchmarkDatasetSource, std::string_view, ProgressReporter&,
    ArtifactProgressTotals&, std::size_t, mmltk::common::concurrency::CancellationObservation,
    const BenchmarkTraceSink&, BenchmarkCompilePipeline* execution = nullptr,
    const CompileAllowance& parent = {}, detail::StorageReservationPool* storage = nullptr);
/// Locks extraction of a matching archive suffix, returning its archive-derived identity or
/// propagating the member error.
[[nodiscard]] std::string extract_archive_member(
    const std::filesystem::path&, std::string_view, const std::filesystem::path&, std::string_view,
    const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
    const BenchmarkTraceSink&, detail::StorageReservationPool* storage = nullptr,
    BenchmarkCompilePipeline* execution = nullptr, const CompileAllowance& parent = {});
/// Probes the index against its stored proof, treating malformed data as a miss while propagating
/// cancellation and cache failures.
[[nodiscard]] std::optional<NormalizedAnnotationIndex> discover_cached_index(
    const std::filesystem::path&, BenchmarkDatasetSource, std::string_view,
    mmltk::common::concurrency::CancellationObservation, const BenchmarkTraceSink&);
/// Locks a split, rechecks its digest and publishes a newly built index only on a miss.
[[nodiscard]] NormalizedAnnotationIndex load_or_build_index(
    const BenchmarkCacheLayout&, const std::filesystem::path&, BenchmarkDatasetSource,
    std::string_view, std::string_view, mmltk::common::concurrency::CancellationObservation,
    const BenchmarkTraceSink&,
    const std::function<NormalizedAnnotationIndex(const CompileAllowance&)>&,
    detail::StorageReservationPool* storage = nullptr,
    BenchmarkCompilePipeline* execution = nullptr, const CompileAllowance& parent = {});
/// Attempts indexing up to three times with repair between structural failures, propagating
/// cancellation and local capacity or cache errors immediately.
void retry_annotation_indexing(mmltk::common::concurrency::CancellationObservation,
                               const std::function<void()>&,
                               const std::function<void(const std::exception&)>&);
/// Identifies when a split begins consuming its archive or JSON input.
enum class CocoAnnotationInputBoundary {
  /// Reports that the requested member is about to be extracted.
  Extracting,
  /// Reports that a missing index requires reading the extracted JSON.
  Parsing
};
/// Observes input activity with a training flag and the impending operation.
using CocoAnnotationInputObserver = std::function<void(bool, CocoAnnotationInputBoundary)>;
/// Controls whether a split participates and whether its absence blocks compilation.
enum class CocoSplitAdmission : std::uint8_t {
  /// Skips cache probing and acquisition for this split.
  Unselected,
  /// Allows compilation to proceed if the split is unavailable.
  Optional,
  /// Requires an admitted index before the cache can release its result.
  Required
};

/// Selects independent admission policies for the two COCO splits.
struct CocoAnnotationRequest {
  /// Determines whether training annotations are needed.
  CocoSplitAdmission train = CocoSplitAdmission::Unselected;
  /// Determines whether validation annotations are needed.
  CocoSplitAdmission validation = CocoSplitAdmission::Unselected;
};

/// Returns independently admitted COCO indexes and their retained storage footprint.
struct CocoAnnotationIndexes {
  /// Names the normalized training index in the source cache.
  std::filesystem::path train_path;
  /// Names the normalized validation index in the source cache.
  std::filesystem::path validation_path;
  /// Retains immutable training data when admission succeeded.
  std::optional<NormalizedAnnotationIndex> train;
  /// Retains immutable validation data when admission succeeded.
  std::optional<NormalizedAnnotationIndex> validation;
  /// Indicates that every selected split was already available during discovery.
  bool cache_hit = false;
  /// Counts retained archive, JSON, index and proof bytes when the result is released.
  std::uint64_t retained_storage_bytes = 0;
};

/// Delivers a snapshot of one split that can outlive its notification.
struct CocoAnnotationSplit {
  /// Selects training when true and validation otherwise.
  bool training = false;
  /// Advances on withdrawal so consumers can discard superseded work.
  std::uint64_t generation = 1;
  /// Marks an admission or final omission for this generation, which a later withdrawal can
  /// supersede.
  bool terminal = false;
  /// Retains admitted backing or stays empty during withdrawal or final omission.
  std::optional<NormalizedAnnotationIndex> index;
};

/// Receives a split by value and may be invoked concurrently for independent splits.
using CocoAnnotationSplitSink = std::function<void(CocoAnnotationSplit)>;
/// Names the lifecycle lock shared by COCO discovery and repair.
inline constexpr std::string_view coco_annotation_lock = "coco-annotations.lifecycle.lock";
/// Charges one descriptor and protects three more for source continuation.
[[nodiscard]] CompileResources annotation_source_resources();
/// Protects four descriptors for a complete independent source before acquiring image leases.
[[nodiscard]] CompileResources annotation_preparation_resources();
/// Acquires an artifact channel for pipeline work or returns null without a pipeline.
[[nodiscard]] std::unique_ptr<BenchmarkCurl::Channel> annotation_transport(
    BenchmarkCompilePipeline*, mmltk::common::concurrency::CancellationObservation);
/// Acquires cancellable shared custody of a source lock against the supplied parent grant.
[[nodiscard]] std::shared_ptr<ArtifactLease> acquire_annotation_source(
    const std::filesystem::path&, mmltk::common::concurrency::CancellationObservation,
    BenchmarkCompilePipeline*, const CompileAllowance& parent = {});

/// Holds source custody from construction through settlement so callers can acquire other sources
/// before discovery.
class CocoAnnotationCache final {
public:
  /// Borrows cache and trace through settlement and takes supplied lease custody or acquires the
  /// COCO lock.
  CocoAnnotationCache(const BenchmarkCacheLayout&, const CatalogArtifact&, CocoAnnotationRequest,
                      std::uint32_t train_count, std::uint32_t validation_count, int parse_workers,
                      mmltk::common::concurrency::CancellationObservation,
                      const BenchmarkTraceSink&, BenchmarkCompilePipeline* execution = nullptr,
                      detail::StorageReservationPool* storage = nullptr,
                      std::shared_ptr<ArtifactLease> custody = {});

  /// Installs a sink before discovery to retain immutable snapshots and report withdrawals as
  /// pending at a newer generation.
  void observe_splits(CocoAnnotationSplitSink sink,
                      std::array<std::uint64_t, 2> generations = {1, 1}) {
    split_sink_ = std::move(sink);
    split_generations_ = generations;
  }

  /// Installs an activity observer before discovery for extraction and parsing through settlement.
  void observe_input(CocoAnnotationInputObserver observer) {
    input_observer_ = std::move(observer);
  }

  /// Probes selected splits independently, publishes hits and schedules one shared request for
  /// misses.
  void discover(ProgressReporter&);
  /// Counts currently admitted training and validation indexes.
  [[nodiscard]] std::uint64_t completed_indexes() const noexcept;

  /// Borrows the archive request until settlement changes it or the cache is destroyed.
  [[nodiscard]] const std::optional<DownloadRequest>& pending_download() const noexcept {
    return pending_;
  }

  /// Propagates cancellation or a required miss and settles unavailable optional splits with a
  /// warning.
  void download_unavailable(const BenchmarkDownloadUnavailable&, ProgressReporter&);
  /// Consumes the pending archive, overlaps extraction with parsing and adjusts the completed count
  /// across repairs and withdrawals.
  void settle(DownloadResult, ProgressReporter&, std::size_t workers, std::uint64_t& completed,
              std::uint64_t total);
  /// Rejects unsettled or missing required data, accounts retained bytes and transfers results
  /// while releasing source custody.
  [[nodiscard]] CocoAnnotationIndexes finish();

  /// Borrows the source lease allocation while the cache still holds custody.
  [[nodiscard]] const CompileAllowance& allowance() const noexcept { return lease_->allowance(); }

private:
  /// Sends the current generation, finality and any admitted backing to the split observer.
  void publish_split(bool training, bool terminal);
  /// Drops an admitted result and publishes a newer pending generation.
  void withdraw_split(bool training);
  /// Rechecks a split by digest and parses the extracted JSON only if rebuilding is necessary.
  void build_split(bool training, const std::string&, ProgressReporter&, const CompileAllowance&);
  /// Removes stale JSON and normalized artifacts for selected splits still lacking an index.
  void invalidate_missing();
  /// Reports unavailable optional COCO annotations at most once.
  void warn_unavailable(ProgressReporter&);
  /// Completes observer notifications for selected splits left without indexes.
  void settle_missing_splits();
  /// Resolves the cached instances JSON path for training or validation.
  [[nodiscard]] std::filesystem::path source_json(bool training) const;
  /// Borrows the directory layout used to resolve lock, source and index paths.
  const BenchmarkCacheLayout& cache_;
  /// Retains the shared archive destination and transport settings for acquisition and repair.
  DownloadRequest request_;
  /// Keeps independent admission requirements for both splits.
  CocoAnnotationRequest selection_;
  /// Suppresses repeated warnings when multiple optional inputs fail.
  bool warned_unavailable_ = false;
  /// Supplies the expected training image count to the parser.
  std::uint32_t train_count_;
  /// Supplies the expected validation image count to the parser.
  std::uint32_t validation_count_;
  /// Requests the worker count for each split parser.
  int parse_workers_;
  /// Observes cancellation during lock acquisition, discovery, extraction and repair.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Borrows the event sink shared by acquisition and parsing.
  const BenchmarkTraceSink& trace_;
  /// Keeps an artifact channel available through the source lifecycle when using a pipeline.
  std::unique_ptr<BenchmarkCurl::Channel> source_transport_;
  /// Shares lock custody and its allocation until results are transferred.
  std::shared_ptr<ArtifactLease> lease_;
  /// Borrows the optional scheduler for resource admission and transport.
  BenchmarkCompilePipeline* execution_ = nullptr;
  /// Borrows the pipeline storage pool when available or the separately supplied pool.
  detail::StorageReservationPool* storage_ = nullptr;
  /// Accumulates admitted results and paths until ownership passes to the caller.
  CocoAnnotationIndexes indexes_;
  /// Receives immutable split snapshots and invalidation notices.
  CocoAnnotationSplitSink split_sink_;
  /// Observes the start of input operations without deciding admission.
  CocoAnnotationInputObserver input_observer_;
  /// Tracks training then validation generations, both initially one unless overridden by the
  /// observer installation.
  std::array<std::uint64_t, 2> split_generations_{1, 1};
  /// Holds the shared download request while any selected miss awaits settlement.
  std::optional<DownloadRequest> pending_;
};
}  // namespace mmltk::backend::data::benchmark_internal
