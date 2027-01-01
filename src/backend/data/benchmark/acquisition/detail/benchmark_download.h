#pragma once  // backend.data private implementation boundary
#include "backend/data/benchmark/pipeline/detail/benchmark_trace.h"
#include "backend/data/storage/storage_reservation.h"
#include "backend/data/compiler/execution/detail/compile_resources.h"
#include "common/types/cancellation_observation.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <exception>
#include <optional>
#include <string>
#include <vector>
#include "benchmark_cache.h"
#include "backend/data/compiler/dataset_compile_progress.h"
#include "backend/data/benchmark/detail/benchmark_catalog.h"
#include <string_view>
#include <stdexcept>

namespace mmltk::backend::data::benchmark_internal {
/// Carries parent resource accounting into artifact acquisition.
using mmltk::backend::data::detail::CompileAllowance;
class BenchmarkCompilePipeline;

/// Marks remote unavailability or rejected content eligible for optional omission while local
/// failures and cancellation propagate separately.
class BenchmarkDownloadUnavailable final : public std::runtime_error {
public:
  /// Preserves the remote refusal or retry exhaustion diagnostic.
  using std::runtime_error::runtime_error;
};

/// Defaults each request to five attempts.
inline constexpr std::uint32_t kMaximumAttempts = 5U;
/// Distinguishes transfer progress from inspection of cached or newly downloaded data.
enum class DownloadProgressPhase : std::uint8_t {
  /// Reports payload delivery and cache reuse.
  kDownloading,
  /// Identifies verification of an existing artifact.
  kVerifyingCachedArtifact,
  /// Identifies verification following a transfer.
  kVerifyingDownloadedArtifact,
};

/// Combines cache identity, remote constraints and retry policy for one artifact.
struct DownloadRequest {
  /// Names the artifact in progress and diagnostics.
  std::string artifact_id;
  /// Provides the remote target and a component of cache identity.
  std::string url;
  /// Names the completed file and anchors partial and metadata paths.
  std::filesystem::path destination;
  /// Selects exclusive cache ownership and must be unique within a batch.
  std::filesystem::path lock_path;
  /// Exact expected payload bytes, with zero permitting an unknown positive length.
  std::uint64_t expected_size = 0U;
  /// Carries an optional hexadecimal catalog digest for failure verification.
  std::optional<std::string> expected_sha256{};
  /// Positive attempt limit for ordinary requests, identity probes and individual segments.
  std::uint32_t maximum_attempts = kMaximumAttempts;
  /// Indicates the acquiring owner invalidated an earlier generation.
  bool redownload = false;
  /// Attributes progress to the originating dataset.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
  /// Supplies estimated storage bytes when a catalog or HTTP length is unavailable.
  std::uint64_t storage_estimate = 0;
};

/// Reports per-artifact byte counts and acquisition context.
struct DownloadProgress {
  /// Correlates the update with its request.
  std::string artifact_id;
  /// Separates completed, total and retained bytes with attempt and reuse evidence.
  BenchmarkTransferProgress transfer{};
  /// Selects transfer or verification reporting.
  DownloadProgressPhase phase = DownloadProgressPhase::kDownloading;
  /// Identifies work replacing a discarded generation.
  bool redownload = false;
  /// Groups progress by dataset owner.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
};

/// Describes a completed or reused artifact and the evidence available for later validation.
struct DownloadResult {
  /// Names the acquired file, empty for a handled unavailable request.
  std::filesystem::path path{};
  /// Length of the accepted artifact in bytes.
  std::uint64_t size = 0U;
  /// Hashes URL, size and HTTP validators independently of payload digest verification.
  std::string identity{};

  /// Memoizes one failed generation's diagnostic digest attempt.
  struct FailureDigest {
    /// Holds the computed hexadecimal file digest on success.
    std::string sha256;
    /// Preserves the original read failure for subsequent required verification.
    std::exception_ptr error;
  };

  /// Populated only on failure inspection while the source owner retains this generation.
  std::optional<FailureDigest> failure_digest{};
  /// Records the effective entity tag when supplied.
  std::string etag{};
  /// Records the effective HTTP modification date when supplied.
  std::string last_modified{};
  /// Highest attempt count reported for the completed acquisition.
  std::uint32_t attempts = 0U;
  /// Indicates previously written bytes contributed to the completed transfer.
  bool resumed = false;
  /// Marks an accepted local file including preseeded input.
  bool cache_hit = false;
};

/// Computes the file digest once and borrows the cached string, rethrowing any original failure on
/// later calls.
[[nodiscard]] const std::string& download_failure_sha256(
    DownloadResult&, mmltk::common::concurrency::CancellationObservation = {});

/// Borrows a failed generation through digest checks and tracing, returning true only for a
/// required match and propagating required verification errors.
template <class Reason, class WithDownload>
[[nodiscard]] bool failed_download_matches(
    const CatalogArtifact& artifact, Reason reason,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const BenchmarkTraceSink& trace, WithDownload with_download,
    const std::filesystem::path* physical_source = nullptr) {
  constexpr std::string_view event = "benchmark.download.failure_sha256";
  const bool has_digest = !artifact.expected_sha256.empty();
  const bool required =
      has_digest && (!physical_source || std::filesystem::is_regular_file(*physical_source));
  if (!required && !trace.accepts(event))
    return false;
  try {
    return with_download([&](DownloadResult& download) {
      const auto& digest = download_failure_sha256(download, cancellation);
      const bool matches = has_digest && digest == artifact.expected_sha256;
      MMLTK_BENCHMARK_TRACE(trace, event, {"artifact", artifact.artifact_id}, {"sha256", digest},
                            {"matches_expected", matches}, {"reason", reason()});
      return required && matches;
    });
  } catch (...) {
    if (required)
      throw;
    throw_if_benchmark_cancelled(cancellation);
    return false;
  }
}

/// Best-effort digest tracing for a failed regular file, preserving cancellation.
void trace_download_failure(const DownloadRequest&, std::string_view reason,
                            mmltk::common::concurrency::CancellationObservation,
                            const BenchmarkTraceSink&);
/// Derives a source download path, artifact lock and expected evidence from the catalog.
[[nodiscard]] DownloadRequest make_download_request(const BenchmarkCacheLayout&, std::string_view,
                                                    const CatalogArtifact&);

/// Transfers a durable result with its original request position.
struct DownloadReady {
  /// Zero-based index into the submitted batch.
  std::size_t request_index = 0;
  /// Owns a copy of the completed artifact facts.
  DownloadResult artifact;
};

/// Receives results by value after lock release and should enqueue promptly because progress and
/// readiness share a notification lock.
using DownloadReadySink = std::function<void(DownloadReady)>;
/// Receives a borrowed remote rejection and request index after unlock, potentially concurrently.
using DownloadUnavailableSink =
    std::function<void(std::size_t, const BenchmarkDownloadUnavailable&)>;
/// Borrows one progress snapshot during synchronous delivery.
using DownloadProgressSink = std::function<void(const DownloadProgress&)>;
/// Probes without transfer or repair and returns empty for contention, absent data or stale
/// completion evidence.
[[nodiscard]] std::optional<DownloadResult> try_cached_download(
    const DownloadRequest&, mmltk::common::concurrency::CancellationObservation = {},
    const BenchmarkTraceSink& = {}, BenchmarkCompilePipeline* = nullptr,
    const CompileAllowance& parent = {}, const DownloadProgressSink& = {});
/// Returns input-ordered results for complete requests with distinct lock paths and positive
/// concurrency, allowing per-source handling of remote refusals.
[[nodiscard]] std::vector<DownloadResult> download_artifacts(
    const std::vector<DownloadRequest>& requests, std::size_t maximum_concurrency,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const DownloadProgressSink& progress = {}, const BenchmarkTraceSink& trace = {},
    const DownloadReadySink& ready = {}, BenchmarkCompilePipeline* execution = nullptr,
    const CompileAllowance& parent = {}, detail::StorageReservationPool* storage = nullptr,
    const DownloadUnavailableSink& unavailable = {});
/// Exclusively removes complete and partial files and their metadata, checking cancellation between
/// entries and syncing changed directories.
void invalidate_download_artifact(
    const DownloadRequest& request,
    mmltk::common::concurrency::CancellationObservation cancel_requested = {},
    const BenchmarkTraceSink& trace = {}, BenchmarkCompilePipeline* execution = nullptr,
    const CompileAllowance& parent = {});
}  // namespace mmltk::backend::data::benchmark_internal
