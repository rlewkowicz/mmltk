#include "detail/benchmark_cache.h"
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "detail/benchmark_storage.h"
#include <curl/curl.h>
#include "pch_linux.h"
#include "pch_std.h"
#include <list>
#include <queue>
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include "common/types/string_utils.h"
// CLEANUP-IGNORE: This download unit names its boundary-specific imports and private headers.
#include "detail/benchmark_curl.h"
#include "detail/benchmark_download.h"
#include "pipeline/detail/benchmark_pipeline.h"
/// Identifies resource changes relevant to pending downloads.
using mmltk::backend::data::detail::CompileChange;

namespace mmltk::backend::data::benchmark_internal {
/// Keeps source and request capacity charged through transfer settlement.
using mmltk::backend::data::detail::CompileAllowance;
/// Expresses physical download workspace and descriptor demand.
using mmltk::backend::data::detail::CompileResources;

const std::string& download_failure_sha256(
    DownloadResult& artifact, mmltk::common::concurrency::CancellationObservation cancellation) {
  if (!artifact.failure_digest) {
    auto& memo = artifact.failure_digest.emplace();
    try {
      memo.sha256 = mmltk::common::io::sha256_hex(
          mmltk::common::io::sha256_file(artifact.path, [&] { return cancellation.requested(); }));
    } catch (...) {
      memo.error = std::current_exception();
    }
  }
  const auto& memo = *artifact.failure_digest;
  if (memo.error)
    std::rethrow_exception(memo.error);
  return memo.sha256;
}

void trace_download_failure(const DownloadRequest& request, std::string_view reason,
                            mmltk::common::concurrency::CancellationObservation cancellation,
                            const BenchmarkTraceSink& trace) {
  if (!trace.accepts("benchmark.download.failure_sha256"))
    return;
  try {
    if (std::filesystem::is_regular_file(request.destination)) {
      const auto digest = mmltk::common::io::sha256_hex(mmltk::common::io::sha256_file(
          request.destination, [&] { return cancellation.requested(); }));
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.failure_sha256",
                            {"artifact", request.artifact_id}, {"sha256", digest},
                            {"reason", reason});
    }
  } catch (...) {
    throw_if_benchmark_cancelled(cancellation);
  }
}

[[nodiscard]] DownloadRequest make_download_request(const BenchmarkCacheLayout& cache,
                                                    const std::string_view source,
                                                    const CatalogArtifact& artifact) {
  DownloadRequest request;
  request.artifact_id = artifact.artifact_id;
  request.source = artifact.source;
  request.url = artifact.url;
  request.destination = cache.source_downloads(source) / artifact.filename;
  request.lock_path = cache.locks / (artifact.artifact_id + ".lock");
  request.expected_size = artifact.expected_size;
  if (!artifact.expected_sha256.empty()) {
    request.expected_sha256 = artifact.expected_sha256;
  }
  request.maximum_attempts = kMaximumAttempts;
  return request;
}

/// Attaches filesystem context to failed partial-file operations.
using mmltk::common::io::errno_error;
/// Owns partial download descriptors during positional writes.
using mmltk::common::io::ScopedFd;
/// Persists the destination directory after artifact rename.
using mmltk::common::io::sync_parent_directory;
/// Rejects overflow in combined transfer byte counts.
using mmltk::common::math::checked_add;
/// Checks conversions of offsets, sizes and segment counts.
using mmltk::common::math::checked_cast;
/// Checks scaled resource requirements for overflow.
using mmltk::common::math::checked_multiply;
/// Removes surrounding whitespace from HTTP validators and ranges.
using mmltk::common::types::trim_http_field_value;

namespace {
/// Measures retry deadlines and progress intervals monotonically.
using Clock = std::chrono::steady_clock;

/// Waits until the retry deadline, checking cancellation at least every 250 milliseconds during
/// ordinary waits.
template <class Transfer>
void wait_download_retry(CurlMultiTransfers<Transfer>& active, Clock::time_point deadline,
                         mmltk::common::concurrency::CancellationObservation cancellation) {
  while (Clock::now() < deadline) {
    throw_if_benchmark_cancelled(cancellation);
    active.wait_until(std::min(deadline, Clock::now() + std::chrono::milliseconds{250}));
  }
}

/// Emits optional byte totals, retention and attempt evidence for one artifact.
void trace_transfer_progress(const BenchmarkTraceSink& trace, const DownloadRequest& request,
                             const std::uint64_t completed, const std::uint64_t total,
                             const std::uint32_t attempt, const bool resumed,
                             const std::uint64_t retained, const std::uint64_t durable,
                             const bool redownload) {
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.progress", {"artifact", request.artifact_id},
                        {"completed_bytes", completed}, {"total_bytes", total},
                        {"attempt", attempt}, {"resumed", resumed}, {"cache_hit", false},
                        {"retained_bytes", retained}, {"durable_bytes", durable},
                        {"redownload", redownload});
}

/// Shares process-wide transport initialization across download engines.
class CurlGlobal {
public:
  /// Reports a failed initial libcurl setup with download context.
  static void initialize() { ensure_curl_global_initialized("cannot initialize libcurl: "); }
};

/// Appends .download.json for the completed HTTP identity record.
[[nodiscard]] std::filesystem::path complete_metadata_path(const DownloadRequest& request) {
  return request.destination.string() + ".download.json";
}

/// Appends .part for resumable payload storage.
[[nodiscard]] std::filesystem::path partial_path(const DownloadRequest& request) {
  return request.destination.string() + ".part";
}

/// Appends .part.json for the current resume checkpoint.
[[nodiscard]] std::filesystem::path partial_metadata_path(const DownloadRequest& request) {
  return request.destination.string() + ".part.json";
}

/// Returns regular file bytes or zero for unavailable status, symlinks and other file types.
[[nodiscard]] std::uint64_t regular_file_size(const std::filesystem::path& path) {
  std::error_code error;
  const std::filesystem::file_status status = std::filesystem::symlink_status(path, error);
  if (error || !std::filesystem::is_regular_file(status)) {
    return 0U;
  }
  return std::filesystem::file_size(path);
}

/// Hashes the URL, byte size and HTTP validators to identify the transfer generation.
[[nodiscard]] std::string artifact_identity(const DownloadRequest& request,
                                            const std::uint64_t size, const std::string_view etag,
                                            const std::string_view last_modified) {
  std::string material;
  material.reserve(request.url.size() + etag.size() + last_modified.size() + 64U);
  material.append(request.url);
  material.push_back('\n');
  material.append(std::to_string(size));
  material.push_back('\n');
  material.append(etag);
  material.push_back('\n');
  material.append(last_modified);
  return mmltk::common::io::sha256_text_hex(material);
}

/// Adds unsigned byte counts with a caller-provided overflow diagnostic.
[[nodiscard]] std::uint64_t checked_u64_add(const std::uint64_t left, const std::uint64_t right,
                                            const char* context) {
  return checked_add(left, right, context);
}

/// Writes all bytes at an absolute position, retrying interruptions and short writes and rejecting
/// zero progress.
void write_all_at(const int descriptor, const std::uint8_t* source, const std::size_t bytes,
                  const std::uint64_t offset, const char* offset_context, const char* write_context,
                  const char* progress_context) {
  std::size_t written = 0U;
  while (written < bytes) {
    const std::uint64_t write_at = checked_u64_add(offset, written, offset_context);
    const ssize_t result = ::pwrite(descriptor, source + written, bytes - written,
                                    checked_cast<off_t>(write_at, offset_context));
    if (result < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw errno_error(write_context);
    }
    if (result == 0) {
      throw std::runtime_error(progress_context);
    }
    written += static_cast<std::size_t>(result);
  }
}

/// Groups transfer-specific diagnostics for shared positional writes.
struct DownloadWriteContext {
  /// Identifies an unrepresentable destination offset.
  const char* offset_overflow = nullptr;
  /// Describes a failed positional write.
  const char* write_failure = nullptr;
  /// Explains a write that consumed no bytes.
  const char* no_progress = nullptr;
  /// Identifies overflow while advancing the logical cursor.
  const char* size_overflow = nullptr;
};

/// Writes a complete response chunk and advances the checked byte offset.
void append_transfer_bytes(std::uint64_t* write_offset, const DownloadWriteContext& context,
                           const int descriptor, const char* data, const std::size_t bytes) {
  write_all_at(descriptor, reinterpret_cast<const std::uint8_t*>(data), bytes, *write_offset,
               context.offset_overflow, context.write_failure, context.no_progress);
  *write_offset = checked_u64_add(*write_offset, bytes, context.size_overflow);
}

/// Requires a nonzero length matching any declared catalog size.
[[nodiscard]] bool valid_artifact_size(const DownloadRequest& request,
                                       std::uint64_t size) noexcept {
  return size && (!request.expected_size || request.expected_size == size);
}

/// Combines the destination, computed HTTP identity, validators and acquisition outcome.
[[nodiscard]] DownloadResult download_result(const DownloadRequest& request, std::uint64_t size,
                                             const std::string& etag,
                                             const std::string& last_modified,
                                             std::uint32_t attempts, bool resumed, bool cache_hit) {
  return {.path = request.destination,
          .size = size,
          .identity = artifact_identity(request, size, etag, last_modified),
          .etag = etag,
          .last_modified = last_modified,
          .attempts = attempts,
          .resumed = resumed,
          .cache_hit = cache_hit};
}

/// Builds the common schema, URL and validator fields for checkpoint and completion records.
[[nodiscard]] nlohmann::json http_metadata(const DownloadRequest& request, const std::string& etag,
                                           const std::string& last_modified) {
  return {{"schema_version", kBenchmarkCacheSchemaVersion},
          {"url", request.url},
          {"etag", etag},
          {"last_modified", last_modified}};
}

/// Accepts a size-compatible preseed or matching HTTP metadata, leaving content verification to the
/// source and propagating metadata I/O and capacity failures.
[[nodiscard]] std::optional<DownloadResult> validate_complete_artifact(
    const DownloadRequest& request,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const DownloadProgressSink& progress, const BenchmarkTraceSink& trace) {
  const std::uint64_t size = regular_file_size(request.destination);
  if (!valid_artifact_size(request, size))
    return std::nullopt;
  bool has_completion_metadata = false;
  std::string metadata_identity;
  std::string etag;
  std::string last_modified;
  std::uint32_t attempts = 0U;
  const std::filesystem::path metadata_path = complete_metadata_path(request);
  if (std::filesystem::exists(metadata_path)) {
    has_completion_metadata = true;
    try {
      const nlohmann::json metadata = read_json_file(metadata_path);
      if (metadata.value("schema_version", 0U) != kBenchmarkCacheSchemaVersion ||
          metadata.value("complete", false) == false ||
          metadata.value("url", std::string{}) != request.url ||
          metadata.value("size", 0ULL) != size) {
        return std::nullopt;
      }
      metadata_identity = metadata.value("identity", std::string{});
      etag = metadata.value("etag", std::string{});
      last_modified = metadata.value("last_modified", std::string{});
      attempts = metadata.value("attempts", 0U);
    } catch (const std::exception& error) {
      if (is_benchmark_cache_failure(error))
        throw;
      return std::nullopt;
    }
  }
  throw_if_benchmark_cancelled(cancel_requested);
  auto result = download_result(request, size, etag, last_modified, attempts, false, true);
  if (has_completion_metadata &&
      (metadata_identity.empty() || metadata_identity != result.identity)) {
    return std::nullopt;
  }
  if (progress)
    progress({request.artifact_id,
              {size, size, 0, attempts, true, false},
              DownloadProgressPhase::kDownloading,
              request.redownload,
              request.source});
  MMLTK_BENCHMARK_TRACE(
      trace,
      has_completion_metadata ? "benchmark.download.cache_hit" : "benchmark.download.preseeded",
      {"artifact", request.artifact_id}, {"bytes", size},
      {"integrity",
       has_completion_metadata ? "atomic_http_identity" : "pending_structural_validation"});
  return result;
}

/// Removes the payload and completion record, propagating filesystem failures.
void remove_invalid_complete_artifact(const DownloadRequest& request) {
  std::error_code error;
  std::filesystem::remove(request.destination, error);
  if (error) {
    throw std::filesystem::filesystem_error("cannot remove invalid benchmark download",
                                            request.destination, error);
  }
  error.clear();
  std::filesystem::remove(complete_metadata_path(request), error);
  if (error) {
    throw std::filesystem::filesystem_error("cannot remove invalid benchmark download metadata",
                                            complete_metadata_path(request), error);
  }
}

/// Compares a header prefix without regard to letter case.
[[nodiscard]] bool starts_with_case_insensitive(const std::string_view value,
                                                const std::string_view prefix) noexcept {
  if (value.size() < prefix.size()) {
    return false;
  }
  for (std::size_t index = 0U; index < prefix.size(); ++index) {
    const char left = static_cast<char>(std::tolower(static_cast<unsigned char>(value[index])));
    const char right = static_cast<char>(std::tolower(static_cast<unsigned char>(prefix[index])));
    if (left != right) {
      return false;
    }
  }
  return true;
}

/// Represents a validated HTTP byte interval or unsatisfied request.
struct ParsedContentRange {
  /// First included byte, numbered from zero.
  std::uint64_t start = 0U;
  /// Last included byte of a satisfied range.
  std::uint64_t end = 0U;
  /// Positive total artifact length in bytes.
  std::uint64_t total = 0U;
  /// Marks a wildcard interval carrying only the resource size.
  bool unsatisfied = false;
};

/// Borrows both sides of the first delimiter or returns empty if absent.
[[nodiscard]] std::optional<std::pair<std::string_view, std::string_view>> split_range_field(
    const std::string_view value, const char delimiter) {
  const auto position = value.find(delimiter);
  if (position == std::string_view::npos)
    return std::nullopt;
  return std::pair{value.substr(0U, position), value.substr(position + 1U)};
}

/// Parses bytes with a positive total and rejects malformed or out-of-bounds intervals.
[[nodiscard]] std::optional<ParsedContentRange> parse_content_range(std::string_view header) {
  constexpr std::string_view kPrefix = "bytes ";
  header = trim_http_field_value(header);
  if (!starts_with_case_insensitive(header, kPrefix)) {
    return std::nullopt;
  }
  header.remove_prefix(kPrefix.size());
  const auto slash = split_range_field(header, '/');
  if (!slash)
    return std::nullopt;
  const auto [range, total_text] = *slash;
  ParsedContentRange parsed;
  const auto total =
      std::from_chars(total_text.data(), total_text.data() + total_text.size(), parsed.total);
  if (total.ec != std::errc{} || total.ptr != total_text.data() + total_text.size() ||
      parsed.total == 0U) {
    return std::nullopt;
  }
  if (range == "*") {
    parsed.unsatisfied = true;
    return parsed;
  }
  const auto dash = split_range_field(range, '-');
  if (!dash)
    return std::nullopt;
  const auto [start_text, end_text] = *dash;
  const auto start =
      std::from_chars(start_text.data(), start_text.data() + start_text.size(), parsed.start);
  const auto end = std::from_chars(end_text.data(), end_text.data() + end_text.size(), parsed.end);
  if (start.ec != std::errc{} || start.ptr != start_text.data() + start_text.size() ||
      end.ec != std::errc{} || end.ptr != end_text.data() + end_text.size() ||
      parsed.end < parsed.start || parsed.end >= parsed.total) {
    return std::nullopt;
  }
  return parsed;
}
/// Classifies each response line for transfer-specific validation.
enum class HttpHeaderKind : std::uint8_t {
  /// Begins a new response and clears prior validators.
  kStatusLine,
  /// Supplies the entity tag for subsequent identity checks.
  kETag,
  /// Supplies the server modification timestamp.
  kLastModified,
  /// Carries the served or rejected byte interval.
  kContentRange,
  /// Leaves unrelated lines and block terminators to the consumer.
  kOther,
};

/// Accumulates validators and range facts for the latest HTTP response.
struct HttpResponseHeaderFields {
  /// Stores the status parsed from the most recent response line.
  long response_code = 0L;
  /// Holds a parsed byte interval when valid.
  std::optional<ParsedContentRange> range;
  /// Retains the trimmed entity tag for this response.
  std::string etag;
  /// Retains the trimmed modification date for this response.
  std::string last_modified;

  /// Resets state on a status line and classifies each subsequent header.
  HttpHeaderKind apply(const std::string_view header) {
    if (starts_with_case_insensitive(header, "HTTP/")) {
      const std::size_t separator = header.find(' ');
      response_code = 0L;
      if (separator != std::string_view::npos) {
        const char* begin = header.data() + separator + 1U;
        (void)std::from_chars(begin, header.data() + header.size(), response_code);
      }
      range.reset();
      etag.clear();
      last_modified.clear();
      return HttpHeaderKind::kStatusLine;
    }
    if (starts_with_case_insensitive(header, "ETag:")) {
      etag = trim_http_field_value(header.substr(5U));
      return HttpHeaderKind::kETag;
    }
    if (starts_with_case_insensitive(header, "Last-Modified:")) {
      last_modified = trim_http_field_value(header.substr(14U));
      return HttpHeaderKind::kLastModified;
    }
    if (starts_with_case_insensitive(header, "Content-Range:")) {
      range = parse_content_range(header.substr(14U));
      return HttpHeaderKind::kContentRange;
    }
    return HttpHeaderKind::kOther;
  }
};

/// Recognizes an empty LF or CRLF line ending a header block.
[[nodiscard]] bool is_header_block_terminator(const std::string_view header) noexcept {
  return header == "\r\n" || header == "\n";
}

/// Distinguishes a completed payload of unacceptable size from a local write failure.
class DownloadVerificationError final : public std::runtime_error {
public:
  /// Carries the failed verification diagnostic.
  using std::runtime_error::runtime_error;
};

/// Reserves filesystem growth and leaves resumable checkpoints intact during unwinding unless
/// explicitly discarded.
struct DownloadStorage {
  /// Borrows the artifact identity and destination through storage operations.
  const DownloadRequest& request;
  /// Coordinates reservation accounting with the shared destination pool.
  detail::StorageReservationPool filesystem;
  /// Covers download growth and replacement of existing data.
  detail::StorageReservationPool::Reservation growth;

  /// Reserves the larger of the expected byte count and source estimate.
  DownloadStorage(const DownloadRequest& input, detail::StorageReservationPool& shared,
                  const BenchmarkTraceSink& trace)
      : request(input),
        filesystem(request.destination, storage_observer(trace), &shared),
        growth(reserve_download(filesystem, request.destination,
                                std::max(request.expected_size, request.storage_estimate),
                                "benchmark download and replacement")) {}

  /// Atomically records HTTP validators and retained byte count.
  void checkpoint(const std::string& etag, const std::string& last_modified, std::uint64_t bytes,
                  mmltk::common::concurrency::CancellationObservation cancellation) {
    auto document = http_metadata(request, etag, last_modified);
    document["bytes"] = bytes;
    write_json_atomically(partial_metadata_path(request), document, cancellation, &filesystem);
  }

  /// Withdraws allocation, optionally closes the partial file and removes payload and checkpoint,
  /// throwing on removal errors only with a supplied context.
  bool discard(const char* context, ScopedFd* partial = nullptr) {
    growth.withdraw_allocation();
    if (partial)
      partial->reset();
    bool removed = false;
    for (const auto& path : {partial_path(request), partial_metadata_path(request)}) {
      std::error_code error;
      removed = std::filesystem::remove(path, error) || removed;
      if (error && context)
        throw std::filesystem::filesystem_error(context, path, error);
    }
    return removed;
  }

  /// Syncs and renames the partial payload before recording completion, relying on segmented
  /// callers to prove exact byte coverage independently.
  [[nodiscard]] DownloadResult complete(
      ScopedFd& partial, mmltk::common::concurrency::CancellationObservation cancellation,
      const std::string& etag, const std::string& last_modified, std::uint32_t attempts,
      bool resumed, std::optional<std::size_t> segments = {}) {
    const auto path = partial_path(request);
    if (::fdatasync(partial.get()) != 0)
      throw errno_error(segments ? "cannot flush segmented benchmark download"
                                 : "cannot flush benchmark partial download",
                        path.string());
    growth.reconcile(partial.get());
    partial.reset();
    // A segmented caller proves exact coverage independently of the preallocated length.
    const auto size = segments ? request.expected_size : regular_file_size(path);
    if (!valid_artifact_size(request, size))
      throw DownloadVerificationError("benchmark download size does not match its catalog");
    throw_if_benchmark_cancelled(cancellation);
    auto result = download_result(request, size, etag, last_modified, attempts, resumed, false);
    throw_if_benchmark_cancelled(cancellation);
    std::filesystem::rename(path, request.destination);
    reconcile_download(growth, request.destination);
    sync_parent_directory(request.destination);
    auto document = http_metadata(request, result.etag, result.last_modified);
    document["complete"] = true;
    document["size"] = result.size;
    document["identity"] = result.identity;
    document["integrity_mode"] = "http_identity_size";
    document["attempts"] = result.attempts;
    if (segments)
      document["segments"] = *segments;
    write_json_atomically(complete_metadata_path(request), document, cancellation, &filesystem);
    std::error_code error;
    std::filesystem::remove(partial_metadata_path(request), error);
    if (segments && error)
      throw std::filesystem::filesystem_error("cannot remove segmented download metadata",
                                              partial_metadata_path(request), error);
    return result;
  }
};

/// Binds callbacks and borrowed diagnostics to a stable transfer owner.
template <class Owner>
[[nodiscard]] CurlTransferSetup download_transfer_setup(
    Owner& owner,
    curl_xferinfo_callback progress = &curl_cancel_progress_callback<Owner>) noexcept {
  return {.url = owner.request.url.c_str(),
          .error_buffer = owner.error_buffer.data(),
          .owner = &owner,
          .write_callback = &Owner::write_callback,
          .header_callback = &curl_run_header_callback<Owner>,
          .progress_callback = progress};
}

/// Owns one ordinary HTTP attempt and its resumable file state.
struct Transfer {
  /// Borrows destination reservations across callbacks and checkpoint updates.
  DownloadStorage& storage;
  /// Distinguishes ordinary download write failures from segmented failures.
  static constexpr DownloadWriteContext kWriteContext{
    .offset_overflow = "partial write offset overflow",
    .write_failure = "cannot write benchmark partial download",
    .no_progress = "benchmark partial download write made no progress",
    .size_overflow = "partial download size overflow",
  };
  /// Borrows the immutable catalog and destination facts for this attempt.
  const DownloadRequest& request;
  /// Receives byte and retry observations during transfer.
  DownloadProgressSink progress;
  /// Selects optional acquisition diagnostics.
  BenchmarkTraceSink trace;
  /// Lets callbacks stop promptly without propagating exceptions through libcurl.
  mmltk::common::concurrency::CancellationObservation cancel_requested = {};
  /// Keeps the request handle alive through callback detachment.
  CurlEasy easy;
  /// Retains the optional If-Range header during the request.
  CurlHeaders headers;
  /// Owns the descriptor receiving response body bytes.
  ScopedFd partial;
  /// Records the original requested start even after a full response restarts writing.
  std::uint64_t requested_resume_offset = 0U;
  /// Counts prefix bytes retained for the current response.
  std::uint64_t resume_offset = 0U;
  /// Absolute file byte position for the next accepted chunk.
  std::uint64_t write_offset = 0U;
  /// Tracks the complete artifact length reported by Content-Range.
  std::uint64_t response_total = 0U;
  /// Identifies this one-based download attempt.
  std::uint32_t attempt = 0U;
  /// Marks a full response that replaced a requested continuation.
  bool response_restarted = false;
  /// Records whether this attempt initially requested an existing prefix.
  bool resumed = false;
  /// Gates body writes until the response block passes range checks.
  bool response_headers_valid = false;
  /// Marks response-content refusals eligible for another attempt.
  bool callback_retryable = false;
  /// Stores exceptions raised inside C callbacks for later classification.
  std::exception_ptr callback_error;
  /// Tracks response status and validators across redirects.
  HttpResponseHeaderFields http;
  /// Supplies the checkpoint entity tag for conditional requests.
  std::string resume_etag;
  /// Supplies the checkpoint modification date when no tag is available.
  std::string resume_last_modified;
  /// Backs libcurl diagnostics through completion.
  std::array<char, CURL_ERROR_SIZE> error_buffer{};
  /// Marks a replacement following invalidation or a full restart.
  bool redownload = false;
  /// Throttles optional observation delivery on the monotonic clock.
  Clock::time_point last_progress{};
  /// Suppresses repeated completion reports for the same byte count.
  curl_off_t last_reported_download_now = -1;

  /// Prepares checkpoint state and configures a request borrowing the supplied storage.
  Transfer(const DownloadRequest& request_value, DownloadProgressSink progress_value,
           BenchmarkTraceSink trace_value,
           mmltk::common::concurrency::CancellationObservation cancel,
           const std::uint32_t attempt_value, const bool redownload_value,
           DownloadStorage& destination, std::optional<nlohmann::json> observed_metadata)
      : storage(destination),
        request(request_value),
        progress(std::move(progress_value)),
        trace(std::move(trace_value)),
        cancel_requested(cancel),
        attempt(attempt_value),
        redownload(request_value.redownload || redownload_value) {
    prepare_partial(std::move(observed_metadata));
    prepare_easy();
  }

  /// Uses the actual file size for compatible validator-backed prefixes, discarding mismatched
  /// checkpoints and truncating oversized or unvalidated data.
  void prepare_partial(std::optional<nlohmann::json> observed_metadata) {
    (void)mmltk::common::io::ensure_parent_directory(request.destination);
    const std::filesystem::path part_path = partial_path(request);
    bool metadata_matches = false;
    const std::filesystem::path metadata_path = partial_metadata_path(request);
    if (observed_metadata || std::filesystem::exists(metadata_path)) {
      try {
        const nlohmann::json metadata =
            observed_metadata ? std::move(*observed_metadata) : read_json_file(metadata_path);
        metadata_matches = metadata.value("schema_version", 0U) == kBenchmarkCacheSchemaVersion &&
                           metadata.value("url", std::string{}) == request.url &&
                           metadata.value("mode", std::string{}) != "segmented";
        resume_etag = metadata.value("etag", std::string{});
        resume_last_modified = metadata.value("last_modified", std::string{});
      } catch (const std::exception& error) {
        if (is_benchmark_cache_failure(error))
          throw;
        metadata_matches = false;
      }
    }
    if (!metadata_matches) {
      storage.discard(nullptr);
      resume_etag.clear();
      resume_last_modified.clear();
    }
    const int descriptor =
        ::open(part_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (descriptor < 0) {
      throw errno_error("cannot open benchmark partial download", part_path.string());
    }
    partial = ScopedFd(descriptor);
    struct stat status{};
    if (::fstat(descriptor, &status) != 0) {
      throw errno_error("cannot inspect benchmark partial download", part_path.string());
    }
    resume_offset = checked_cast<std::uint64_t>(status.st_size, "partial download size overflow");
    if (request.expected_size != 0U && resume_offset > request.expected_size) {
      storage.growth.withdraw_allocation();
      if (::ftruncate(descriptor, 0) != 0) {
        throw errno_error("cannot reset oversized benchmark partial download", part_path.string());
      }
      resume_offset = 0U;
    }
    if (resume_offset != 0U && resume_etag.empty() && resume_last_modified.empty()) {
      storage.growth.withdraw_allocation();
      if (::ftruncate(descriptor, 0) != 0) {
        throw errno_error("cannot reset unvalidated benchmark partial download",
                          part_path.string());
      }
      resume_offset = 0U;
    }
    storage.growth.reconcile(descriptor);
    requested_resume_offset = resume_offset;
    write_offset = resume_offset;
    resumed = resume_offset != 0U;
    storage.checkpoint(resume_etag, resume_last_modified, resume_offset, cancel_requested);
  }

  /// Requests ranges explicitly so validated partial replies and full-body restarts are both
  /// possible.
  void prepare_easy() {
    easy.reset(curl_easy_init());
    if (!easy) {
      throw std::runtime_error("cannot allocate benchmark libcurl handle");
    }
    configure_curl_transfer(easy.get(),
                            download_transfer_setup(*this, &Transfer::progress_callback),
                            "cannot configure benchmark transfer ");
    set_curl_option_with_prefix(easy.get(), CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L,
                                "cannot configure benchmark transfer ",
                                "proxy CONNECT header suppression");
    if (resume_offset != 0U) {
      // Our header admission owns both a validated 206 resume and a 200
      // restart. libcurl's resume option rejects the latter before delivery.
      const std::string range = std::to_string(resume_offset) + "-";
      set_curl_option_with_prefix(easy.get(), CURLOPT_RANGE, range.c_str(),
                                  "cannot configure benchmark transfer ", "resume range");
      const std::string validator = !resume_etag.empty() ? "If-Range: " + resume_etag
                                    : !resume_last_modified.empty()
                                        ? "If-Range: " + resume_last_modified
                                        : std::string{};
      if (!validator.empty()) {
        curl_slist* appended = curl_slist_append(nullptr, validator.c_str());
        if (appended == nullptr) {
          throw std::runtime_error("cannot allocate benchmark resume header");
        }
        headers.reset(appended);
        set_curl_option_with_prefix(easy.get(), CURLOPT_HTTPHEADER, headers.get(),
                                    "cannot configure benchmark transfer ", "resume headers");
      }
    }
  }

  /// Writes admitted 200 or 206 bodies within known length bounds and captures callback exceptions.
  static std::size_t write_callback(char* data, const std::size_t size, const std::size_t count,
                                    void* opaque) {
    return curl_run_data_callback<Transfer>(
        size, count, opaque, [data](Transfer& transfer, const std::size_t bytes) {
          if (transfer.http.response_code != 200L && transfer.http.response_code != 206L) {
            return bytes;
          }
          if (!transfer.response_headers_valid) {
            transfer.callback_retryable = true;
            throw std::runtime_error(
                "benchmark response body arrived before a valid final header block");
          }
          const std::uint64_t bytes_u64 =
              checked_cast<std::uint64_t>(bytes, "partial download response size overflow");
          const std::uint64_t expected_total = transfer.request.expected_size != 0U
                                                   ? transfer.request.expected_size
                                                   : transfer.response_total;
          if (expected_total != 0U && (transfer.write_offset > expected_total ||
                                       bytes_u64 > expected_total - transfer.write_offset)) {
            transfer.callback_retryable = true;
            throw std::runtime_error("benchmark response body exceeds its declared artifact size");
          }
          transfer.storage.growth.grow(
              checked_u64_add(transfer.write_offset, bytes_u64, "download storage extent overflow"),
              "additional benchmark download bytes");
          append_transfer_bytes(&transfer.write_offset, Transfer::kWriteContext,
                                transfer.partial.get(), data, bytes);
          transfer.storage.growth.reconcile(transfer.partial.get());
          return bytes;
        });
  }

  /// Resets response-local decisions on redirects and validates each completed header block.
  void on_header(const HttpHeaderKind kind, const std::string_view header) {
    switch (kind) {
      case HttpHeaderKind::kStatusLine:
        response_total = 0U;
        response_headers_valid = false;
        response_restarted = false;
        break;
      case HttpHeaderKind::kContentRange:
        if (http.range) {
          response_total = http.range->total;
        }
        break;
      case HttpHeaderKind::kETag:
      case HttpHeaderKind::kLastModified:
        break;
      case HttpHeaderKind::kOther:
        if (is_header_block_terminator(header)) {
          finish_header_block();
        }
        break;
    }
  }

  /// Requires a matching suffix for 206 or exact completed length for 416 and truncates a requested
  /// continuation on a 200 restart.
  void finish_header_block() {
    bool valid = true;
    if (http.response_code == 206L) {
      valid = requested_resume_offset != 0U && http.range && !http.range->unsatisfied &&
              http.range->start == requested_resume_offset &&
              http.range->end == http.range->total - 1U;
    } else if (http.response_code == 416L) {
      valid = requested_resume_offset != 0U && http.range && http.range->unsatisfied &&
              http.range->total == requested_resume_offset;
    } else if (http.response_code == 200L) {
      valid = true;
    }
    if (valid && request.expected_size != 0U &&
        (http.response_code == 206L || http.response_code == 416L)) {
      valid = response_total == request.expected_size;
    }
    if (!valid) {
      callback_retryable = true;
      throw std::runtime_error("benchmark server returned an invalid HTTP byte range");
    }
    if (http.response_code == 200L && requested_resume_offset != 0U) {
      storage.growth.withdraw_allocation();
      if (::ftruncate(partial.get(), 0) != 0) {
        throw errno_error("cannot restart benchmark partial download");
      }
      storage.growth.reconcile(partial.get());
      write_offset = 0U;
      resume_offset = 0U;
      response_restarted = true;
      redownload = true;
      last_progress = {};
    }
    response_headers_valid =
        http.response_code == 200L || http.response_code == 206L || http.response_code == 416L;
  }

  /// Checks cancellation and reports progress every 100 milliseconds or at a new completion,
  /// aborting on callback failure.
  static int progress_callback(void* opaque, const curl_off_t download_total,
                               const curl_off_t download_now, curl_off_t, curl_off_t) {
    Transfer& transfer = *static_cast<Transfer*>(opaque);
    try {
      if (transfer.cancel_requested.requested()) {
        return 1;
      }
      if (!transfer.progress && !transfer.trace.accepts("benchmark.download.progress")) {
        return 0;
      }
      const Clock::time_point now = Clock::now();
      if (transfer.last_progress.time_since_epoch().count() == 0 ||
          now - transfer.last_progress >= std::chrono::milliseconds{100} ||
          (download_total > 0 && download_now >= download_total &&
           download_now != transfer.last_reported_download_now)) {
        const std::uint64_t base = transfer.response_restarted ? 0U : transfer.resume_offset;
        const std::uint64_t completed = transfer.write_offset;
        std::uint64_t total = transfer.request.expected_size;
        if (total == 0U && transfer.response_headers_valid) {
          total = transfer.response_total;
          if (total == 0U && download_total > 0) {
            total = checked_u64_add(
                base, checked_cast<std::uint64_t>(download_total, "download total overflow"),
                "download total overflow");
          }
        }
        transfer.emit_progress(completed, total, base);
        transfer.last_progress = now;
        transfer.last_reported_download_now = download_now;
      }
      return 0;
    } catch (...) {
      transfer.callback_error = std::current_exception();
      return 1;
    }
  }

  /// Reports actual written bytes and distinguishes retained prefix bytes from restarted downloads.
  void emit_progress(const std::uint64_t completed, const std::uint64_t total,
                     const std::uint64_t durable) const {
    const std::uint64_t retained = response_restarted ? 0U : resume_offset;
    const bool retained_resume = resumed && !response_restarted;
    if (progress) {
      progress(DownloadProgress{request.artifact_id,
                                {completed, total, retained, attempt, false, retained_resume},
                                DownloadProgressPhase::kDownloading,
                                redownload,
                                request.source});
    }
    trace_transfer_progress(trace, request, completed, total, attempt, retained_resume, retained,
                            durable, redownload);
  }

  /// Borrows the admitted response tag or falls back to the checkpoint tag.
  [[nodiscard]] const std::string& effective_etag() const noexcept {
    return !response_headers_valid || http.etag.empty() ? resume_etag : http.etag;
  }

  /// Borrows the admitted modification date or falls back to checkpoint evidence.
  [[nodiscard]] const std::string& effective_last_modified() const noexcept {
    return !response_headers_valid || http.last_modified.empty() ? resume_last_modified
                                                                 : http.last_modified;
  }

  /// Reconciles allocation and records written bytes with the best available validators.
  void persist_partial_metadata() const {
    storage.growth.reconcile(partial.get());
    storage.checkpoint(effective_etag(), effective_last_modified(), write_offset, {});
    MMLTK_BENCHMARK_TRACE(
        trace, "benchmark.download.partial_checkpoint", {"artifact", request.artifact_id},
        {"bytes", write_offset},
        {"resume_eligible", !effective_etag().empty() || !effective_last_modified().empty()});
  }
};

/// Signals that a stable ranged transfer is unavailable and ordinary acquisition may proceed.
class SegmentedDownloadUnsupported final : public std::runtime_error {
public:
  /// Preserves the reason segmented acquisition was declined.
  using std::runtime_error::runtime_error;
};

/// Sets the 512 MiB threshold for considering concurrent ranges.
constexpr std::uint64_t kSegmentedDownloadThreshold = 512ULL * 1024U * 1024U;
/// Divides the expected size into 64 MiB units rounded up to bound planned and restored range
/// counts.
constexpr std::uint64_t kMinimumSegmentBytes = 64ULL * 1024U * 1024U;

/// Pins the server validators shared by all ranges of one artifact.
struct RemoteArtifactIdentity {
  /// Retains a strong entity tag when available.
  std::string etag;
  /// Stores the server date usable as an alternate validator.
  std::string last_modified;

  /// Borrows the entity tag preferentially, otherwise the modification date.
  [[nodiscard]] const std::string& if_range_value() const noexcept {
    return !etag.empty() ? etag : last_modified;
  }
};

/// Probes byte zero before committing to concurrent range requests.
struct IdentityProbe {
  /// Borrows the expected length and URL during the probe.
  const DownloadRequest& request;
  /// Allows cancellation during identity discovery.
  mmltk::common::concurrency::CancellationObservation cancel_requested = {};
  /// Owns the single-byte range request.
  CurlEasy easy;
  /// Retains transport diagnostics for the probe.
  std::array<char, CURL_ERROR_SIZE> error_buffer{};
  /// Captures server status, range and identity evidence.
  HttpResponseHeaderFields http;
  /// Defers header callback exceptions to completion handling.
  std::exception_ptr callback_error;

  /// Configures a cancellable request for byte zero only.
  IdentityProbe(const DownloadRequest& request_value,
                mmltk::common::concurrency::CancellationObservation cancel)
      : request(request_value), cancel_requested(cancel), easy(curl_easy_init()) {
    if (!easy) {
      throw std::runtime_error("cannot allocate segmented download identity probe");
    }
    configure_curl_transfer(easy.get(), download_transfer_setup(*this),
                            "cannot configure segmented probe ");
    set_curl_option_with_prefix(easy.get(), CURLOPT_RANGE, "0-0",
                                "cannot configure benchmark transfer ", "segmented probe range");
  }

  /// Accepts at most one byte per callback on a 206 reply and rejects other bodies.
  static std::size_t write_callback(char*, const std::size_t size, const std::size_t count,
                                    void* opaque) {
    const IdentityProbe& probe = *static_cast<IdentityProbe*>(opaque);
    std::size_t bytes = 0U;
    if (!curl_callback_byte_count(size, count, bytes)) {
      return 0U;
    }
    return probe.http.response_code == 206L && bytes <= 1U ? bytes : 0U;
  }

  /// Leaves header interpretation to the common response parser.
  void on_header(HttpHeaderKind, std::string_view) const noexcept {}
};

/// Requires a byte-zero response range with the catalog total and a strong tag or modification
/// date, retrying transient failures with timed backoff.
[[nodiscard]] RemoteArtifactIdentity probe_remote_identity(
    const DownloadRequest& request,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const BenchmarkTraceSink& trace, BenchmarkCurl& transport) {
  CurlMultiTransfers<IdentityProbe> active(transport, BenchmarkCurl::Class::Artifact,
                                           cancel_requested);
  for (std::uint32_t attempt = 1U; attempt <= request.maximum_attempts; ++attempt) {
    throw_if_benchmark_cancelled(cancel_requested);
    active.add(std::make_unique<IdentityProbe>(request, cancel_requested));
    std::optional<CurlMultiTransfers<IdentityProbe>::Completion> completed;
    while (!(completed = active.next_completed())) {
      throw_if_benchmark_cancelled(cancel_requested);
      active.poll(kBenchmarkTransferPollMilliseconds);
    }
    auto& probe = *completed->transfer;
    const CURLcode result = completed->result;
    (void)curl_easy_getinfo(probe.easy.get(), CURLINFO_RESPONSE_CODE, &probe.http.response_code);
    if (probe.callback_error) {
      std::rethrow_exception(probe.callback_error);
    }
    throw_if_benchmark_cancelled(cancel_requested);
    reject_local_curl_failure(result);
    const bool valid_range = result == CURLE_OK && probe.http.response_code == 206L &&
                             probe.http.range && !probe.http.range->unsatisfied &&
                             probe.http.range->start == 0U && probe.http.range->end == 0U &&
                             probe.http.range->total == request.expected_size;
    const bool strong_etag =
        !probe.http.etag.empty() && !starts_with_case_insensitive(probe.http.etag, "W/");
    if (valid_range && (strong_etag || !probe.http.last_modified.empty())) {
      RemoteArtifactIdentity identity{
        strong_etag ? probe.http.etag : std::string{},
        probe.http.last_modified,
      };
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.segmented_probe",
                            {"artifact", request.artifact_id}, {"attempt", attempt},
                            {"bytes", request.expected_size}, {"etag", identity.etag},
                            {"last_modified", identity.last_modified});
      return identity;
    }
    if (probe.http.response_code == 200L ||
        (valid_range && !strong_etag && probe.http.last_modified.empty())) {
      throw SegmentedDownloadUnsupported("server does not provide stable ranged downloads");
    }
    MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.segmented_probe_retry",
                          {"artifact", request.artifact_id}, {"attempt", attempt},
                          {"curl_code", static_cast<int>(result)},
                          {"http_status", probe.http.response_code},
                          {"detail", probe.error_buffer[0] != '\0' ? probe.error_buffer.data()
                                                                   : curl_easy_strerror(result)});
    if (attempt == request.maximum_attempts) {
      throw BenchmarkDownloadUnavailable("cannot establish a stable ranged download identity for " +
                                         request.artifact_id);
    }
    // The remote probe retry is intentionally deadline-based HTTP backoff, not local status polling.
    throw_if_benchmark_cancelled(cancel_requested);
    const auto deadline = Clock::now() + benchmark_retry_delay(attempt);
    wait_download_retry(active, deadline, cancel_requested);
    throw_if_benchmark_cancelled(cancel_requested);
  }
  throw std::runtime_error("segmented identity probe did not run");
}

/// Tracks independent coverage and attempts for one fixed artifact interval.
struct DownloadSegment {
  /// First absolute byte assigned to the segment.
  std::uint64_t begin = 0U;
  /// Last absolute byte assigned to the segment, inclusive.
  std::uint64_t end = 0U;
  /// Length of the accepted prefix within this range in bytes.
  std::uint64_t completed = 0U;
  /// Records the highest attempt number settled for this interval, including abandoned attempts.
  std::uint32_t attempts = 0U;
};

/// Coordinates concurrent writes, checkpoint coverage and aggregate progress.
class SegmentedDownloadState {
  /// Borrows destination capacity and publication operations during segmented transfer.
  DownloadStorage& storage_;

public:
  /// Partitions the expected length across a positive segment count and restores compatible
  /// progress.
  SegmentedDownloadState(const DownloadRequest& request, const RemoteArtifactIdentity& identity,
                         const std::size_t segment_count, const DownloadProgressSink& progress,
                         const BenchmarkTraceSink& trace, const int descriptor,
                         const mmltk::common::concurrency::CancellationObservation cancellation,
                         DownloadStorage& storage, nlohmann::json cached)
      : storage_(storage),
        request_(request),
        identity_(identity),
        progress_(progress),
        trace_(trace),
        descriptor_(descriptor),
        cancellation_(cancellation) {
    segments_.reserve(segment_count);
    const std::uint64_t segment_count_u64 =
        checked_cast<std::uint64_t>(segment_count, "segmented download count overflow");
    const std::uint64_t base_size = request.expected_size / segment_count_u64;
    const std::uint64_t remainder = request.expected_size % segment_count_u64;
    std::uint64_t next_begin = 0U;
    for (std::size_t index = 0U; index < segment_count; ++index) {
      const std::uint64_t begin = next_begin;
      const std::uint64_t index_u64 =
          checked_cast<std::uint64_t>(index, "segmented download index overflow");
      const std::uint64_t segment_size = base_size + (index_u64 < remainder ? 1U : 0U);
      const std::uint64_t next =
          checked_u64_add(begin, segment_size, "segmented download range overflow");
      segments_.push_back(DownloadSegment{begin, next - 1U});
      next_begin = next;
    }
    load_resume_state(cached);
  }

  /// Returns the number of ranges in the admitted checkpoint topology.
  [[nodiscard]] std::size_t size() const noexcept { return segments_.size(); }

  /// Copies one range under lock, throwing for an invalid index.
  [[nodiscard]] DownloadSegment segment(const std::size_t index) {
    const std::lock_guard lock(mutex_);
    return segments_.at(index);
  }

  /// Updates observed in-flight bytes under lock and throttles progress to 100 ms intervals when
  /// progress or tracing is enabled.
  void report_in_flight(const std::size_t index, const std::uint64_t bytes) {
    if (!progress_ && !trace_.accepts("benchmark.download.progress"))
      return;
    const std::lock_guard lock(mutex_);
    in_flight_bytes_ -= in_flight_.at(index);
    in_flight_bytes_ =
        checked_u64_add(in_flight_bytes_, bytes, "segmented in-flight byte overflow");
    in_flight_.at(index) = bytes;
    const Clock::time_point now = Clock::now();
    if (last_progress_.time_since_epoch().count() != 0 &&
        now - last_progress_ < std::chrono::milliseconds{100}) {
      return;
    }
    emit_progress_locked(false);
    last_progress_ = now;
  }

  /// Refreshes retained-byte and attempt observations when starting or retrying a range.
  void begin_attempt(const std::uint32_t attempt) {
    const bool progress = progress_ || trace_.accepts("benchmark.download.progress");
    if (!progress && !trace_.accepts("benchmark.download.segmented_complete")) {
      return;
    }
    const std::lock_guard lock(mutex_);
    if (attempt > 1U)
      retained_bytes_ = committed_bytes_;
    if (progress) {
      active_attempt_ = std::max(active_attempt_, attempt);
      emit_progress_locked(true);
    }
  }

  /// Requires the next contiguous prefix within the assigned range and persists updated coverage
  /// outside the progress lock.
  void commit_attempt(const std::size_t index, const std::uint64_t attempt_begin,
                      const std::uint64_t transferred, const std::uint32_t attempt) {
    std::vector<DownloadSegment> checkpoint;
    bool complete = false;
    {
      const std::lock_guard lock(mutex_);
      DownloadSegment& segment = segments_.at(index);
      const auto expected_begin = checked_u64_add(segment.begin, segment.completed,
                                                  "segmented download attempt offset overflow");
      if (attempt_begin != expected_begin || transferred > segment.end + 1U - expected_begin)
        throw std::runtime_error("segmented download attempt is outside its assigned range");
      segment.completed =
          checked_u64_add(segment.completed, transferred, "segmented download completion overflow");
      committed_bytes_ =
          checked_u64_add(committed_bytes_, transferred, "segmented committed byte overflow");
      maximum_attempt_ = std::max(maximum_attempt_, attempt);
      segment.attempts = std::max(segment.attempts, attempt);
      in_flight_bytes_ -= in_flight_.at(index);
      in_flight_.at(index) = 0;
      checkpoint = segments_;
      complete = segment.completed == segment.end + 1U - segment.begin;
    }
    persist(checkpoint);
    {
      const std::lock_guard lock(mutex_);
      emit_progress_locked(complete);
    }
  }

  /// Drops in-flight credit without accepting payload and checkpoints the attempt.
  void abandon_attempt(const std::size_t index, const std::uint32_t attempt) {
    std::vector<DownloadSegment> checkpoint;
    {
      const std::lock_guard lock(mutex_);
      segments_.at(index).attempts = std::max(segments_.at(index).attempts, attempt);
      maximum_attempt_ = std::max(maximum_attempt_, attempt);
      in_flight_bytes_ -= in_flight_.at(index);
      in_flight_.at(index) = 0;
      checkpoint = segments_;
    }
    persist(checkpoint);
  }

  /// Indicates at least one byte was restored from the initial checkpoint.
  [[nodiscard]] bool resumed() const noexcept { return resumed_; }

  /// Returns bytes retained at resume or at the latest observed retry.
  [[nodiscard]] std::uint64_t retained_bytes() const {
    const std::lock_guard lock(mutex_);
    return retained_bytes_;
  }

  /// Requires exact total coverage with no in-flight bytes and returns the highest attempt number.
  [[nodiscard]] std::uint32_t completed_attempts() const {
    const std::lock_guard lock(mutex_);
    if (committed_bytes_ != request_.expected_size || in_flight_bytes_)
      throw std::logic_error("segmented download has incomplete byte coverage");
    return maximum_attempt_;
  }

private:
  /// Combines the remote identity with inclusive intervals, prefix lengths and retry counts.
  [[nodiscard]] nlohmann::json metadata(std::span<const DownloadSegment> snapshot) const {
    nlohmann::json segments = nlohmann::json::array();
    for (const DownloadSegment& segment : snapshot) {
      segments.push_back({{"begin", segment.begin},
                          {"end", segment.end},
                          {"completed", segment.completed},
                          {"attempts", segment.attempts}});
    }
    auto document = http_metadata(request_, identity_.etag, identity_.last_modified);
    document["mode"] = "segmented";
    document["size"] = request_.expected_size;
    document["segments"] = std::move(segments);
    return document;
  }

  /// Restores at most eight contiguous ranges spanning a matching partial file and validator set,
  /// resetting attempt counts and discarding incompatible coverage.
  void load_resume_state(const nlohmann::json& cached) {
    bool valid = false;
    struct stat partial_status{};
    if (::fstat(descriptor_, &partial_status) != 0)
      throw errno_error("cannot inspect segmented partial", partial_path(request_).string());
    if (!cached.is_null() && S_ISREG(partial_status.st_mode) && partial_status.st_size >= 0 &&
        static_cast<std::uint64_t>(partial_status.st_size) == request_.expected_size) {
      try {
        const nlohmann::json& cached_segments = cached.at("segments");
        valid = cached.value("schema_version", 0U) == kBenchmarkCacheSchemaVersion &&
                cached.value("mode", std::string{}) == "segmented" &&
                cached.value("url", std::string{}) == request_.url &&
                cached.value("size", 0ULL) == request_.expected_size &&
                cached.value("etag", std::string{}) == identity_.etag &&
                cached.value("last_modified", std::string{}) == identity_.last_modified &&
                cached_segments.is_array() && !cached_segments.empty() &&
                cached_segments.size() <=
                    std::min<std::uint64_t>(
                        8, request_.expected_size / kMinimumSegmentBytes +
                               (request_.expected_size % kMinimumSegmentBytes != 0));
        // Bound untrusted topology before allocation by what historical writers
        // could emit, independently of the current connection budget.
        if (valid) {
          std::vector<DownloadSegment> admitted;
          admitted.reserve(cached_segments.size());
          std::uint64_t next = 0;
          for (const auto& value : cached_segments) {
            const auto begin = value.at("begin").get<std::uint64_t>();
            const auto end = value.at("end").get<std::uint64_t>();
            const auto completed = value.at("completed").get<std::uint64_t>();
            if (begin != next || end < begin || end >= request_.expected_size ||
                completed > end - begin + 1) {
              valid = false;
              break;
            }
            admitted.push_back({begin, end, completed, 0});
            next = end + 1;
          }
          valid = valid && next == request_.expected_size;
          if (valid)
            segments_ = std::move(admitted);
        }
      } catch (const std::exception& error) {
        if (is_benchmark_capacity_failure(error))
          throw;
        valid = false;
      }
    }
    if (!valid) {
      for (DownloadSegment& segment : segments_) {
        segment.completed = 0U;
        segment.attempts = 0U;
      }
      storage_.growth.withdraw_allocation();
      if (::ftruncate(descriptor_, 0) != 0 ||
          ::ftruncate(descriptor_, checked_cast<off_t>(request_.expected_size,
                                                       "segmented download allocation overflow")) !=
              0) {
        throw errno_error("cannot allocate segmented benchmark download",
                          partial_path(request_).string());
      }
    }
    resumed_ = std::ranges::any_of(
        segments_, [](const DownloadSegment& segment) { return segment.completed != 0U; });
    in_flight_.assign(segments_.size(), 0U);
    for (const auto& segment : segments_)
      committed_bytes_ =
          checked_u64_add(committed_bytes_, segment.completed, "segmented retained byte overflow");
    retained_bytes_ = committed_bytes_;
    persist(segments_);
    emit_progress_locked(false);
    MMLTK_BENCHMARK_TRACE(trace_, "benchmark.download.segmented_resume_state",
                          {"artifact", request_.artifact_id}, {"segments", segments_.size()},
                          {"resumed", resumed_});
  }

  /// Publishes an ordered coverage snapshot outside the progress lock without guaranteeing
  /// power-loss durability of each partial write. Only the controller commits attempts.
  void persist(std::span<const DownloadSegment> checkpoint) const {
    storage_.growth.reconcile(descriptor_);
    write_json_atomically(partial_metadata_path(request_), metadata(checkpoint), cancellation_,
                          &storage_.filesystem);
  }

public:
  /// Reconciles storage charges against the shared partial descriptor.
  void settle_written() { storage_.growth.reconcile(descriptor_); }

private:
  /// Reports committed and in-flight bytes under lock, rejecting totals above the artifact size.
  void emit_progress_locked(const bool force) const {
    if (!progress_ && !trace_.accepts("benchmark.download.progress")) {
      return;
    }
    const auto completed =
        checked_u64_add(committed_bytes_, in_flight_bytes_, "segmented progress byte overflow");
    if (completed > request_.expected_size)
      throw std::runtime_error("segmented download progress exceeds artifact size");
    const auto attempts = std::max(maximum_attempt_, active_attempt_);
    if (force || completed <= request_.expected_size) {
      if (progress_) {
        progress_(DownloadProgress{request_.artifact_id,
                                   {completed, request_.expected_size, retained_bytes_, attempts,
                                    false, retained_bytes_ != 0U},
                                   DownloadProgressPhase::kDownloading,
                                   request_.redownload,
                                   request_.source});
      }
      trace_transfer_progress(trace_, request_, completed, request_.expected_size, attempts,
                              retained_bytes_ != 0U, retained_bytes_, committed_bytes_,
                              request_.redownload);
    }
  }

  /// Borrows expected size and path throughout checkpoint publication.
  const DownloadRequest& request_;
  /// Borrows the validators shared by this generation's ranges.
  const RemoteArtifactIdentity& identity_;
  /// Receives aggregate transfer observations under the progress lock.
  DownloadProgressSink progress_;
  /// Selects resume, progress and completion observations.
  BenchmarkTraceSink trace_;
  /// Borrows the common partial file descriptor for allocation reconciliation.
  int descriptor_ = -1;
  /// Provides stop checks during metadata publication.
  mmltk::common::concurrency::CancellationObservation cancellation_;
  /// Serializes range mutation and optional aggregate observations.
  mutable std::mutex mutex_;
  /// Preserves one coverage record per independently retried interval.
  std::vector<DownloadSegment> segments_;
  /// Counts pending bytes by segment for replacement on each update.
  std::vector<std::uint64_t> in_flight_;
  /// Tracks the highest attempt started for progress reporting.
  std::uint32_t active_attempt_ = 0U;
  /// Tracks the highest attempt settled across all ranges.
  std::uint32_t maximum_attempt_ = 0U;
  /// Totals restored and newly accepted bytes across segments.
  std::uint64_t committed_bytes_ = 0U;
  /// Totals observed range bytes awaiting acceptance or abandonment.
  std::uint64_t in_flight_bytes_ = 0U;
  /// Reports accepted bytes carried into an observed retry.
  std::uint64_t retained_bytes_ = 0U;
  /// Records the steady time of the last throttled update.
  Clock::time_point last_progress_{};
  /// Marks useful initial checkpoint coverage independently of later retries.
  bool resumed_ = false;
};

/// Owns one conditional HTTP range attempt writing into shared positional storage.
struct SegmentTransfer {
  /// Identifies errors while writing one bounded segment.
  static constexpr DownloadWriteContext kWriteContext{
    .offset_overflow = "segmented download write offset overflow",
    .write_failure = "cannot write segmented benchmark download",
    .no_progress = "segmented benchmark write made no progress",
    .size_overflow = "segmented download size overflow",
  };
  /// Borrows the artifact URL and expected total.
  const DownloadRequest& request;
  /// Borrows the probed identity used for If-Range validation.
  const RemoteArtifactIdentity& identity;
  /// Shares checkpoint and aggregate progress with concurrent requests.
  SegmentedDownloadState& state;
  /// Locates the owning range in the admitted partition.
  std::size_t segment_index = 0U;
  /// First absolute byte requested by this attempt after any accepted prefix.
  std::uint64_t range_begin = 0U;
  /// Last absolute byte allowed for this attempt, inclusive.
  std::uint64_t range_end = 0U;
  /// Absolute byte where the next accepted body chunk lands.
  std::uint64_t write_offset = 0U;
  /// One-based attempt number for this segment.
  std::uint32_t attempt = 0U;
  /// Borrows the open shared partial file until callbacks detach.
  int descriptor = -1;
  /// Allows cancellation to interrupt the request.
  mmltk::common::concurrency::CancellationObservation cancel_requested = {};
  /// Owns the native handle for one segment.
  CurlEasy easy;
  /// Keeps conditional request headers alive throughout transfer.
  CurlHeaders headers;
  /// Stores the inclusive interval passed to libcurl.
  std::string range;
  /// Receives the native diagnostic used for retry observations.
  std::array<char, CURL_ERROR_SIZE> error_buffer{};
  /// Accumulates status, range and validators for the current response.
  HttpResponseHeaderFields http;
  /// Allows writes only after matching the exact interval and remote generation.
  bool response_headers_valid = false;
  /// Preserves callback exceptions for propagation after settlement.
  std::exception_ptr callback_error;

  /// Requires ordered byte bounds and an open descriptor, then configures a conditional range
  /// request.
  SegmentTransfer(const DownloadRequest& request_value,
                  const RemoteArtifactIdentity& identity_value, SegmentedDownloadState& state_value,
                  const std::size_t index, const std::uint64_t begin, const std::uint64_t end,
                  const std::uint32_t attempt_value, const int descriptor_value,
                  mmltk::common::concurrency::CancellationObservation cancel)
      : request(request_value),
        identity(identity_value),
        state(state_value),
        segment_index(index),
        range_begin(begin),
        range_end(end),
        write_offset(begin),
        attempt(attempt_value),
        descriptor(descriptor_value),
        cancel_requested(cancel),
        easy(curl_easy_init()),
        range(std::to_string(begin) + "-" + std::to_string(end)) {
    if (!easy || begin > end || descriptor < 0) {
      throw std::runtime_error("segmented benchmark transfer is invalid");
    }
    curl_slist* appended =
        curl_slist_append(nullptr, ("If-Range: " + identity.if_range_value()).c_str());
    if (appended == nullptr) {
      throw std::runtime_error("cannot allocate segmented If-Range header");
    }
    headers.reset(appended);
    configure_curl_transfer(easy.get(), download_transfer_setup(*this),
                            "cannot configure segmented benchmark transfer ");
    set_curl_option_with_prefix(easy.get(), CURLOPT_RANGE, range.c_str(),
                                "cannot configure benchmark transfer ", "segmented transfer range");
    set_curl_option_with_prefix(easy.get(), CURLOPT_HTTPHEADER, headers.get(),
                                "cannot configure benchmark transfer ",
                                "segmented transfer headers");
  }

  /// Returns bytes written by this attempt alone.
  [[nodiscard]] std::uint64_t transferred() const noexcept { return write_offset - range_begin; }

  /// Compares the probed strong tag when available, otherwise the modification date.
  [[nodiscard]] bool response_identity_matches() const noexcept {
    if (!identity.etag.empty()) {
      return http.etag == identity.etag;
    }
    return http.last_modified == identity.last_modified;
  }

  /// Refuses unvalidated or oversized chunks and reports newly written bytes to aggregate progress.
  static std::size_t write_callback(char* data, const std::size_t size, const std::size_t count,
                                    void* opaque) {
    return curl_run_data_callback<SegmentTransfer>(
        size, count, opaque,
        [data](SegmentTransfer& transfer, const std::size_t bytes) -> std::size_t {
          if (!transfer.response_headers_valid) {
            return 0U;
          }
          if (bytes > transfer.range_end + 1U - transfer.write_offset) {
            throw BenchmarkDownloadUnavailable(
                "segmented response exceeds its validated byte range");
          }
          append_transfer_bytes(&transfer.write_offset, SegmentTransfer::kWriteContext,
                                transfer.descriptor, data, bytes);
          transfer.state.settle_written();
          transfer.state.report_in_flight(transfer.segment_index, transfer.transferred());
          return bytes;
        });
  }

  /// Requires a 206 response with matching interval, artifact length and validator.
  void on_header(const HttpHeaderKind kind, const std::string_view header) {
    if (kind == HttpHeaderKind::kStatusLine) {
      response_headers_valid = false;
    } else if (kind == HttpHeaderKind::kOther && is_header_block_terminator(header)) {
      response_headers_valid =
          http.response_code == 206L && http.range && !http.range->unsatisfied &&
          http.range->start == range_begin && http.range->end == range_end &&
          http.range->total == request.expected_size && response_identity_matches();
    }
  }
};

/// Retries ranges independently, deprioritizes extra ranges, detaches callbacks before salvage and
/// requires full coverage before publication.
[[nodiscard]] DownloadResult download_segmented_artifact(
    const DownloadRequest& request, const std::size_t maximum_concurrency,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const DownloadProgressSink& progress, const BenchmarkTraceSink& trace, DownloadStorage& storage,
    BenchmarkCurl& transport, nlohmann::json cached) {
  CurlGlobal::initialize();
  const RemoteArtifactIdentity identity =
      probe_remote_identity(request, cancel_requested, trace, transport);
  const std::uint64_t segments_for_size =
      request.expected_size / kMinimumSegmentBytes +
      static_cast<std::uint64_t>(request.expected_size % kMinimumSegmentBytes != 0U);
  const std::size_t initial_segment_count = checked_cast<std::size_t>(
      std::max<std::uint64_t>(
          1U, std::min(checked_cast<std::uint64_t>(maximum_concurrency,
                                                   "segmented concurrency overflow"),
                       segments_for_size)),
      "segmented download count overflow");
  (void)mmltk::common::io::ensure_parent_directory(request.destination);
  const int descriptor =
      ::open(partial_path(request).c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0644);
  if (descriptor < 0) {
    throw errno_error("cannot open segmented benchmark download", partial_path(request).string());
  }
  ScopedFd partial(descriptor);
  SegmentedDownloadState state(request, identity, initial_segment_count, progress, trace,
                               descriptor, cancel_requested, storage, std::move(cached));
  const auto segment_count = state.size();
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.segmented_start",
                        {"artifact", request.artifact_id}, {"segments", segment_count},
                        {"bytes", request.expected_size}, {"resumed", state.resumed()});

  /// Orders unfinished ranges by retry eligibility.
  struct PendingRange {
    /// Earliest steady-clock instant for the next attempt.
    Clock::time_point deadline;
    /// Selects the segment to retry when eligible.
    std::size_t index;

    /// Orders later deadlines after earlier ones, resolving ties by ascending segment index.
    bool operator>(const PendingRange& other) const {
      return deadline > other.deadline || (deadline == other.deadline && index > other.index);
    }
  };

  std::priority_queue<PendingRange, std::vector<PendingRange>, std::greater<>> pending;
  for (std::size_t index = 0; index < segment_count; ++index) {
    const auto segment = state.segment(index);
    if (segment.completed != segment.end - segment.begin + 1)
      pending.push({Clock::time_point{}, index});
  }
  CurlMultiTransfers<SegmentTransfer> active(transport, BenchmarkCurl::Class::Artifact,
                                             cancel_requested);
  const auto settle = [&](SegmentTransfer& transfer) {
    if (transfer.response_headers_valid)
      state.commit_attempt(transfer.segment_index, transfer.range_begin, transfer.transferred(),
                           transfer.attempt);
    else
      state.abandon_attempt(transfer.segment_index, transfer.attempt);
  };
  try {
    while (!pending.empty() || !active.empty()) {
      throw_if_benchmark_cancelled(cancel_requested);
      while (!pending.empty() && active.size() < maximum_concurrency &&
             pending.top().deadline <= Clock::now()) {
        const auto index = pending.top().index;
        pending.pop();
        const auto segment = state.segment(index);
        const auto attempt = segment.attempts + 1;
        if (attempt > request.maximum_attempts)
          throw BenchmarkDownloadUnavailable("segmented benchmark download exhausted retries for " +
                                             request.artifact_id);
        state.begin_attempt(attempt);
        // The first live range gets an artifact turn; additional ranges yield to
        // independent whole artifacts and identity probes in the shared transport.
        const bool extra = !active.empty();
        active.add(std::make_unique<SegmentTransfer>(request, identity, state, index,
                                                     segment.begin + segment.completed, segment.end,
                                                     attempt, descriptor, cancel_requested),
                   extra);
      }
      while (auto completed = active.next_completed()) {
        auto& transfer = *completed->transfer;
        (void)curl_easy_getinfo(transfer.easy.get(), CURLINFO_RESPONSE_CODE,
                                &transfer.http.response_code);
        settle(transfer);
        if (transfer.callback_error)
          std::rethrow_exception(transfer.callback_error);
        throw_if_benchmark_cancelled(cancel_requested);
        reject_local_curl_failure(completed->result);
        if (transfer.http.response_code == 200L)
          throw SegmentedDownloadUnsupported("server ignored a segmented byte range");
        if (completed->result == CURLE_OK && transfer.response_headers_valid &&
            transfer.write_offset == transfer.range_end + 1)
          continue;
        MMLTK_BENCHMARK_TRACE(
            trace, "benchmark.download.segment_retry", {"artifact", request.artifact_id},
            {"segment", transfer.segment_index}, {"attempt", transfer.attempt},
            {"curl_code", static_cast<int>(completed->result)},
            {"http_status", transfer.http.response_code},
            {"completed_bytes", transfer.transferred()},
            {"detail", transfer.error_buffer[0] ? transfer.error_buffer.data()
                                                : curl_easy_strerror(completed->result)});
        if (transfer.attempt >= request.maximum_attempts)
          throw BenchmarkDownloadUnavailable(
              "segmented benchmark download failed after retries for " + request.artifact_id);
        pending.push(
            {Clock::now() + benchmark_retry_delay(transfer.attempt), transfer.segment_index});
      }
      if (!pending.empty() || !active.empty()) {
        const auto now = Clock::now();
        active.wait_until(std::min(now + std::chrono::milliseconds{250},
                                   pending.empty() || pending.top().deadline <= now
                                       ? Clock::time_point::max()
                                       : pending.top().deadline));
      }
    }
  } catch (...) {
    const auto error = std::current_exception();
    // Detach all callbacks before snapshots, fallback removal or truncation.
    active.abandon_all([&](SegmentTransfer& transfer) {
      try {
        settle(transfer);
      } catch (...) {
      }
    });
    std::rethrow_exception(error);
  }
  auto result = storage.complete(partial, cancel_requested, identity.etag, identity.last_modified,
                                 state.completed_attempts(), state.resumed(), segment_count);
  MMLTK_BENCHMARK_TRACE(
      trace, "benchmark.download.segmented_complete", {"artifact", request.artifact_id},
      {"bytes", request.expected_size}, {"identity", result.identity}, {"segments", segment_count},
      {"attempts", result.attempts}, {"resumed", state.retained_bytes() != 0U},
      {"retained_bytes", state.retained_bytes()}, {"redownload", request.redownload});
  return result;
}

/// Publishes a detached ordinary transfer and reports its final durable byte count.
[[nodiscard]] DownloadResult publish_completed_transfer(Transfer& transfer) {
  const DownloadRequest& request = transfer.request;
  auto result =
      transfer.storage.complete(transfer.partial, transfer.cancel_requested,
                                transfer.effective_etag(), transfer.effective_last_modified(),
                                transfer.attempt, transfer.resumed && !transfer.response_restarted);
  transfer.emit_progress(result.size, result.size, result.size);
  MMLTK_BENCHMARK_TRACE(transfer.trace, "benchmark.download.complete",
                        {"artifact", request.artifact_id}, {"bytes", result.size},
                        {"attempt", result.attempts}, {"resumed", result.resumed},
                        {"redownload", transfer.redownload});
  return result;
}
}  // namespace

namespace {
/// Checks the leased cache entry, resumes eligible segmented topology even with one socket and
/// falls back on unsupported range service.
DownloadResult download_locked_artifact(
    const DownloadRequest& request, std::size_t concurrency,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const DownloadProgressSink& progress, const BenchmarkTraceSink& trace, BenchmarkCurl& transport,
    BenchmarkCompilePipeline* execution, const CompileAllowance& parent,
    detail::StorageReservationPool& storage) {
  DownloadStorage destination(request, storage, trace);
  if (auto result = validate_complete_artifact(request, cancellation, progress, trace)) {
    return *result;
  }
  // The partial descriptor and atomic checkpoint/publication descriptor belong
  // to this source. Active request workspace is admitted separately by Curl.
  CompileAllowance files;
  if (execution)
    files = execution->execution().reserve(CompileResources::handles(2, true), parent);
  destination.growth.withdraw_allocation();
  remove_invalid_complete_artifact(request);
  reconcile_download(destination.growth, request.destination);
  bool redownload = false;
  // Stored segmented topology is admitted against the current remote identity,
  // independently of today's number of sockets (including a single socket).
  std::optional<nlohmann::json> cached;
  if (request.expected_size >= kSegmentedDownloadThreshold) {
    // An engaged null document records an observed missing/invalid checkpoint.
    // Only the first ordinary attempt consumes it; retries read their new state.
    cached.emplace();
    if (std::filesystem::is_regular_file(partial_metadata_path(request))) {
      try {
        *cached = read_json_file(partial_metadata_path(request));
      } catch (const std::exception& error) {
        if (is_benchmark_cache_failure(error))
          throw;
      }
    }
  }
  const bool stored_segments =
      cached && cached->is_object() && cached->contains("mode") && (*cached)["mode"] == "segmented";
  if (request.expected_size >= kSegmentedDownloadThreshold &&
      (concurrency > 1 || stored_segments)) {
    try {
      return download_segmented_artifact(request, concurrency, cancellation, progress, trace,
                                         destination, transport, std::move(*cached));
    } catch (const SegmentedDownloadUnsupported& error) {
      redownload = destination.discard("cannot reset unsupported segmented download");
      cached.emplace();  // The fallback removed both partial backing and metadata.
      reconcile_download(destination.growth, request.destination);
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.segmented_fallback",
                            {"artifact", request.artifact_id}, {"reason", error.what()},
                            {"redownload", request.redownload || redownload});
    }
  }
  CurlMultiTransfers<Transfer> active(transport, BenchmarkCurl::Class::Artifact, cancellation);
  const auto salvage = [](Transfer& transfer) {
    try {
      transfer.persist_partial_metadata();
    } catch (...) {
      transfer.storage.discard("cannot invalidate interrupted benchmark partial download",
                               &transfer.partial);
    }
  };
  try {
    for (std::uint32_t attempt = 1; attempt <= request.maximum_attempts; ++attempt) {
      throw_if_benchmark_cancelled(cancellation);
      active.add(std::make_unique<Transfer>(request, progress, trace, cancellation, attempt,
                                            redownload, destination,
                                            std::exchange(cached, std::nullopt)));
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.start", {"artifact", request.artifact_id},
                            {"attempt", attempt});
      std::optional<CurlMultiTransfers<Transfer>::Completion> completed;
      while (!(completed = active.next_completed())) {
        throw_if_benchmark_cancelled(cancellation);
        active.poll(kBenchmarkTransferPollMilliseconds);
      }
      auto& transfer = *completed->transfer;
      (void)curl_easy_getinfo(transfer.easy.get(), CURLINFO_RESPONSE_CODE,
                              &transfer.http.response_code);
      bool reset = false;
      std::string detail;
      if (transfer.callback_error) {
        if (!transfer.callback_retryable) {
          salvage(transfer);
          std::rethrow_exception(transfer.callback_error);
        }
        reset = true;
        detail = curl_callback_error(transfer.callback_error,
                                     "non-standard HTTP range callback exception");
      } else {
        const bool successful_status =
            transfer.response_headers_valid &&
            (transfer.http.response_code == 200L || transfer.http.response_code == 206L ||
             (transfer.http.response_code == 416L && transfer.response_total &&
              regular_file_size(partial_path(request)) == transfer.response_total));
        const bool complete_range =
            transfer.http.response_code != 206L ||
            (transfer.response_total &&
             regular_file_size(partial_path(request)) == transfer.response_total);
        if (completed->result == CURLE_OK && successful_status && complete_range) {
          // No connection slot is held during sync, metadata publication, or callbacks.
          try {
            return publish_completed_transfer(transfer);
          } catch (const DownloadVerificationError& error) {
            reset = true;
            detail = error.what();
          }
        } else
          detail = completed->result == CURLE_OK && successful_status && !complete_range
                       ? "resumed transfer did not reach the declared Content-Range total"
                   : completed->result == CURLE_OK
                       ? "HTTP response status or headers were not acceptable"
                   : transfer.error_buffer[0] ? transfer.error_buffer.data()
                                              : curl_easy_strerror(completed->result);
      }
      if (!reset)
        transfer.persist_partial_metadata();
      throw_if_benchmark_cancelled(cancellation);
      reject_local_curl_failure(completed->result);
      if (reset) {
        destination.discard("cannot reset invalid benchmark partial download", &transfer.partial);
      }
      reconcile_download(destination.growth, request.destination);
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.attempt_failed",
                            {"artifact", request.artifact_id}, {"attempt", attempt},
                            {"curl_code", static_cast<int>(completed->result)},
                            {"http_status", transfer.http.response_code}, {"reset_partial", reset},
                            {"detail", detail});
      if (attempt == request.maximum_attempts)
        throw BenchmarkDownloadUnavailable("benchmark download failed after retries for " +
                                           request.artifact_id + ": " + detail);
      redownload = transfer.redownload || reset;
      completed.reset();
      const auto deadline = Clock::now() + benchmark_retry_delay(attempt);
      wait_download_retry(active, deadline, cancellation);
    }
  } catch (...) {
    const auto original = std::current_exception();
    active.abandon_all(salvage);
    std::rethrow_exception(original);
  }
  throw std::logic_error("benchmark download exhausted its attempt loop");
}

/// Distributes leased artifacts across bounded controllers with shared transport and storage.
class DownloadBatch final {
  /// Combines caller cancellation with batch-wide failure interruption.
  using Cancellation = mmltk::common::concurrency::CancellationObservation;

  /// Transfers one selected request and its artifact lock to a controller.
  struct Job {
    /// Addresses both the original request and its result slot.
    std::size_t index;
    /// Keeps the artifact exclusive through validation or publication.
    std::shared_ptr<ArtifactLease> lease;
  };

  /// Borrows stable requests until all controller threads join.
  const std::vector<DownloadRequest>& requests_;
  /// Borrows the caller's progress observer for serialized delivery.
  const DownloadProgressSink& observer_;
  /// Borrows trace configuration throughout acquisition.
  const BenchmarkTraceSink& trace_;
  /// Receives durable results after artifact locks are released.
  const DownloadReadySink& ready_;
  /// Optionally handles source unavailability after releasing the affected lock.
  const DownloadUnavailableSink& unavailable_;
  /// Borrows pipeline scheduling, transport and storage when supplied.
  BenchmarkCompilePipeline* execution_;
  /// Supplies the parent resource grant for source lease probes.
  const CompileAllowance& parent_;
  /// Retains the caller's stop observation for the batch lifetime.
  Cancellation external_;
  /// Signals batch withdrawal across controller threads.
  std::atomic<bool> stopped_{false};
  /// Owns standalone transport when no pipeline was supplied.
  std::unique_ptr<BenchmarkCurl> local_transport_;
  /// Shares the chosen transport across every controller.
  BenchmarkCurl& transport_;
  /// Caps controller and range concurrency at the artifact transport limit.
  std::size_t concurrency_;
  /// Declares one lock descriptor with two dependent file descriptors.
  CompileResources source_resources_ = CompileResources::handles(1, true, 2);
  /// Reserves transport readiness before any dependent source leases.
  std::unique_ptr<BenchmarkCurl::Channel> source_transport_;
  /// Shares destination capacity accounting across concurrent artifacts.
  detail::StorageReservationPool storage_;
  /// Exposes this batch's combined cancellation state to transfer helpers.
  Cancellation cancellation_ = Cancellation::Borrow(*this);
  /// Protects job handoff, completion queues and first failure.
  std::mutex mutex_;
  /// Serializes progress and ready notifications across controllers.
  std::mutex observer_mutex_;
  /// Wakes coordination when a controller returns its slot.
  std::condition_variable changed_;
  /// Wakes controllers on job assignment or shutdown.
  std::condition_variable jobs_changed_;
  /// Preserves the first failure for batch propagation.
  std::exception_ptr error_;
  /// Wraps the supplied observer with serialized delivery.
  DownloadProgressSink progress_;
  /// Stores acquired artifacts in original request order.
  std::vector<DownloadResult> results_;
  /// Tracks request indices awaiting a free slot and obtainable lock.
  std::list<std::size_t> pending_;
  /// Holds one optional assigned job per controller.
  std::vector<std::optional<Job>> jobs_;
  /// Lists idle slots available for immediate assignment.
  std::vector<std::size_t> free_;
  /// Collects retired slot indices under lock.
  std::vector<std::size_t> completed_;
  /// Lets coordination process returned slots outside the shared lock.
  std::vector<std::size_t> done_;
  /// Counts assigned jobs whose slots have yet to return.
  std::size_t running_ = 0;
  /// Joins before destruction of every resource borrowed by the workers.
  std::vector<std::jthread> controllers_;

  /// Records the first error, interrupts scheduler waits and wakes idle controllers.
  void stop(std::exception_ptr failure = {}) noexcept {
    {
      const std::lock_guard lock(mutex_);
      if (!error_)
        error_ = failure;
      if (stopped_.exchange(true, std::memory_order_relaxed))
        return;
    }
    if (execution_)
      execution_->execution().notify_change(CompileChange::Interruption);
    jobs_changed_.notify_all();
  }

  /// Signals shutdown and joins all started controllers.
  void retire(std::exception_ptr failure = {}) noexcept {
    stop(failure);
    controllers_.clear();
  }

  /// Processes one slot's assignments and releases each job completely before signaling reuse.
  void consume(std::size_t slot) noexcept {
    for (;;) {
      std::optional<Job> job;
      {
        std::unique_lock lock(mutex_);
        jobs_changed_.wait(lock, [&] {
          return stopped_.load(std::memory_order_relaxed) || jobs_[slot].has_value();
        });
        if (stopped_.load(std::memory_order_relaxed))
          return;
        job = std::move(jobs_[slot]);
        jobs_[slot].reset();
      }
      try {
        try {
          results_[job->index] = download_locked_artifact(
              requests_[job->index], concurrency_, cancellation_, progress_, trace_, transport_,
              execution_, job->lease->allowance(), storage_);
        } catch (const BenchmarkDownloadUnavailable& error) {
          if (!unavailable_)
            throw;
          job->lease.reset();
          unavailable_(job->index, error);
        }
        job->lease.reset();
        if (ready_ && !results_[job->index].path.empty()) {
          const std::lock_guard lock(observer_mutex_);
          ready_({job->index, results_[job->index]});
        }
      } catch (...) {
        stop(std::current_exception());
      }
      // The slot is reusable only after its complete borrowed job has retired.
      job.reset();
      {
        const std::lock_guard lock(mutex_);
        completed_.push_back(slot);
      }
      changed_.notify_one();
    }
  }

public:
  /// Binds shared or standalone transport and preallocates controller slots for a nonempty batch.
  DownloadBatch(const std::vector<DownloadRequest>& requests, std::size_t requested_concurrency,
                Cancellation cancellation, const DownloadProgressSink& observer,
                const BenchmarkTraceSink& trace, const DownloadReadySink& ready,
                BenchmarkCompilePipeline* execution, const CompileAllowance& parent,
                detail::StorageReservationPool* storage, const DownloadUnavailableSink& unavailable)
      : requests_(requests),
        observer_(observer),
        trace_(trace),
        ready_(ready),
        unavailable_(unavailable),
        execution_(execution),
        parent_(parent),
        external_(cancellation),
        local_transport_(execution ? nullptr
                                   : std::make_unique<BenchmarkCurl>(requested_concurrency)),
        transport_(execution ? execution->curl() : *local_transport_),
        concurrency_(
            std::min(requested_concurrency, transport_.limit(BenchmarkCurl::Class::Artifact))),
        source_transport_(
            transport_.channel(BenchmarkCurl::Class::Artifact, cancellation, source_resources_)),
        storage_(execution ? execution->storage()
                 : storage ? *storage
                           : detail::StorageReservationPool(requests.front().destination,
                                                            storage_observer(trace))),
        results_(requests.size()),
        jobs_(std::min(requests.size(), concurrency_)),
        free_(jobs_.size()) {
    if (observer_)
      progress_ = [this](const DownloadProgress& update) {
        const std::lock_guard lock(observer_mutex_);
        observer_(update);
      };
    for (std::size_t index = 0; index < requests.size(); ++index)
      pending_.push_back(index);
    std::iota(free_.begin(), free_.end(), 0);
    completed_.reserve(jobs_.size());
    done_.reserve(jobs_.size());
    controllers_.reserve(jobs_.size());
  }

  /// Stops and joins workers before borrowed dependencies disappear.
  ~DownloadBatch() { retire(); }

  /// Prevents duplicate ownership of controller threads and input leases.
  DownloadBatch(const DownloadBatch&) = delete;
  /// Keeps callback targets stable throughout batch execution.
  DownloadBatch& operator=(const DownloadBatch&) = delete;

  /// Checks both local interruption and the caller's stop observation.
  bool cancelled() const noexcept {
    return stopped_.load(std::memory_order_relaxed) || external_.requested();
  }

  /// Borrows the external cancellation descriptor for wait integration.
  [[nodiscard]] int descriptor() const noexcept { return external_.descriptor(); }

  /// Skips contended locks and returns results in input order, stopping and joining started
  /// controllers on startup or worker failure.
  std::vector<DownloadResult> run() try {
    // Thread startup is inside the fully constructed owner's lifetime. A partial
    // startup failure signals and joins every already-started controller.
    for (std::size_t slot = 0; slot < jobs_.size(); ++slot)
      controllers_.emplace_back([this, slot] { consume(slot); });
    while (!pending_.empty() || running_) {
      {
        const std::lock_guard lock(mutex_);
        if (error_)
          std::rethrow_exception(error_);
        done_.swap(completed_);
      }
      throw_if_benchmark_cancelled(external_);
      for (const auto slot : done_) {
        free_.push_back(slot);
        --running_;
      }
      done_.clear();
      for (auto it = pending_.begin(); it != pending_.end() && !free_.empty();) {
        const auto index = *it;
        auto lease = ArtifactLease::try_acquire_charged(
            requests_[index].lock_path, cancellation_,
            (execution_ ? &execution_->execution() : nullptr), source_resources_, parent_);
        if (!lease) {
          ++it;
          continue;
        }
        const auto slot = free_.back();
        free_.pop_back();
        it = pending_.erase(it);
        ++running_;
        {
          const std::lock_guard lock(mutex_);
          if (error_)
            std::rethrow_exception(error_);
          jobs_[slot].emplace(index, std::move(lease));
        }
        jobs_changed_.notify_all();
      }
      if (!pending_.empty() || running_) {
        std::unique_lock lock(mutex_);
        // Only source-lock retry has no readiness event. Completed jobs notify.
        changed_.wait_for(lock, std::chrono::milliseconds{100},
                          [&] { return error_ || !completed_.empty() || external_.requested(); });
      }
    }
    retire();
    return std::move(results_);
  } catch (...) {
    retire(std::current_exception());
    std::rethrow_exception(error_);
  }
};
}  // namespace

std::optional<DownloadResult> try_cached_download(
    const DownloadRequest& request,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const BenchmarkTraceSink& trace, BenchmarkCompilePipeline* execution,
    const CompileAllowance& parent, const DownloadProgressSink& progress) {
  auto lease = ArtifactLease::try_acquire_charged(request.lock_path, cancellation,
                                                  (execution ? &execution->execution() : nullptr),
                                                  CompileResources::handles(2, true), parent);
  if (!lease)
    return std::nullopt;
  return validate_complete_artifact(request, cancellation, progress, trace);
}

std::vector<DownloadResult> download_artifacts(
    const std::vector<DownloadRequest>& requests, std::size_t requested_concurrency,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const DownloadProgressSink& observer, const BenchmarkTraceSink& trace,
    const DownloadReadySink& ready, BenchmarkCompilePipeline* execution,
    const CompileAllowance& parent, detail::StorageReservationPool* storage,
    const DownloadUnavailableSink& unavailable) {
  if (requests.empty())
    return {};
  if (!requested_concurrency)
    throw std::runtime_error("benchmark download concurrency must be positive");
  std::unordered_set<std::filesystem::path> locks;
  for (const auto& request : requests) {
    if (request.artifact_id.empty() || request.url.empty() || request.destination.empty() ||
        request.lock_path.empty() || !request.maximum_attempts)
      throw std::runtime_error("benchmark download request is incomplete");
    if (request.expected_sha256)
      (void)mmltk::common::io::parse_sha256_hex(*request.expected_sha256);
    if (!locks.insert(request.lock_path).second)
      throw std::runtime_error("benchmark download batch contains a duplicate cache lock");
  }
  DownloadBatch batch(requests, requested_concurrency, cancel_requested, observer, trace, ready,
                      execution, parent, storage, unavailable);
  return batch.run();
}

void invalidate_download_artifact(
    const DownloadRequest& request,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    const BenchmarkTraceSink& trace, BenchmarkCompilePipeline* execution,
    const CompileAllowance& parent) {
  if (request.artifact_id.empty() || request.destination.empty() || request.lock_path.empty()) {
    throw std::runtime_error("benchmark download invalidation request is incomplete");
  }
  auto lease = ArtifactLease::acquire_charged(request.lock_path, cancel_requested,
                                              (execution ? &execution->execution() : nullptr),
                                              CompileResources::handles(1, true), parent);
  const std::array paths{
    request.destination,
    complete_metadata_path(request),
    partial_path(request),
    partial_metadata_path(request),
  };
  std::uint32_t removed = 0U;
  for (const std::filesystem::path& path : paths) {
    throw_if_benchmark_cancelled(cancel_requested);
    std::error_code error;
    if (std::filesystem::remove(path, error)) {
      ++removed;
    }
    if (error) {
      throw std::filesystem::filesystem_error("cannot invalidate benchmark download artifact", path,
                                              error);
    }
  }
  if (removed != 0U) {
    sync_parent_directory(request.destination);
  }
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.download.invalidated", {"artifact", request.artifact_id},
                        {"removed_paths", removed});
}
}  // namespace mmltk::backend::data::benchmark_internal
