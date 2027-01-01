#pragma once  // backend.data private implementation boundary
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "compile_resources.h"
#include "benchmark_image_input.h"
#include <array>
#include "common/types/cancellation_observation.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "benchmark_image_facts.h"

namespace mmltk::backend::data::benchmark_internal {
/// Carries resource custody through cache reuse and archive extraction.
using mmltk::backend::data::detail::CompileAllowance;
/// Describes the complete descriptor continuation needed for image acquisition.
using mmltk::backend::data::detail::CompileResources;
/// Charges one lifecycle descriptor and protects four for directory, output, archive and decoder
/// work before metadata waits for images.
[[nodiscard]] CompileResources archive_image_resources();
class BenchmarkCompilePipeline;
/// Maps a borrowed archive member name to an optional physical image ID.
using ArchiveImageIdParser = std::function<std::optional<std::uint64_t>(std::string_view)>;
/// Receives completed and total image counts for the current attempt.
using CachedImageProgress = std::function<void(std::uint64_t, std::uint64_t)>;

/// Publishes increasing physical write counts within one attempt independently of any earlier
/// retry.
class CachedImageWriteProgress {
public:
  /// Captures the starting completed count and expected additional writes for a fresh attempt.
  CachedImageWriteProgress(CachedImageProgress callback, std::uint64_t initial,
                           std::uint64_t expected);
  /// Reports each 128-write boundary and final count, suppressing older or repeated observations.
  void completed(std::uint64_t writes);

private:
  /// Receives aggregate image counts after physical write completion.
  CachedImageProgress callback_;
  /// Counts images already available before this write batch.
  std::uint64_t initial_;
  /// Counts additional writes expected in the current attempt.
  std::uint64_t expected_;
  /// Tracks the latest reported batch-local write count.
  std::uint64_t published_ = 0U;
  /// Serializes progress updates and callback delivery across completions.
  std::mutex mutex_;
};

/// Explains why a requested image was omitted from a cache selection.
struct CachedImageRejection {
  /// Identifies an omitted member of the requested ID set.
  std::uint64_t image_id = 0U;
  /// Stores the nonempty rejection diagnostic persisted in the completion proof.
  std::string reason;
};

/// Summarizes admitted cache storage and any excluded members for a source shard.
struct CachedImageDirectory {
  /// Names the originating dataset for cache reporting.
  std::string source{};
  /// Identifies the partition within that dataset.
  std::string shard{};
  /// Locates the root of the bucketed encoded image cache.
  std::filesystem::path path{};
  /// Binds cache reuse to the current upstream source generation.
  std::string identity{};
  /// Identifies the ordered available IDs when a selection digest is present.
  std::string selection_sha256{};
  /// Counts successfully available images after omissions.
  std::uint64_t image_count = 0U;
  /// Totals the encoded bytes of available images.
  std::uint64_t image_bytes = 0U;
  /// Indicates reuse of a completed group or retained inventory.
  bool cache_hit = false;
  /// Lists unavailable requested images and their diagnostics.
  std::vector<CachedImageRejection> quarantined{};
};

/// Returns the hexadecimal SHA-256 of the ordered IDs' contiguous byte representation.
[[nodiscard]] std::string cached_image_selection_digest(std::span<const std::uint64_t> image_ids);
/// Removes root and recipe completion proofs under caller-held source custody and rejects a
/// non-directory proof root.
void invalidate_cached_image_proofs(const std::filesystem::path& root);
/// Creates the root and all 256 two-digit hexadecimal image buckets.
void prepare_cached_image_directory(const std::filesystem::path& root);
/// Selects how cached group membership and optional geometry must match the request.
enum class ImageGroupPolicy : std::uint8_t {
  /// Requires the full requested image count and selection digest.
  Exact,
  /// Allows a verified subset with distinct requested IDs and reasons for every omission.
  AllowQuarantine,
  /// Also requires positive dimensions associated with each available Open Images ID.
  OpenImages
};

/// Retains verified membership evidence while borrowing the original sorted request.
struct CachedImageProof {
  /// Borrows caller-owned selected IDs for the entire proof lifetime.
  std::span<const std::uint64_t> requested;
  /// Owns the ordered survivors when at least one image is quarantined.
  std::vector<std::uint64_t> filtered;
  /// Records validated omitted IDs and reasons in ascending ID order.
  std::vector<CachedImageRejection> quarantined;
  /// Stores Open Images width and height pairs in available image order.
  std::vector<std::array<std::uint32_t, 2>> dimensions;
  /// Identifies the available sequence by hexadecimal SHA-256.
  std::string digest;
  /// Reports the manifest's retained encoded byte total.
  std::uint64_t image_bytes = 0;

  /// Borrows the original selection or the filtered survivor array when omissions exist.
  [[nodiscard]] std::span<const std::uint64_t> available() const noexcept {
    return quarantined.empty() ? requested : std::span<const std::uint64_t>(filtered);
  }
};

/// Checks completion evidence against borrowed sorted IDs, returning empty for a miss and
/// propagating cancellation and cache failures.
[[nodiscard]] std::optional<CachedImageProof> read_cached_image_group(
    const std::filesystem::path& root, const std::filesystem::path& completion_path,
    std::string_view identity, std::span<const std::uint64_t> requested, ImageGroupPolicy policy,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const BenchmarkTraceSink& trace = {});

/// Supplies the available image order and geometry owner for an Open Images proof.
struct OpenImagesGroupGeometry {
  /// Borrows ordered available IDs through completion serialization.
  std::span<const std::uint64_t> available;
  /// Borrows the pipeline holding source pixel dimensions for those IDs.
  BenchmarkCompilePipeline& execution;
};

/// Atomically writes selection and omission evidence and returns the available digest, rejecting
/// missing required Open Images dimensions.
std::string complete_cached_image_group(
    const std::filesystem::path& root, const std::filesystem::path& completion_path,
    std::string_view identity, std::span<const std::uint64_t> expected_image_ids,
    std::uint64_t image_bytes, mmltk::common::concurrency::CancellationObservation cancellation,
    const BenchmarkTraceSink& trace = {}, std::span<const CachedImageRejection> quarantined = {},
    detail::StorageReservationPool* storage = nullptr,
    std::optional<OpenImagesGroupGeometry> geometry = {});

/// Collects source identity, selected membership and resource controls for one archive extraction.
struct ArchiveExtractionRequest {
  /// Locates the input archive used to fill individual cache misses.
  std::filesystem::path archive_path;
  /// Requires a nonempty upstream identity for completion proof validation.
  std::string source_identity;
  /// Selects the destination root for bucketed JPEG cache paths.
  std::filesystem::path output_root;
  /// Names the required source dataset in the returned cache summary.
  std::string source;
  /// Names the required archive partition in the returned summary.
  std::string shard;
  /// Borrows a nonempty strictly increasing sequence of IDs through extraction.
  std::span<const std::uint64_t> selected_image_ids;
  /// Requires a resolver for identifying selected members from archive paths.
  ArchiveImageIdParser image_id_parser;
  /// Observes cancellation during cache admission, scanning, writing and settlement.
  mmltk::common::concurrency::CancellationObservation cancel_requested = {};
  /// Receives image completion counts as the selected set is processed.
  CachedImageProgress progress = {};
  /// Checks encoded content and returns a header, defaulting to the benchmark decoder.
  CachedImageValidator validator = {};
  /// Receives optional cache, archive and publication diagnostics.
  BenchmarkTraceSink trace = {};
  /// Allows missing or unusable selected members to be recorded as omissions where supported.
  bool quarantine_unavailable = false;
  /// Requests archive decompression parallelism, defaulting to one worker.
  std::size_t decompression_workers = 1U;
  /// Receives borrowed phase descriptions during cache inspection and publication.
  std::function<void(std::string_view)> activity = {};
  /// Overrides the default completion JSON location under the output root.
  std::filesystem::path completion_path = {};
  /// Receives admitted or newly published image facts and may run on a completion thread.
  CachedImageReadySink image_ready = {};
  /// Borrows optional scheduling and file services through the final publication drain.
  BenchmarkCompilePipeline* execution = nullptr;
  /// Borrows the optional storage budget for JPEG and completion writes.
  detail::StorageReservationPool* storage = nullptr;
  /// Carries protected source capacity into archive reads and image publication.
  CompileAllowance parent_allowance{};
  /// Permits pooled byte retention when feasible, with synchronous repair using immutable file
  /// input after source release.
  bool retain_encoded = true;
};

/// Reuses or extracts a sorted unique image selection and seals the available set, rejecting
/// missing required members or conflicting archive identities.
[[nodiscard]] CachedImageDirectory extract_selected_archive_images(
    ArchiveExtractionRequest request);
}  // namespace mmltk::backend::data::benchmark_internal
