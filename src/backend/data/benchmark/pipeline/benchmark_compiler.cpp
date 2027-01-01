#include "compiled/compiled_block_target.h"
#include "compiled/compiled_migration.h"
#include "compiled/compiled_object_manifest.h"
#include "detail/compiled_publication.h"
#include "detail/tensor_compilation.h"
#include "common/io/scoped_fd.h"
#include "common/types/container_utils.h"
#include "detail/benchmark_trace.h"
#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "coconut/detail/coconut_catalog.h"
#include "annotations/benchmark_labels.h"
#include "images/benchmark_image_input.h"
#include "coconut/inventory/coconut_physical.h"
#include "coconut/detail/coconut_input.h"
#include <list>
#include "pch_linux.h"
#include "pch_std.h"
#include "benchmark_dataset_compiler.h"
#include "common/io/file_digest.h"
#include "compiled_file.h"
#include "backend/imaging/resample/image_resize.h"
#include "common/concurrency/parallel_range.h"
#include "common/types/cancellation_observation.h"
#include "common/io/file_memory.h"
#include "common/io/path_publication.h"
#include "common/io/staging_directory.h"
#include "common/math/checked_arithmetic.h"
#include "common/system/cpu_affinity.h"
#include "common/types/utf8.h"
// CLEANUP-IGNORE: This benchmark compiler imports and includes the concrete owners directly used by its implementation.
#include "annotations/benchmark_annotations.h"
#include "acquisition/detail/benchmark_cache.h"
#include "detail/benchmark_catalog.h"
#include "acquisition/detail/benchmark_download.h"
#include "acquisition/detail/benchmark_curl.h"
#include "images/benchmark_images.h"
#include "images/benchmark_image_decoder.h"
#include "detail/benchmark_sampling.h"
#include "detail/benchmark_writer.h"
#include "detail/benchmark_compiler.h"
#include "detail/benchmark_pipeline.h"
#include "detail/benchmark_recipe.h"
#include "detail/benchmark_custom_recipe.h"
#include "coconut/detail/coconut_recipe.h"
#include "annotations/benchmark_annotation_cache.h"
#include "compile_workspace.h"
#include "coconut/detail/coconut_parquet.h"
#include "acquisition/detail/benchmark_archive.h"
#include "detail/benchmark_progress.h"
#include "detail/benchmark_cancellation.h"
#include "acquisition/detail/benchmark_storage.h"
#include "acquisition/detail/open_images_acquisition.h"
#include "detail/mask_rle_utils.h"
/// Carries charged capacity through image probes and source preparation.
using mmltk::backend::data::detail::CompileAllowance;
/// Distinguishes local readiness from scheduler interruption when waking admission.
using mmltk::backend::data::detail::CompileChange;
/// Bounds execution resources for the complete benchmark recipe.
using mmltk::backend::data::detail::CompileExecutionLimits;
/// Describes handle and scratch requirements before admitting concurrent source work.
using mmltk::backend::data::detail::CompileResources;
/// Classifies image decode probes for the shared compile scheduler.
using mmltk::backend::data::detail::CompileTaskKind;
/// Propagates permanent resource shortfalls without retrying archive extraction.
using mmltk::backend::data::detail::InsufficientCompileResources;

namespace mmltk::backend::data {
/// Supplies cancellation observations shared across transfer and publication.
namespace common_concurrency = mmltk::common::concurrency;
/// Provides path digests, file snapshots and filesystem error context for publication.
namespace common_io = mmltk::common::io;
/// Checks narrowing and arithmetic while accumulating split layouts and counts.
namespace common_math = mmltk::common::math;
/// Discovers allowed CPUs and confines source controllers to the selected set.
namespace common_system = mmltk::common::system;

namespace benchmark_internal {
BenchmarkWriteProgressEvent BenchmarkWriteProgressEvent::bind(ProgressReporter& reporter) noexcept {
  return {.context = &reporter,
          .image_completed =
              [](void* context) { static_cast<ProgressReporter*>(context)->pixel_completed(); },
          .images_invalidated =
              [](void* context, std::uint64_t count) {
                static_cast<ProgressReporter*>(context)->invalidate_pixels(count);
              }};
}

BenchmarkTraceSink make_trace_sink(const BenchmarkTraceCallback& callback) noexcept {
  if (!callback) {
    return {};
  }
  try {
    const auto mutex = std::make_shared<std::mutex>();
    return {callback.selection(),
            [callback, mutex](const std::string_view event, const nlohmann::json& fields) noexcept {
              std::string serialized;
              try {
                if (fields.is_object()) {
                  serialized = fields.dump();
                }
              } catch (...) {
                // Empty fields retain encoding failure rather than claiming success.
              }
              try {
                const std::lock_guard lock(*mutex);
                callback(event, serialized);
              } catch (...) {
                // Delivery is attempted once, even if the callback throws.
              }
            }};
  } catch (...) {
    try {
      callback({}, {});
    } catch (...) {
    }
    return {};
  }
}

namespace {
/// Measures elapsed work and lock retry deadlines independently of wall clock changes.
using Clock = std::chrono::steady_clock;
/// Caps concurrent archive controllers at four independently of the CPU lane count.
constexpr std::size_t kArchivePipelineConcurrency = 4U;

/// Carries diagnostic path text together with both kinds of information loss.
struct TracePath final {
  /// Contains the UTF-8 prefix retained within the escaped trace budget.
  std::string text;
  /// Reports omitted trailing bytes when the next character would exceed the budget.
  bool truncated = false;
  /// Marks substitution of invalid native path bytes with the Unicode replacement character.
  bool utf8_replaced = false;
};

/// Fits a complete-character prefix into 6 KiB after JSON escaping and flags truncation or invalid
/// input.
[[nodiscard]] TracePath project_trace_path(const std::string_view path) {
  // Each value uses at most 6 KiB after JSON escaping. The two values and
  // fixed fields fit below 13 KiB, leaving over 3 KiB for the runtime envelope.
  constexpr std::size_t kEscapedPathBudget = 6U * 1024U;
  TracePath result;
  result.text.reserve(std::min(path.size(), kEscapedPathBudget));
  std::size_t escaped_size = 0U;
  std::size_t offset = 0U;
  while (offset < path.size()) {
    const auto byte = static_cast<unsigned char>(path[offset]);
    const auto length = mmltk::common::types::utf8_prefix_length(path.substr(offset));
    const bool valid = length != 0U;
    // Invalid native bytes become U+FFFD; valid UTF-8 is kept whole. The
    // replacement flag distinguishes this lossy diagnostic from the path.
    const std::string_view token =
        valid ? path.substr(offset, length) : std::string_view{"\xef\xbf\xbd"};
    const std::size_t escaped_cost = byte < 0x20U                  ? 6U
                                     : byte == '"' || byte == '\\' ? 2U
                                                                   : token.size();
    if (escaped_cost > kEscapedPathBudget - escaped_size) {
      break;
    }
    result.text.append(token);
    result.utf8_replaced = result.utf8_replaced || !valid;
    escaped_size += escaped_cost;
    offset += valid ? length : 1U;
  }
  result.truncated = offset != path.size();
  return result;
}

/// Hashes the normalized generic output path to derive its hexadecimal SHA-256 lock key.
[[nodiscard]] std::string output_lock_identity(const std::filesystem::path& normalized_output) {
  const std::string identity_material = normalized_output.generic_string();
  return mmltk::common::io::sha256_text_hex(identity_material);
}

/// Downloads or reuses one admitted archive under shared storage and transfer accounting.
DownloadResult acquire_physical_archive(const AdmittedRecipeArchive& admitted,
                                        const BenchmarkCacheLayout& cache,
                                        ProgressReporter& progress, ArtifactProgressTotals& totals,
                                        detail::StorageReservationPool& storage,
                                        std::size_t workers,
                                        common_concurrency::CancellationObservation cancellation,
                                        const BenchmarkTraceSink& trace,
                                        BenchmarkCompilePipeline* execution) {
  const auto& artifact = admitted.origin.artifact;
  const auto owner = benchmark_source_name(artifact.source);
  auto request = make_download_request(cache, owner, artifact);
  return download_artifacts({request}, workers, cancellation, totals.sink(progress), trace, {},
                            execution, {}, &storage)
      .front();
}

/// Stops archive retries when a mandatory image still fails its bounded decode repair.
class RequiredImageDecodeError : public std::runtime_error {
public:
  /// Preserves the failing image identifier and decode details supplied by the validator.
  using std::runtime_error::runtime_error;
};

/// Acquires a nonempty selection under its cache lease, allowing up to three extraction attempts
/// while preserving valid shared images.
[[nodiscard]] CachedImageDirectory acquire_archive_images(
    const BenchmarkCacheLayout& cache, const BenchmarkDatasetSource source, std::string shard,
    const std::vector<std::uint64_t>& expected_ids, const CatalogArtifact& artifact,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    ProgressReporter* progress, ArtifactProgressTotals* transfer_progress,
    detail::StorageReservationPool* storage_reservations, const std::uint64_t source_total_images,
    const std::size_t decompression_workers, const std::size_t download_connections,
    const BenchmarkTraceSink& trace,
    const std::optional<ImageDecodeProbe> decode_probe = std::nullopt,
    const DownloadResult* initial_download = nullptr,
    std::shared_ptr<ArtifactLease> initial_lease = {},
    BenchmarkCompilePipeline* execution = nullptr) {
  if (expected_ids.empty()) {
    throw std::runtime_error("benchmark archive extraction cannot have an empty image selection");
  }
  const std::string source_name(benchmark_source_name(source));
  const std::string archive_name = source_name + " " + shard;
  const std::filesystem::path image_root = cache.source_images(source_name) / shard;
  progress->source_activity(source, "Waiting for " + archive_name + " extraction lock");
  auto extraction_lease =
      initial_lease
          ? std::move(initial_lease)
          : ArtifactLease::acquire_charged(
                cache.locks / (source_name + "-" + shard + ".images.lock"), cancel_requested,
                (execution ? &execution->execution() : nullptr), archive_image_resources());
  const auto& source_handle = extraction_lease->allowance();
  const auto publication =
      execution ? execution->source_publication(
                      image_root, extraction_lease,
                      decode_probe ? std::optional(decode_probe->image_id) : std::nullopt, true)
                : BenchmarkSourcePublication{};
  const CachedImageReadySink publish_image = [&, publication](CachedImageReady ready) {
    if (decode_probe && ready.image_id == decode_probe->image_id && ready.payload) {
      // Bound writers report decode health through the same physical completion
      // window as ordinary extraction. A source controller must remain free to
      // quiesce its archive scratch while an exceptional replacement is admitted.
      if (execution && execution->image_slot(image_root, ready.image_id)) {
        publication(ready);
        return;
      }
      try {
        if (!publication.consume(std::move(ready))) {
          if (execution) {
            BenchmarkImageDecoder decoder;
            const auto header =
                decoder.read_header(ready.payload->encoded(), decode_probe->expected_width,
                                    decode_probe->expected_height);
            execution->execution()
                .submit({.kind = detail::CompileTaskKind::Pixels,
                         .resources = {.bytes = BenchmarkImageDecoder::plan(header).bytes(),
                                       .supplied_workspace = true,
                                       .opaque_bytes =
                                           BenchmarkImageDecoder::plan(header).opaque_bytes},
                         .work =
                             [&](std::size_t, const CompileAllowance& allowance) {
                               (void)decoder.decode_rgb(ready.payload->encoded(), header,
                                                        allowance.workspace());
                             },
                         .parent = ready.payload->allowance(),
                         .finite_consumer = true,
                         .retain_workspace = false})
                .wait();
          } else {
            BenchmarkImageValidator validator;
            validator.validate_decodable(ready.payload->encoded(), decode_probe->expected_width,
                                         decode_probe->expected_height);
          }
        }
      } catch (const BenchmarkImageReadError& error) {
        throw InvalidImageError(error.what());
      } catch (const BenchmarkImageError& error) {
        throw InvalidImageError(error.what());
      }
    } else
      publication(ready);
  };
  const auto completion = image_root / ".complete.json";
  if (decode_probe) {
    if (!std::ranges::binary_search(expected_ids, decode_probe->image_id)) {
      throw std::runtime_error("benchmark archive decode probe ID is not selected");
    }
    transfer_progress->images(source, artifact.artifact_id, 0, source_total_images, *progress);
    progress->source_activity(
        source, "Invalidating failed " + archive_name + " JPEG under the extraction lock");
    invalidate_cached_image_proofs(image_root);
    remove_cache_path(cached_image_path(image_root, decode_probe->image_id));
  }
  const std::string source_identity = source_name + ":" + shard + ":" + artifact.artifact_id + ":" +
                                      std::string(kBenchmarkCatalogRevision);
  progress->source_activity(source, "Checking " + archive_name + " cache completion status");
  const bool quarantine_unavailable = archive_selection_allows_quarantine(source, shard);
  const auto policy =
      quarantine_unavailable ? ImageGroupPolicy::AllowQuarantine : ImageGroupPolicy::Exact;
  if (auto proof = read_cached_image_group(image_root, completion, source_identity, expected_ids,
                                           policy, cancel_requested, trace)) {
    const auto available_ids = proof->available();
    bool healthy = true;
    BenchmarkCompletionWindow pixels(
        execution ? std::clamp<std::size_t>(execution->execution().workers() * 2, 2, 64) : 1);
    for (const auto id : available_ids) {
      pixels.make_room();
      const auto generation = execution ? execution->image_generation(image_root, id) : 0;
      publish_image({id});
      pixels.push(execution ? execution->image_completion(image_root, id)
                            : detail::CompileExecution::Completion{},
                  [&, id, generation](std::exception_ptr error) {
                    if (execution && execution->image_generation(image_root, id) != generation)
                      throw std::runtime_error("custom cached publication generation retired");
                    if (!error)
                      return;
                    try {
                      std::rethrow_exception(error);
                    } catch (const BenchmarkImageReadError&) {
                      healthy = false;
                      execution->retire_image(image_root, id);
                      invalidate_cached_image_proofs(image_root);
                      remove_cache_path(cached_image_path(image_root, id));
                    }
                  });
    }
    pixels.drain();
    if (healthy) {
      transfer_progress->images(source, artifact.artifact_id, expected_ids.size(),
                                source_total_images, *progress,
                                "Reusing cached " + archive_name + " images");
      return CachedImageDirectory{source_name,
                                  std::move(shard),
                                  image_root,
                                  source_identity,
                                  std::move(proof->digest),
                                  available_ids.size(),
                                  proof->image_bytes,
                                  true,
                                  std::move(proof->quarantined)};
    }
  }
  DownloadRequest request = make_download_request(cache, source_name, artifact);
  // Unknown source sizes keep the prior source-specific staging estimate.
  request.storage_estimate = artifact.expected_size ? 0 : kArchiveScratchBytes;
  std::optional<DownloadResult> retained =
      initial_download ? std::optional(*initial_download) : std::nullopt;
  std::exception_ptr last_error;
  const std::uint32_t extraction_attempts = 3U;
  for (std::uint32_t attempt = 1U; attempt <= extraction_attempts; ++attempt) {
    throw_if_benchmark_cancelled(cancel_requested);
    std::uint64_t attempt_reported = 0U;
    try {
      if (!retained) {
        progress->source_activity(source, "Downloading " + archive_name + " image archive with " +
                                              std::to_string(download_connections) +
                                              " download connections");
        retained = download_artifacts({request}, download_connections, cancel_requested,
                                      transfer_progress->sink(*progress), trace, {}, execution,
                                      source_handle, storage_reservations)
                       .front();
      }
      progress->source_activity(source, "Opening " + archive_name + " image archive");
      BenchmarkImageDecoder image_validator;
      CachedImageDirectory extracted = extract_selected_archive_images(ArchiveExtractionRequest{
        .archive_path = retained->path,
        .source_identity = source_identity,
        .output_root = image_root,
        .source = source_name,
        .shard = shard,
        .selected_image_ids = expected_ids,
        .image_id_parser = benchmark_archive_image_candidate,
        .cancel_requested = cancel_requested,
        .progress =
            [&](const std::uint64_t completed, const std::uint64_t) {
              if (completed < attempt_reported) {
                throw std::logic_error("archive attempt image progress regressed");
              }
              attempt_reported = completed;
              if (progress->transfer_observer_enabled()) {
                transfer_progress->images(source, artifact.artifact_id, completed,
                                          source_total_images, *progress,
                                          "Resolving " + archive_name + " selected images");
              }
              MMLTK_BENCHMARK_TRACE(trace, "benchmark.images.progress", {"source", source_name},
                                    {"shard", shard}, {"attempt", attempt},
                                    {"resolved_images", completed},
                                    {"total_images", expected_ids.size()});
            },
        .validator =
            [&](const std::uint64_t image_id, const std::span<const std::uint8_t> encoded) {
              if (!has_complete_image_markers(encoded)) {
                if (decode_probe && decode_probe->image_id == image_id && !quarantine_unavailable) {
                  throw RequiredImageDecodeError("required archive image " +
                                                 std::to_string(image_id) +
                                                 " remains incomplete after bounded repair");
                }
                throw std::runtime_error("selected archive image " + std::to_string(image_id) +
                                         " is not a complete JPEG or PNG");
              }
              try {
                if (decode_probe && decode_probe->image_id == image_id) {
                  return image_validator.read_header(encoded, decode_probe->expected_width,
                                                     decode_probe->expected_height);
                } else {
                  const auto dimensions = image_validator.read_header(encoded);
                  publication.geometry_ready(image_id, {dimensions.width, dimensions.height});
                  return dimensions;
                }
              } catch (const BenchmarkImageError& error) {
                if (decode_probe && decode_probe->image_id == image_id && !quarantine_unavailable) {
                  throw RequiredImageDecodeError(
                      "required archive image " + std::to_string(image_id) +
                      " remains undecodable after bounded repair: " + error.what());
                }
                throw InvalidImageError("selected archive image " + std::to_string(image_id) +
                                        ": " + error.what());
              }
            },
        .trace = trace,
        .quarantine_unavailable = quarantine_unavailable,
        .decompression_workers = decompression_workers,
        .activity =
            [&](const std::string_view activity) {
              progress->source_activity(source, archive_name + ": " + std::string(activity));
            },
        .completion_path = completion,
        .image_ready = publish_image,
        .execution = execution,
        .storage = storage_reservations,
        .parent_allowance = source_handle,
        .retain_encoded = !decode_probe.has_value(),
      });
      progress->source_activity(source,
                                "Retaining completed " + archive_name + " archive in cache");
      extracted.cache_hit = false;
      return extracted;
    } catch (const RequiredImageDecodeError&) {
      throw;
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const InsufficientCompileResources&) {
      throw;
    } catch (const detail::InsufficientStorage&) {
      throw;
    } catch (...) {
      last_error = std::current_exception();
      std::string failure_reason = "non-standard exception";
      try {
        std::rethrow_exception(last_error);
      } catch (const std::exception& error) {
        failure_reason = error.what();
      } catch (...) {
        failure_reason = "non-standard exception";
      }
      if (attempt_reported != 0U) {
        transfer_progress->images(source, artifact.artifact_id, 0, source_total_images, *progress,
                                  "Withdrawing failed " + archive_name + " attempt");
      }
      throw_if_benchmark_cancelled(cancel_requested);
      trace_download_failure(request, failure_reason, cancel_requested, trace);
      if (attempt == extraction_attempts) {
        break;
      }
      progress->source_activity(source, "Repairing " + archive_name + " extraction for retry " +
                                            std::to_string(attempt + 1U));
      invalidate_download_artifact(request, cancel_requested, trace, execution, source_handle);
      retained.reset();
      request.redownload = true;
      // The root is shared by selections. Archive corruption invalidates
      // proof metadata, not otherwise valid JPEGs retained in this root.
      invalidate_cached_image_proofs(image_root);
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.images.archive_retry", {"source", source_name},
                            {"shard", shard}, {"attempt", attempt}, {"reason", failure_reason});
    }
  }
  std::rethrow_exception(last_error);
}

/// Signals withdrawal of a required label generation before projection or assembly could finish.
class RetiredBenchmarkLabelGeneration : public std::runtime_error {
public:
  /// Retains the stage at which the original label generation became unusable.
  using std::runtime_error::runtime_error;
};

/// Accounts for source membership and accepted annotations after availability and label filtering.
struct SourceCompileCount {
  /// Identifies the dataset contributing this portion of the split.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
  /// Counts normalized images before quarantine and empty-label filtering.
  std::uint64_t selected_images = 0U;
  /// Counts image records appended to the split.
  std::uint64_t compiled_images = 0U;
  /// Counts stored instances across the appended images.
  std::uint64_t compiled_boxes = 0U;
  /// Counts rejected boxes reported by available label products.
  std::uint64_t dropped_boxes = 0U;
};

/// Returns whether to retry a failed read after repairing its source directory.
using BenchmarkImageRepair =
    std::function<bool(const std::filesystem::path&, const BenchmarkImageReadError&)>;

/// Requires sorted unique exclusions and appends settled labels in source order, rejecting
/// unavailable mandatory images and skipping optional images with no stored labels.
SourceCompileCount append_source_plan(
    BenchmarkCompilePipeline& execution, const BenchmarkImageRepair& repair,
    const NormalizedAnnotationReadView& index, std::span<const CachedImageDirectory> directories,
    std::span<const std::uint64_t> unavailable_image_ids, const bool require_every_image,
    PreparedBenchmarkSplit* split, BenchmarkSplitWriter& writer,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    std::uint64_t original_generation) {
  if (directories.empty()) {
    throw std::runtime_error("benchmark source has no cached image directories");
  }
  if (!std::ranges::is_sorted(unavailable_image_ids) ||
      std::ranges::adjacent_find(unavailable_image_ids) != unavailable_image_ids.end()) {
    throw std::runtime_error("benchmark unavailable image IDs must be sorted and unique");
  }
  const std::size_t source_base = split->sources.size();
  for (const CachedImageDirectory& directory : directories)
    split->sources.push_back({directory.path});
  std::array<std::size_t, 51> objects_shards{};
  objects_shards.fill(std::numeric_limits<std::size_t>::max());
  if (index.source == BenchmarkDatasetSource::kObjects365V2) {
    for (std::size_t directory_index = 0U; directory_index < directories.size();
         ++directory_index) {
      constexpr std::string_view prefix = "patch-";
      if (!std::string_view(directories[directory_index].shard).starts_with(prefix)) {
        throw std::runtime_error("Objects365 cache has an invalid shard identity");
      }
      std::uint32_t shard = 0U;
      const std::string_view number =
          std::string_view(directories[directory_index].shard).substr(prefix.size());
      const auto parsed = std::from_chars(number.data(), number.data() + number.size(), shard);
      if (parsed.ec != std::errc{} || parsed.ptr != number.data() + number.size() ||
          shard >= objects_shards.size() ||
          objects_shards[shard] != std::numeric_limits<std::size_t>::max()) {
        throw std::runtime_error("Objects365 cache shard map is invalid");
      }
      objects_shards[shard] = directory_index;
    }
  }

  /// Tracks one normalized image through asynchronous projection and ordered assembly.
  struct ImageLabels {
    /// Indexes the source directory within this component before adjusting the split offset.
    std::size_t local_source = 0;
    /// Borrows the annotation digest used to match a projection to its input.
    std::string_view dependency;
    /// Clears on quarantine or unrecoverable optional reads to skip assembly.
    bool available = true;
    /// Keeps the completed projection alive until its physical slot contributes to the plan.
    std::shared_ptr<const BenchmarkLabelChunk> product;
  };

  std::vector<ImageLabels> chunks(index.image_count());
  if (!unavailable_image_ids.empty()) {
    std::size_t missing = 0;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
      const auto id = index.image(i).source_image_id;
      while (missing < unavailable_image_ids.size() && unavailable_image_ids[missing] < id)
        ++missing;
      chunks[i].available =
          missing == unavailable_image_ids.size() || unavailable_image_ids[missing] != id;
    }
  }
  const auto publish = [&](std::size_t image_index) {
    throw_if_benchmark_cancelled(cancel_requested);
    const auto& image = index.image(image_index);
    if (!chunks[image_index].available) {
      if (require_every_image)
        throw std::runtime_error("required benchmark image is unavailable");
      return;
    }
    std::size_t local_source = 0;
    if (index.source == BenchmarkDatasetSource::kObjects365V2) {
      local_source = objects_shards[image.source_shard];
      if (local_source == std::numeric_limits<std::size_t>::max())
        throw std::runtime_error("Objects365 image references an unacquired shard");
    }
    if (local_source >= directories.size())
      throw std::runtime_error("benchmark component references an unacquired directory");
    auto& chunk = chunks[image_index];
    chunk.local_source = local_source;
    chunk.dependency = index.annotation_sha256;
    const auto& root = directories[local_source].path;
    if (!execution.has_image_labels(root, image.source_image_id, chunk.dependency,
                                    original_generation) &&
        !execution.labels_ready(execution.source_publication(root, {}, image.source_image_id),
                                image.source_image_id, BenchmarkLabelInput(index, image_index),
                                std::string(chunk.dependency), original_generation))
      throw RetiredBenchmarkLabelGeneration(
          "benchmark required label generation retired before admission");
  };
  // Completion order refills the bounded window. Canonical source order is
  // applied only after all selected physical label claims have settled.
  SourceCompileCount counts{index.source, index.image_count(), 0U, 0U};
  const auto collect = [&](std::size_t image_index) {
    auto& chunk = chunks[image_index];
    if (!chunk.available)
      return;
    const auto& image = index.image(image_index);
    const auto local_source = chunk.local_source;
    std::shared_ptr<const BenchmarkLabelChunk> product_owner;
    for (;;) {
      try {
        publish(image_index);
        product_owner =
            execution.wait_image_labels(directories[local_source].path, image.source_image_id,
                                        chunk.dependency, original_generation);
        break;
      } catch (const BenchmarkImageReadError& error) {
        if (!repair(directories[local_source].path, error)) {
          if (require_every_image)
            throw;
          chunk.available = false;
          return;
        }
      }
    }
    if (!product_owner)
      throw RetiredBenchmarkLabelGeneration(
          "benchmark required label generation retired before assembly");
    chunk.product = std::move(product_owner);
  };
  BenchmarkCompletionWindow labels(
      std::clamp<std::size_t>(execution.execution().workers() * 2, 2, 64));
  for (std::size_t i = 0; i < chunks.size(); ++i) {
    labels.make_room();
    publish(i);
    if (!chunks[i].available)
      continue;
    const auto& image = index.image(i);
    const auto& root = directories[chunks[i].local_source].path;
    auto completion =
        (!image.width || !image.height)
            ? execution.image_completion(root, image.source_image_id)
            : execution.label_completion(root, image.source_image_id, chunks[i].dependency);
    labels.push(std::move(completion), [&, i](std::exception_ptr) { collect(i); });
  }
  labels.drain();
  for (std::size_t image_index = 0; image_index < chunks.size(); ++image_index) {
    const auto& chunk = chunks[image_index];
    if (!chunk.available)
      continue;
    const auto& image = index.image(image_index);
    const auto local_source = chunk.local_source;
    const auto& product = *chunk.product;
    const auto physical_slot =
        execution.image_slot(directories[local_source].path, image.source_image_id);
    if (!physical_slot)
      throw std::logic_error("benchmark label product has no physical slot");
    const auto stored = writer.entry(*physical_slot);
    counts.dropped_boxes = common_math::checked_add(counts.dropped_boxes, product.dropped,
                                                    "benchmark dropped box count overflow");
    if (!stored.num_instances && !require_every_image)
      continue;
    EncodedImageRecord record{
      image.source_image_id,
      product.width,
      product.height,
      stored.num_instances,
      common_math::checked_cast<std::uint16_t>(source_base + local_source,
                                               "benchmark cached source index overflow"),
      (index.source == BenchmarkDatasetSource::kCoco2017       ? AnnotationSource::Coco
       : index.source == BenchmarkDatasetSource::kObjects365V2 ? AnnotationSource::Objects365
                                                               : AnnotationSource::OpenImages)};
    split->images.push_back(record);
    split->labels =
        common_math::checked_add(split->labels, static_cast<std::size_t>(stored.num_instances),
                                 "benchmark label count overflow");
    split->runs = common_math::checked_add(split->runs, static_cast<std::size_t>(stored.num_runs),
                                           "benchmark run count overflow");
    counts.compiled_images = common_math::checked_add(counts.compiled_images, 1U,
                                                      "benchmark compiled image count overflow");
    counts.compiled_boxes = common_math::checked_add(counts.compiled_boxes, stored.num_instances,
                                                     "benchmark compiled box count overflow");
  }
  return counts;
}

/// Creates an empty named split with the canonical COCO80 class order.
[[nodiscard]] PreparedBenchmarkSplit make_split(const std::string& name) {
  PreparedBenchmarkSplit split;
  split.name = name;
  split.class_names.reserve(coco80_class_names().size());
  for (const std::string_view class_name : coco80_class_names()) {
    split.class_names.emplace_back(class_name);
  }
  return split;
}

/// Estimates occupied bytes for square RGB floats, packed annotations, alignment and metadata with
/// overflow checks.
[[nodiscard]] std::uint64_t estimate_output_bytes(const std::uint64_t images,
                                                  const std::uint64_t boxes,
                                                  const std::uint32_t resolution,
                                                  const std::uint64_t mask_rle_pairs = 0U) {
  const auto stride = common_math::checked_multiply<std::size_t>(
      common_math::checked_multiply<std::size_t>(resolution, resolution,
                                                 "benchmark output resolution overflow"),
      3U * sizeof(float), "benchmark image stride overflow");
  const auto layout = compute_file_layout(
      common_math::checked_cast<std::uint32_t>(images, "benchmark image count overflow"), stride);
  const auto pixels =
      common_math::checked_multiply(images, static_cast<std::uint64_t>(layout.image_stride),
                                    "benchmark occupied pixels overflow");
  const auto labels =
      common_math::checked_add(common_math::checked_multiply(boxes, sizeof(PackedInstance),
                                                             "benchmark label estimate overflow"),
                               common_math::checked_multiply(mask_rle_pairs, sizeof(RLEPair),
                                                             "benchmark run estimate overflow"),
                               "benchmark annotation estimate overflow");
  const auto padding = common_math::checked_multiply(images, std::uint64_t{sizeof(RLEPair) - 1},
                                                     "benchmark label page estimate overflow");
  return common_math::checked_add(
      common_math::checked_add(pixels, labels, "benchmark occupied estimate overflow"),
      common_math::checked_add(
          padding, static_cast<std::uint64_t>(layout.index_size + sizeof(FileHeader) + PAGE_SIZE),
          "benchmark metadata estimate overflow"),
      "benchmark output estimate overflow");
}

/// Validates and synchronizes the staging directory, throwing with path context on failure.
void sync_directory(const CompiledPublicationDirectory& staging, const BenchmarkTraceSink& trace) {
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.directory_sync.started",
                        {"path", staging.path().string()});
  if (::fsync(staging.check_staging()) != 0)
    throw common_io::errno_error("cannot sync benchmark directory", staging.path().string());
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.directory_sync.completed",
                        {"path", staging.path().string()});
}

/// Checks cache separation from the physical output and any distinct publication destination.
void check_cache_paths(const std::filesystem::path& cache, const std::filesystem::path& physical,
                       const std::filesystem::path& publication) {
  detail::protect_compilation_paths(cache, physical);
  if (!publication.empty() && publication != physical)
    detail::protect_compilation_paths(cache, publication);
}

/// Rechecks staging and cache paths, sealing and publishing only when the compiler owns
/// publication.
void publish_dataset_directory(const BenchmarkCompilerConfig& config,
                               const std::filesystem::path& cache,
                               CompiledPublicationDirectory& staging, bool standalone,
                               common_concurrency::CancellationObservation cancellation,
                               const BenchmarkTraceSink& trace,
                               const std::optional<common_io::FileSnapshot>& produced) {
  check_cache_paths(cache, config.output_dir, config.publication_dir);
  staging.check_staging();
  if (!standalone)
    return;
  staging.seal({}, produced);
  const auto& output = staging.output();
  throw_if_benchmark_cancelled(cancellation);
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.publication.started", {"output", output.string()},
                        {"replacing", std::filesystem::exists(output)});
  const auto publication = staging.publish(config.overwrite, cancellation);
  if (publication && publication->replaced) {
    MMLTK_BENCHMARK_TRACE(
        trace, "benchmark.publication.old_generation_cleanup", {"path", staging.path().string()},
        {"removed", !publication->cleanup_error},
        {"error",
         publication->cleanup_error ? publication->cleanup_error.message() : std::string{}});
  }
}

/// Borrows the progress reporter only for observed legacy pixel writes.
[[nodiscard]] BenchmarkWriteProgressEvent legacy_pixel_progress(
    CompileFormat format, ProgressReporter& progress) noexcept {
  if (format != CompileFormat::Legacy12 || !progress.pixel_observer_enabled())
    return {};
  return BenchmarkWriteProgressEvent::bind(progress);
}

/// Binds a split and CPU assignment to their pipeline, checked staging path and ordinal journal.
[[nodiscard]] BenchmarkWriteRequest make_split_write_request(
    const PreparedBenchmarkSplit& split, std::size_t ordinal, const BenchmarkCompilerConfig& config,
    BenchmarkCompilePipeline& pipeline, std::span<const int> cpus,
    common_concurrency::CancellationObservation cancellation, BenchmarkWriteProgressEvent progress,
    const BenchmarkImageReadObserver& image_opened, tensor::Destinations& targets,
    CompiledPublicationDirectory& stage, const BenchmarkTraceSink& trace) {
  BenchmarkWriteRequest result{.split = split,
                               .output_path = stage.path() / (split.name + ".bin"),
                               .resolution = config.resolution,
                               .num_workers = static_cast<int>(pipeline.execution().workers()),
                               .worker_cpus = cpus,
                               .overwrite = false,
                               .cancel_requested = cancellation,
                               .progress = progress,
                               .perceptual_downscale = config.perceptual_downscale,
                               .resize_mode = config.resize_mode,
                               .resize_method = config.resize_method,
                               .image_opened = image_opened,
                               .execution = &pipeline,
                               .trace = trace};
  result.journal = targets.journal(ordinal, result.output_path, stage.check_staging());
  return result;
}

/// Reports planning as input verification and final writes as pixel work with optional throughput
/// tracing.
void write_split_with_progress(BenchmarkSplitWriter& writer, const BenchmarkWriteRequest& request,
                               ProgressReporter* progress, const BenchmarkTraceSink& trace,
                               bool planning) {
  if (planning) {
    progress->activity("Verifying cached " + request.split.name + " JPEG inputs");
    writer.write_remaining(request);
    return;
  }
  progress->phase(DatasetCompilePhase::Pixels);
  progress->activity("Decoding and resizing " + request.split.name + " JPEG pixels");
  const Clock::time_point started =
      trace.accepts("benchmark.pixel_compile.complete") ? Clock::now() : Clock::time_point{};
  writer.write_remaining(request);
  trace_benchmark_event(trace, "benchmark.pixel_compile.complete", [&] {
    const double elapsed_seconds = std::chrono::duration<double>(Clock::now() - started).count();
    return nlohmann::json{
      {"split", request.split.name},
      {"completed_images", request.split.images.size()},
      {"elapsed_seconds", elapsed_seconds},
      {"images_per_second", elapsed_seconds > 0.0
                                ? static_cast<double>(request.split.images.size()) / elapsed_seconds
                                : 0.0},
      {"eta_seconds", 0.0}};
  });
}

/// Serializes source category identifiers and names alongside their COCO80 destinations.
[[nodiscard]] nlohmann::json mapping_manifest() {
  nlohmann::json mappings;
  mappings["coco"] = nlohmann::json::array();
  for (const NumericCategoryMapping& mapping : coco_category_mappings()) {
    mappings["coco"].push_back({{"source_id", mapping.source_id},
                                {"source_name", mapping.expected_name},
                                {"target_id", mapping.target_id},
                                {"target_name", coco80_class_names()[mapping.target_id]}});
  }
  mappings["objects365"] = nlohmann::json::array();
  for (const NumericCategoryMapping& mapping : objects365_category_mappings()) {
    mappings["objects365"].push_back({{"source_id", mapping.source_id},
                                      {"source_name", mapping.expected_name},
                                      {"target_id", mapping.target_id},
                                      {"target_name", coco80_class_names()[mapping.target_id]}});
  }
  mappings["open_images"] = nlohmann::json::array();
  for (const StringCategoryMapping& mapping : open_images_category_mappings()) {
    mappings["open_images"].push_back({{"source_id", mapping.source_id},
                                       {"source_name", mapping.expected_name},
                                       {"target_id", mapping.target_id},
                                       {"target_name", coco80_class_names()[mapping.target_id]}});
  }
  return mappings;
}

/// Records the custom recipe's artifact origins and verification metadata for the manifest.
[[nodiscard]] nlohmann::json source_catalog_manifest(const CustomRecipeCatalog& catalog) {
  nlohmann::json artifacts = nlohmann::json::array();
  const auto append = [&](const CatalogArtifact& artifact) {
    nlohmann::json record{{"artifact_id", artifact.artifact_id},
                          {"url", artifact.url},
                          {"filename", artifact.filename},
                          {"expected_size", artifact.expected_size}};
    if (!artifact.expected_sha256.empty()) {
      record["expected_sha256"] = artifact.expected_sha256;
    }
    artifacts.push_back(std::move(record));
  };
  append(catalog.coco_annotations);
  append(catalog.coco_train_images);
  append(catalog.coco_val_images);
  append(catalog.objects_annotations);
  for (const CatalogArtifact& artifact : catalog.objects_images) {
    append(artifact);
  }
  append(catalog.open_images_boxes);
  append(catalog.open_images_classes);
  return nlohmann::json{
    {"artifacts", std::move(artifacts)},
    {"open_images_train_image_url_template", open_images_train_image_url_template()}};
}
}  // namespace

bool archive_selection_allows_quarantine(const BenchmarkDatasetSource source,
                                         const std::string_view split) noexcept {
  return source != BenchmarkDatasetSource::kCoco2017 || split == "train2017";
}

nlohmann::json benchmark_manifest(const BenchmarkCompilerConfig& config,
                                  const std::filesystem::path& cache_root, nlohmann::json facts) {
  facts["schema_version"] = 3U;
  facts["compiled_format_version"] = static_cast<std::uint32_t>(config.layout.format);
  facts["normalized_annotation_version"] = kNormalizedAnnotationIndexVersion;
  facts["resize_mode"] =
      config.resize_mode == mmltk::backend::imaging::resample::ImageResizeMode::Stretch
          ? "stretch"
          : "letterbox";
  facts["resampling"] = {{"method", mmltk::frameworks::reflection::enum_name(config.resize_method)},
                         {"perceptual_downscale", config.perceptual_downscale},
                         {"version", 1U}};
  facts["catalog_revision"] = kBenchmarkCatalogRevision;
  facts["mapping_revision"] = kBenchmarkMappingRevision;
  facts["resolution"] = config.resolution;
  facts["cache_root"] = cache_root.string();
  facts["mappings"] = mapping_manifest();
  if (config.selection.dataset != BenchmarkDatasetVariant::CocoCustom) {
    facts["source_catalog"] = {{"artifacts", facts.at("recipe").at("artifacts")}};
    if (config.selection.coconut_masks || config.selection.include_objects365 ||
        config.selection.validation != CoconutValidation::Stock)
      facts["mapping_revision"] = kCoconutNormalizationRevision;
    facts["mappings"].erase("objects365");
    facts["mappings"].erase("open_images");
  } else {
    if (!facts.contains("source_catalog"))
      facts["source_catalog"] = source_catalog_manifest(custom_recipe_catalog());
    facts["recipe"] = {{"dataset", "coco-custom"}};
  }
  return facts;
}

namespace {
/// Publishes both sealed splits and their manifest into checked staging, returning a coordinator
/// snapshot only for tensor output.
std::optional<common_io::FileSnapshot> publish_benchmark_outputs(
    const BenchmarkCompilerConfig& config, CompiledPublicationDirectory& stage,
    const std::filesystem::path& cache_root, nlohmann::json acquired,
    common_concurrency::CancellationObservation cancelled, BenchmarkCompilePipeline& pipeline,
    ProgressReporter& progress, const BenchmarkTraceSink& trace,
    std::array<BenchmarkSealedSplit, 2>& splits, tensor::Destinations& targets) {
  const auto& staging_dir = stage.path();
  stage.check_staging();
  auto facts = benchmark_manifest(config, cache_root, std::move(acquired));
  const bool tensor_output = config.layout.format == CompileFormat::Tensor13;
  const auto destination = staging_dir / "benchmark_manifest.json";
  const auto counts = [&](const TensorPublication& product) {
    facts["train"]["bytes"] = product.split_bytes.at(0);
    facts["val"]["bytes"] = product.split_bytes.at(1);
    facts["compiled_bytes"] = product.bytes;
    if (tensor_output || config.selection.dataset != BenchmarkDatasetVariant::CocoCustom)
      facts["projected_output_bytes"] = product.bytes;
  };
  if (!tensor_output) {
    TensorPublication product;
    for (auto& split : splits) {
      stage.check_staging();
      split.artifact.publish(split.info.path, cancelled,
                             detail::StagedArtifact::Publication::DurableReplace, false);
      const auto bytes = std::filesystem::file_size(split.info.path);
      product.split_bytes.push_back(bytes);
      product.bytes =
          common_math::checked_add(product.bytes, bytes, "benchmark compiled byte total overflow");
    }
    counts(product);
    write_json_atomically(destination, facts, cancelled, &pipeline.storage(),
                          stage.check_staging());
    return {};
  }
  // All variable recipe and source records are final. Only four decimal
  // byte counts remain. Reserve their maximum width once on the real ledger.
  counts({.bytes = UINT64_MAX, .split_bytes = {UINT64_MAX, UINT64_MAX}});
  const auto bound = facts.dump(2).size();
  detail::StorageReservationPool storage(destination, {}, &pipeline.storage());
  auto companion = detail::StagedArtifact::create(
      storage, destination, compiled_align_up(bound, PAGE_SIZE), "complete benchmark manifest",
      ".tmp.XXXXXX", 0644, stage.check_staging());
  std::string encoded;
  const auto admit = [&](const TensorPublication& product) {
    counts(product);
    encoded = facts.dump(2);
    if (encoded.size() > bound || product.bytes > config.layout.byte_budget ||
        encoded.size() > config.layout.byte_budget - product.bytes)
      throw detail::InsufficientStorage(
          "tensor object and benchmark manifest exceed configured byte budget");
    companion.preallocate(encoded.size());
    progress.phase(DatasetCompilePhase::Pixels);
    progress.activity("Materializing verified benchmark tensor rows");
    progress.pixels(0, product.images);
  };
  detail::TensorWorkers workers{pipeline.execution(), pipeline.files()};
  if (trace.accepts("compile.pixel"))
    workers.observe = [&](auto slot, const auto& selection, const auto& value) {
      trace_benchmark_event(trace, "compile.pixel", [&] {
        auto fields = benchmark_observation_fields(value);
        fields["slot"] = slot;
        fields["source"] = static_cast<unsigned>(selection.numeric.source.annotation);
        fields["image_id"] = selection.numeric.source.image_id;
        return fields;
      });
    };
  workers.completed = [&] {
    progress.pixel_completed();
  };
  workers.progress.verified = [&](auto done, auto total) {
    if (done)
      progress.tensor_verified(done, total);
  };
  const auto sealed = [&](std::size_t ordinal) {
    const auto& split = splits.at(ordinal);
    if (split.info.path.parent_path() != staging_dir)
      throw std::logic_error("benchmark split staging path changed");
    return detail::SealedTensorSplit{split.info.path.stem().string(), split.artifact, split.pixels};
  };
  const std::array inputs{sealed(0), sealed(1)};
  detail::PublicationLock output(staging_dir);
  stage.check_staging();
  if (!output.owns(staging_dir) || std::filesystem::exists(std::filesystem::symlink_status(
                                       staging_dir / tensor::coordinator_name)))
    throw std::runtime_error("benchmark staging directory changed before tensor publication");
  const auto product = detail::compile_tensor(
      inputs, {output, targets, pipeline.storage(), workers, [&] { progress.flush(); }, admit},
      cancelled);
  for (auto& split : splits)
    split.artifact = {};
  progress.phase(DatasetCompilePhase::Syncing, 0,
                 config.selection.dataset != BenchmarkDatasetVariant::CocoCustom ? 3 : 4);
  progress.activity("Writing benchmark manifest");
  pipeline.files()
      .submit({.work =
                   [&] {
                     stage.check_staging();
                     companion.file().pwrite_all(encoded.data(), encoded.size(), 0, nullptr,
                                                 cancelled);
                     companion.file().sync_data();
                     stage.check_staging();
                     companion.publish(destination, cancelled,
                                       detail::StagedArtifact::Publication::RenameAndSync);
                   },
               .bytes = encoded.size()})
      .wait();
  return product.coordinator;
}

/// Coordinates physical acquisition, label reconciliation and split sealing for COCO recipes,
/// rejecting empty required splits.
std::optional<common_io::FileSnapshot> compile_coconut_sources(
    const BenchmarkCompilerConfig& config, const BenchmarkCacheLayout& cache,
    const CoconutRecipeCatalog& catalog, bool explicit_catalog, BenchmarkCompilePipeline& pipeline,
    ProgressReporter& progress, CoconutFailureReport& failures,
    common_concurrency::CancellationObservation cancellation, const BenchmarkTraceSink& trace,
    const BenchmarkImageReadObserver& image_opened, CocoAnnotationInputObserver stock_input,
    const std::function<void(std::exception_ptr)>& fail,
    const std::function<void(BenchmarkDatasetSource, std::string_view)>& labels_started,
    const std::function<void()>& selection_started, tensor::Destinations& targets,
    CompiledPublicationDirectory& stage, bool standalone) {
  auto train = make_split("train"), validation = make_split("val");
  const auto pixel_progress = legacy_pixel_progress(config.layout.format, progress);
  const auto request = [&](const PreparedBenchmarkSplit& split, std::size_t ordinal) {
    return make_split_write_request(split, ordinal, config, pipeline, pipeline.execution().cpus(),
                                    cancellation, pixel_progress, image_opened, targets, stage,
                                    trace);
  };
  BenchmarkSplitWriter train_writer(request(train, 0), true),
      validation_writer(request(validation, 1), true);
  std::vector<AdmittedRecipeArchive> admitted;
  admitted.reserve(catalog.images.size());
  for (const auto& archive : catalog.images)
    admitted.push_back({archive, {}});
  std::mutex source_work_mutex;
  std::condition_variable source_work_changed;
  std::deque<std::pair<AdmittedRecipeArchive*, std::string>> source_work;
  for (auto& archive : admitted)
    source_work.emplace_back(&archive, std::string{});
  detail::StorageReservationPool storage(cache.root, storage_observer(trace), &pipeline.storage());
  CoconutPhysicalMembership membership(
      admitted, catalog, explicit_catalog, cache, storage, pipeline, cancellation,
      [&](CoconutEdition, const AdmittedRecipeArchive& archive, std::uint64_t id,
          std::uint64_t entries) {
        progress.transfers().images(archive.origin.artifact.source,
                                    archive.origin.artifact.artifact_id, entries, 0, progress);
        MMLTK_BENCHMARK_TRACE(trace, "benchmark.archive.image_ready",
                              {"artifact", archive.origin.artifact.artifact_id}, {"image_id", id},
                              {"entries", entries});
      },
      [&](AdmittedRecipeArchive& archive, std::string reason) {
        {
          const std::lock_guard lock(source_work_mutex);
          source_work.emplace_back(&archive, std::move(reason));
        }
        source_work_changed.notify_one();
      },
      trace);
  BenchmarkCompilePipeline::Attempt retire(pipeline);
  for (const auto source :
       {CoconutImageNamespace::CocoTrain, CoconutImageNamespace::CocoValidation,
        CoconutImageNamespace::Objects365V1, CoconutImageNamespace::Objects365V2}) {
    const bool val = source == CoconutImageNamespace::CocoValidation ||
                     source == CoconutImageNamespace::Objects365V1;
    pipeline.bind_source(
        membership.identity_root(source), val ? validation_writer : train_writer,
        (source == CoconutImageNamespace::CocoValidation &&
         config.selection.validation == CoconutValidation::Stock) ||
                (source == CoconutImageNamespace::CocoTrain && !config.selection.coconut_masks)
            ? AnnotationSource::Coco
            : coconut_annotation_source(source));
  }
  if (trace.accepts("benchmark.labels.placed"))
    pipeline.label_configuration(
        config.resolution, config.resize_mode, {},
        [&](const std::filesystem::path& root, std::uint64_t id) {
          const bool is_validation =
              root == membership.identity_root(CoconutImageNamespace::CocoValidation) ||
              root == membership.identity_root(CoconutImageNamespace::Objects365V1);
          MMLTK_BENCHMARK_TRACE(trace, "benchmark.labels.placed",
                                {"split", is_validation ? "val" : "train"}, {"image_id", id});
        });
  pipeline.membership_ready();
  if (progress.pixel_observer_enabled())
    progress.pixels(0, 0, false);
  std::mutex rejection_mutex;
  nlohmann::json omitted = nlohmann::json::array();
  const auto reject = [&](const CoconutPhysicalImage& image, std::string_view reason) {
    MMLTK_BENCHMARK_TRACE(
        trace, "benchmark.coconut.image_rejected", {"source", coconut_namespace_name(image.source)},
        {"image_id", image.image_id}, {"member", image.member}, {"reason", reason});
    failures.reject(image, image.image_id, "physical", 0, 0, reason);
    const std::lock_guard lock(rejection_mutex);
    omitted.push_back({{"source", coconut_namespace_name(image.source)},
                       {"image_id", image.image_id},
                       {"reason", reason}});
  };
  std::vector<std::jthread> sources;
  std::exception_ptr source_error;
  std::mutex source_error_mutex;
  // I/O controllers are independent of the CPU lane count. Even one assigned
  // CPU can consume a ready archive while another connection is held.
  const auto source_count = std::min<std::size_t>(kArchivePipelineConcurrency, admitted.size());
  auto annotations =
      acquire_coconut_recipe_inputs(cache, catalog, progress, catalog.releases.size(), cancellation,
                                    trace, pipeline.curl().limit(BenchmarkCurl::Class::Artifact),
                                    pipeline.execution().cpus(), fail, &pipeline);
  for (std::size_t lane = 0; lane < source_count; ++lane)
    sources.emplace_back([&](std::stop_token stop) {
      const std::stop_callback wake(stop, [&] {
        // Serialize the wake with the predicate check and atomic unlock-and-wait.
        const std::lock_guard lock(source_work_mutex);
        source_work_changed.notify_all();
      });
      try {
        for (;;) {
          std::pair<AdmittedRecipeArchive*, std::string> work;
          {
            std::unique_lock lock(source_work_mutex);
            source_work_changed.wait(lock,
                                     [&] { return stop.stop_requested() || !source_work.empty(); });
            if (stop.stop_requested())
              return;
            work = std::move(source_work.front());
            source_work.pop_front();
          }
          auto& archive = *work.first;
          bool replacement = false;
          const auto invalidate = [&](std::string_view reason) {
            const auto download_request =
                make_download_request(cache, benchmark_source_name(archive.origin.artifact.source),
                                      archive.origin.artifact);
            const bool matches_expected = failed_download_matches(
                archive.origin.artifact, [&] { return reason; }, cancellation, trace,
                [&](const auto& verify) {
                  auto lease = ArtifactLease::acquire_charged(
                      download_request.lock_path, cancellation, &pipeline.execution(),
                      CompileResources::handles(1, false, 1));
                  auto digest_handle = pipeline.execution().reserve(CompileResources::handles(1),
                                                                    lease->allowance());
                  return verify(archive.download);
                },
                &archive.download.path);
            if (matches_expected) {
              progress.warning("Rejected image in verified COCONut source " +
                               archive.origin.artifact.artifact_id + ": " + std::string(reason));
              membership.unavailable(archive);
              return false;
            }
            invalidate_download_artifact(download_request, cancellation, trace, &pipeline);
            replacement = true;
            return true;
          };
          if (work.second.empty()) {
            if (membership.consume(archive, reject, true))
              continue;
          } else if (!invalidate(work.second))
            continue;
          while (membership.can_retry(archive)) {
            try {
              auto download =
                  acquire_physical_archive(archive, cache, progress, progress.transfers(), storage,
                                           pipeline.curl().limit(BenchmarkCurl::Class::Artifact),
                                           cancellation, trace, &pipeline);
              membership.admitted(archive, std::move(download), replacement);
              membership.consume(archive, reject);
              break;
            } catch (const BenchmarkDownloadUnavailable& error) {
              progress.warning("Unavailable COCONut image source " +
                               archive.origin.artifact.artifact_id + ": " + error.what());
              membership.unavailable(archive);
              break;
            } catch (const BenchmarkArchiveError& error) {
              if (!membership.can_retry(archive)) {
                progress.warning("Rejected COCONut image source " +
                                 archive.origin.artifact.artifact_id + ": " + error.what());
                membership.unavailable(archive);
                break;
              }
              // A repair that is unavailable must retain readable rows from this input.
              // Generation withdrawal occurs only after replacement bytes are admitted.
              if (!invalidate(error.what()))
                break;
            }
          }
        }
      } catch (...) {
        {
          const std::lock_guard lock(source_error_mutex);
          if (!source_error)
            source_error = std::current_exception();
        }
        fail(std::current_exception());
      }
    });
  std::optional<CoconutRecipePreparation> recipe;
  try {
    recipe = prepare_coconut_recipe(config, cache, catalog, admitted, membership, progress,
                                    failures, pipeline.execution().workers(), cancellation, trace,
                                    annotations, &pipeline, {}, std::move(stock_input));
    for (const auto& split : recipe->stock_splits)
      for (const auto& image : split.index->images) {
        CoconutRecord record;
        record.image_id = image.source_image_id;
        record.file_name = std::format("{}/{:012}.jpg", split.index->split, image.source_image_id);
        record.namespace_hint = split.training ? CoconutImageNamespace::CocoTrain
                                               : CoconutImageNamespace::CocoValidation;
        try {
          (void)membership.resolve(
              split.training ? CoconutEdition::Small : CoconutEdition::RelabeledValidation, record);
        } catch (
            const CoconutPhysicalMembershipError&) { /* Final selection reports the unavailable image. */
        }
      }
  } catch (...) {
    fail(std::current_exception());
    sources.clear();
    annotations.reset();
    throw;
  }
  sources.clear();
  if (source_error)
    std::rethrow_exception(source_error);
  // Every producer has joined. Settle sibling claims before final selection so
  // an active conversion cannot later replace a replay or borrow its ordinal base.
  pipeline.drain();
  if (selection_started)
    selection_started();
  stage.check_staging();
  std::array<std::vector<std::uint32_t>, 2> selected;
  std::uint64_t rows_revisited = 0, settlement_batches = 0, settled_images = 0;
  BenchmarkCostSpan selection_cost(trace, BenchmarkCostKind::Selection, [&] {
    return nlohmann::json{{"rows_revisited", rows_revisited},
                          {"selected_train", selected[0].size()},
                          {"selected_validation", selected[1].size()},
                          {"stock_validation_generation",
                           recipe->stock_splits.empty() || recipe->stock_splits.back().training
                               ? 0
                               : recipe->stock_splits.back().generation},
                          {"settlement_batches", settlement_batches},
                          {"settled_images", settled_images}};
  });
  std::array<std::uint64_t, 2> boxes{}, runs{};
  std::map<BenchmarkDatasetSource, std::uint64_t> eligible_by_source;
  constexpr std::size_t settlement_capacity = 64;
  std::array<std::array<BenchmarkSplitWriter::LabelSettlement, settlement_capacity>, 2> settlements;
  std::array<std::size_t, 2> settlement_counts{};
  const auto settle = [&](bool val) {
    const auto count = std::exchange(settlement_counts[val], 0);
    if (!count)
      return;
    (val ? validation_writer : train_writer)
        .settle_labels(std::span(settlements[val]).first(count));
    if (trace.accepts("benchmark.cost.completed")) {
      ++settlement_batches;
      settled_images += count;
    }
  };
  // Draining callbacks borrow the batches, including while unwinding a failure.
  BenchmarkCompletionWindow restored(
      std::clamp<std::size_t>(pipeline.execution().workers() * 2, 2, 64));
  const auto select = [&](const NormalizedAnnotationReadView& index, std::size_t position,
                          const CoconutPhysicalImage& physical, const CoconutComponent* component,
                          std::uint64_t original_generation, bool val) {
    if (trace.accepts("benchmark.cost.completed"))
      ++rows_revisited;
    const auto& image = index.image(position);
    const auto physical_member = membership.find(physical.source, physical.image_id);
    if (!physical_member || *physical_member != physical) {
      reject(physical, "ambiguous or unverified physical identity");
      return;
    }
    const auto root = membership.identity_root(physical.source);
    auto& writer = val ? validation_writer : train_writer;
    const auto slot = pipeline.image_slot(root, physical.image_id);
    if (!slot || !writer.image_complete(*slot)) {
      reject(physical, "unreadable required pixels after bounded repair");
      return;
    }
    const auto actual = writer.dimensions(*slot);
    if (actual != std::pair{image.width, image.height}) {
      reject(physical, "annotation canvas contradicts the image header");
      return;
    }
    if (component && !component->required_labels_valid(position)) {
      reject(physical, "all required foreground labels were rejected");
      return;
    }
    restored.make_room();
    const auto dependency =
        component ? component->image_input_identity(position) : index.annotation_sha256;
    const auto retained =
        pipeline.has_image_labels(root, physical.image_id, dependency, original_generation);
    if (!retained &&
        !pipeline.labels_ready(
            pipeline.source_publication(root, {}, physical.image_id), physical.image_id,
            component ? component->labels(position) : BenchmarkLabelInput(index, position),
            dependency, original_generation,
            component && component->edition() == CoconutEdition::Large ? 2U : 1U))
      throw std::runtime_error("selected COCONut label generation retired before admission");
    const auto final_position = selected[val].size();
    selected[val].push_back(std::numeric_limits<std::uint32_t>::max());
    const auto source = physical.source == CoconutImageNamespace::Objects365V1
                            ? BenchmarkDatasetSource::kObjects365V1
                            : index.source;
    restored.push(
        pipeline.label_completion(root, physical.image_id, dependency),
        [&, root, physical, dependency, original_generation, retained, component, position, val,
         final_position, source, slot](std::exception_ptr error) {
          if (error)
            std::rethrow_exception(error);
          if (!pipeline.has_image_labels(root, physical.image_id, dependency, original_generation))
            throw std::logic_error(
                "selected COCONut label claim does not occupy its physical slot");
          auto& target = val ? validation_writer : train_writer;
          if (retained && component) {
            const auto base = component->compiled_ordinal_base(position);
            const auto incomplete = !component->source_ordinals_complete(position);
            if (base || incomplete) {
              auto& count = settlement_counts[val];
              settlements[val][count++] = {
                .slot = *slot, .ordinal_incomplete = incomplete, .ordinal_base = base};
              if (count == settlement_capacity)
                settle(val);
            }
          }
          const auto entry = target.entry(*slot);
          if (!entry.eligible()) {
            reject(physical, "required label product is unavailable");
            return;
          }
          selected[val][final_position] = *slot;
          ++eligible_by_source[source];
          boxes[val] += entry.num_instances;
          runs[val] += entry.num_runs;
        });
  };
  for (const auto& component : recipe->components) {
    if (labels_started)
      labels_started(component.index().source, component.index().split);
    const bool val = coconut_validation_component(component.edition());
    for (std::size_t position = 0; position < component.index().image_count(); ++position)
      select(component.index(), position, component.inventory_image(position).physical, &component,
             component.original_generation(), val);
  }
  for (const auto& split : recipe->stock_splits) {
    const NormalizedAnnotationReadView index(*split.index);
    const auto source =
        split.training ? CoconutImageNamespace::CocoTrain : CoconutImageNamespace::CocoValidation;
    if (labels_started)
      labels_started(index.source, index.split);
    for (std::size_t position = 0; position < index.image_count(); ++position) {
      const auto id = index.image(position).source_image_id;
      const auto* physical = membership.find(source, id);
      if (physical)
        select(index, position, *physical, nullptr, split.generation, !split.training);
      else
        reject({source, id, 0, {}, {}}, split.training ? "stock training image is unavailable"
                                                       : "stock validation image is unavailable");
    }
  }
  pipeline.drain();
  restored.drain();
  settle(false);
  settle(true);
  selection_cost.finish();
  for (auto& slots : selected)
    std::erase(slots, std::numeric_limits<std::uint32_t>::max());
  if (!catalog.releases.empty()) {
    const auto count = selected[0].size() + selected[1].size();
    progress.source_images(BenchmarkDatasetSource::kCoconut, count, count);
    progress.source_complete(BenchmarkDatasetSource::kCoconut, recipe->annotation_cache_hit);
  }
  for (const auto source :
       {BenchmarkDatasetSource::kCoco2017, BenchmarkDatasetSource::kObjects365V2,
        BenchmarkDatasetSource::kObjects365V1}) {
    std::uint64_t count = 0;
    bool cached = true, present = false;
    for (const auto& archive : admitted)
      if (archive.origin.artifact.source == source) {
        present = true;
        cached &= archive.download.cache_hit;
      }
    count = eligible_by_source[source];
    if (present) {
      progress.source_images(source, count, count);
      progress.source_complete(source, cached);
    }
  }
  progress.acquisition_complete();
  if (selected[0].empty() || selected[1].empty()) {
    if (config.selection.dataset == BenchmarkDatasetVariant::Coconut)
      throw std::runtime_error("required COCONut split contains no healthy samples");
    const bool training = selected[0].empty();
    const auto split = training ? "training" : "validation";
    const bool stock = training ? !config.selection.coconut_masks
                                : config.selection.validation == CoconutValidation::Stock;
    if (!stock && std::ranges::none_of(recipe->components, [&](const auto& component) {
          return coconut_validation_component(component.edition()) == !training;
        }))
      throw std::runtime_error(
          std::format("COCO {} split has no readable COCONut annotations", split));
    throw std::runtime_error(std::format("COCO {} split contains no healthy samples", split));
  }
  progress.pixels(
      config.layout.format == CompileFormat::Tensor13 ? 0 : selected[0].size() + selected[1].size(),
      selected[0].size() + selected[1].size());
  std::uint64_t rejected_objects = 0;
  for (const auto& component : recipe->components) {
    const auto& rejected = component.index().rejected;
    for (const auto count :
         {rejected.malformed_records, rejected.degenerate_boxes, rejected.unmapped_categories})
      rejected_objects =
          common_math::checked_add(rejected_objects, count, "COCONut rejection count overflow");
  }
  progress.rejected(rejected_objects, omitted.size());
  if (config.layout.format == CompileFormat::Legacy12)
    progress.phase(DatasetCompilePhase::Finalizing, 0, 2);
  auto sealed_splits = seal_benchmark_splits(pipeline, [&](std::size_t i) {
    auto seal_request = request(i ? validation : train, i);
    return (i ? validation_writer : train_writer).seal_slots(seal_request, selected[i]);
  });
  if (config.layout.format == CompileFormat::Legacy12)
    progress.phase(DatasetCompilePhase::Finalizing, 2, 2);
  if (config.layout.format == CompileFormat::Legacy12)
    progress.phase(DatasetCompilePhase::Syncing, 0, 3);
  if (config.layout.format == CompileFormat::Legacy12)
    progress.phase(DatasetCompilePhase::Syncing, 1, 3);
  nlohmann::json manifest{{"recipe", recipe->manifest},
                          {"sources", recipe->manifest["components"]},
                          {"image_cache", nlohmann::json::array()},
                          {"quarantined_images", std::move(omitted)}};
  std::uint64_t cached_image_bytes = 0;
  for (const auto& archive : admitted) {
    const auto facts = membership.summary(archive);
    cached_image_bytes = common_math::checked_add(cached_image_bytes, facts.image_bytes,
                                                  "COCONut cached image size overflow");
    manifest["image_cache"].push_back({{"source", facts.source},
                                       {"shard", facts.shard},
                                       {"images", facts.image_count},
                                       {"bytes", facts.image_bytes},
                                       {"cache_hit", facts.cache_hit},
                                       {"identity", facts.identity}});
  }
  manifest["cached_image_bytes"] = cached_image_bytes;
  for (std::size_t i = 0; i < 2; ++i) {
    const auto name = i ? "val" : "train";
    manifest[name] = {{"images", selected[i].size()},
                      {"boxes", boxes[i]},
                      {"mask_rle_pairs", runs[i]},
                      {"bytes", 0U}};
  }
  manifest["compiled_bytes"] = 0U;
  manifest["projected_output_bytes"] = manifest["compiled_bytes"];
  const auto published =
      publish_benchmark_outputs(config, stage, cache.root, std::move(manifest), cancellation,
                                pipeline, progress, trace, sealed_splits, targets);
  progress.phase(DatasetCompilePhase::Syncing, 2, 3);
  sync_directory(stage, trace);
  progress.phase(DatasetCompilePhase::Syncing, 3, 3);
  progress.phase(DatasetCompilePhase::Publishing, 0, 1);
  progress.flush();
  failures.flush();
  publish_dataset_directory(config, cache.root, stage, standalone, cancellation, trace, published);
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.publication.complete",
                        {"output", config.output_dir.string()});
  progress.phase(DatasetCompilePhase::Publishing, 1, 1);
  progress.flush();
  return published;
}
}  // namespace
}  // namespace benchmark_internal

std::optional<common_io::FileSnapshot> benchmark_internal::compile_benchmark_recipe(
    BenchmarkCompilerConfig config, const CoconutRecipeCatalog* explicit_catalog,
    const CustomRecipeCatalog* explicit_custom_catalog,
    const std::function<void(BenchmarkDatasetSource, std::string_view)>& source_labels_started,
    const BenchmarkImageReadObserver& image_opened, CompileExecutionLimits limits,
    CocoAnnotationInputObserver stock_input, const std::function<void()>& selection_started,
    const std::function<void(BenchmarkDatasetSource, std::string_view)>& source_images_acquired,
    CompiledPublicationDirectory* staging) {
  mmltk::backend::imaging::resample::RgbImageResizer::require_method(config.resize_method);
  if (!valid_benchmark_selection(config.selection))
    throw std::invalid_argument("invalid benchmark dataset selection");
  /// Exposes internal acquisition, progress and split helpers to the recipe entry point.
  using namespace benchmark_internal;
  config.selection = config.selection.effective();
  if (config.resize_mode != mmltk::backend::imaging::resample::ImageResizeMode::Stretch &&
      config.resize_mode != mmltk::backend::imaging::resample::ImageResizeMode::Letterbox)
    throw std::invalid_argument("invalid benchmark resize mode");
  if (config.resolution == 0U || config.resolution > MAX_IMAGE_EXTENT) {
    throw std::runtime_error("benchmark resolution exceeds the compiled coordinate format");
  }
  if (config.output_dir.empty()) {
    throw std::runtime_error("benchmark output directory must not be empty");
  }
  BenchmarkCompileCancellation cancellation_state(config.cancel_requested);
  const auto cancel_requested =
      mmltk::common::concurrency::CancellationObservation::Borrow(cancellation_state);
  try {
    /// Interrupts the current session if scope exit begins unwinding a new exception.
    struct StopFailedAttempt {
      /// Borrows the cancellation owner through the guarded attempt.
      BenchmarkCompileCancellation& cancellation;
      /// Records the exception depth before this portion of compilation begins.
      int exceptions = std::uncaught_exceptions();

      /// Wakes outstanding work on failure before its owners start joining.
      ~StopFailedAttempt() {
        if (std::uncaught_exceptions() > exceptions)
          cancellation.cancel();
      }
    };

    const BenchmarkTraceSink trace = make_trace_sink(config.trace);
    const bool coconut = config.selection.dataset != BenchmarkDatasetVariant::CocoCustom;
    const auto coconut_catalog =
        coconut ? (explicit_catalog ? *explicit_catalog : coconut_recipe_catalog(config.selection))
                : CoconutRecipeCatalog{};
    std::vector<BenchmarkDatasetSource> participating;
    if (coconut) {
      participating.push_back(BenchmarkDatasetSource::kCoco2017);
      if (config.selection.include_objects365)
        participating.push_back(BenchmarkDatasetSource::kObjects365V2);
      if (!coconut_catalog.releases.empty())
        participating.push_back(BenchmarkDatasetSource::kCoconut);
      if (config.selection.validation == CoconutValidation::Coconut)
        participating.push_back(BenchmarkDatasetSource::kObjects365V1);
    }
    ProgressReporter progress(
        std::move(config.progress), trace, participating,
        [&](std::exception_ptr error) { cancellation_state.fail(std::move(error)); });
    progress.phase(DatasetCompilePhase::Planning);
    progress.activity("Resolving benchmark output path");
    config.output_dir = std::filesystem::absolute(config.output_dir).lexically_normal();
    if (config.output_dir.filename().empty())
      config.output_dir = config.output_dir.parent_path();
    if (config.output_dir == config.output_dir.root_path()) {
      throw std::runtime_error("benchmark output directory must not be the filesystem root");
    }
    const std::filesystem::path output_parent = config.output_dir.parent_path().empty()
                                                    ? std::filesystem::path{"."}
                                                    : config.output_dir.parent_path();
    if (config.cache_dir.empty()) {
      if (const char* root = std::getenv("MMLTK_BENCHMARK_DATASET_CACHE_ROOT");
          root != nullptr && root[0] != '\0') {
        config.cache_dir = root;
      }
    }
    if (config.cache_dir.empty()) {
      config.cache_dir = "./.cache/benchmark-dataset/v1";
    }
    const std::filesystem::path normalized_cache_root =
        std::filesystem::weakly_canonical(std::filesystem::absolute(config.cache_dir));
    const std::filesystem::path normalized_output =
        std::filesystem::weakly_canonical(config.output_dir);
    if (!config.publication_dir.empty())
      config.publication_dir = std::filesystem::absolute(config.publication_dir).lexically_normal();
    trace_benchmark_event(trace, "benchmark.compile.paths", [&] {
      const TracePath cache_path = project_trace_path(normalized_cache_root.native());
      const TracePath output_path = project_trace_path(normalized_output.native());
      return nlohmann::json{{"cache_root", cache_path.text},
                            {"output_root", output_path.text},
                            {"cache_root_truncated", cache_path.truncated},
                            {"output_root_truncated", output_path.truncated},
                            {"cache_root_utf8_replaced", cache_path.utf8_replaced},
                            {"output_root_utf8_replaced", output_path.utf8_replaced}};
    });
    try {
      check_cache_paths(config.cache_dir, config.output_dir, config.publication_dir);
      // Cache creation uses the resolved root even if the original name changes
      // while the compiler delivers its path observation.
      if (normalized_cache_root != config.cache_dir)
        check_cache_paths(normalized_cache_root, config.output_dir, config.publication_dir);
    } catch (const std::invalid_argument&) {
      throw std::runtime_error("benchmark output and cache directories must not overlap");
    }
    if (staging && (config.publication_dir.empty() ||
                    detail::publication_path(config.publication_dir) != staging->output() ||
                    !std::filesystem::is_directory(config.output_dir) ||
                    !std::filesystem::is_empty(config.output_dir)))
      throw std::runtime_error("invalid private benchmark staging directory");
    if (!valid_compile_output(config.layout))
      throw std::invalid_argument("invalid benchmark output layout");
    auto admitted = staging ? staging->take_destinations(config.output_dir, config.layout)
                            : tensor::Destinations(config.layout);
    detail::protect_destinations(admitted, config.output_dir);
    if (!config.publication_dir.empty())
      detail::protect_destinations(admitted, config.publication_dir);
    detail::protect_destinations(admitted, config.cache_dir);
    if (normalized_cache_root != config.cache_dir)
      detail::protect_destinations(admitted, normalized_cache_root);
    progress.activity("Preparing benchmark output directory");
    std::filesystem::create_directories(output_parent);
    progress.activity("Preparing benchmark cache");
    const BenchmarkCacheLayout cache = BenchmarkCacheLayout::create(normalized_cache_root);
    CoconutFailureReport coconut_failures(cache.root, progress);
    progress.activity("Waiting for benchmark output lock");
    ArtifactLease output_lease = ArtifactLease::acquire(
        normalized_output.parent_path() / ".cache" / "benchmark-dataset" / "v1" / "locks" /
            ("output-" + output_lock_identity(normalized_output) + ".lock"),
        cancel_requested);
    progress.activity("Validating benchmark output destination");
    if (std::filesystem::exists(config.output_dir)) {
      const std::filesystem::file_status status =
          std::filesystem::symlink_status(config.output_dir);
      if (!std::filesystem::is_directory(status)) {
        throw std::runtime_error("benchmark output path exists and is not a directory");
      }
      if (!config.overwrite && !std::filesystem::is_empty(config.output_dir)) {
        throw std::runtime_error("benchmark output directory is not empty; use --overwrite");
      }
    }
    config.num_workers = config.num_workers > 0
                             ? config.num_workers
                             : std::max(1, static_cast<int>(std::thread::hardware_concurrency()));
    const std::size_t effective_num_workers =
        std::min<std::size_t>(common_math::checked_cast<std::size_t>(
                                  config.num_workers, "benchmark effective worker count overflow"),
                              common_system::allowed_cpu_set().size());
    config.num_workers = common_math::checked_cast<int>(
        effective_num_workers, "benchmark effective worker count overflow");
    auto compile_cpus = common_system::allowed_cpu_set();
    limits.workspace_plan =
        std::make_shared<detail::CompileWorkspacePlan>(detail::compile_workspace_plan(
            effective_num_workers, config.resolution, config.perceptual_downscale,
            !coconut_catalog.releases.empty() ? kParquetPoolBytes : 0, limits.transient_bytes,
            BenchmarkEncodedImage::normal_window_bytes, config.resize_method));
    BenchmarkCompilePipeline pipeline(effective_num_workers, compile_cpus, limits, cancel_requested,
                                      trace);
    const auto cancellation_binding = cancellation_state.bind_execution(pipeline.execution());
    compile_cpus.assign(pipeline.execution().cpus().begin(), pipeline.execution().cpus().end());
    std::function<void(const std::filesystem::path&, std::uint64_t, const BenchmarkLabelWorkspace&)>
        observe_label_projection;
    std::function<void(const std::filesystem::path&, std::uint64_t)> observe_label_write;
    if (trace.accepts("benchmark.labels.projection_started")) {
      observe_label_projection = [&](const auto& root, auto id,
                                     const BenchmarkLabelWorkspace& workspace) {
        MMLTK_BENCHMARK_TRACE(trace, "benchmark.labels.projection_started", {"root", root.string()},
                              {"image_id", id},
                              {"retained_workspace_bytes", workspace.retained_bytes()});
      };
    }
    if (trace.accepts("benchmark.labels.slot_written"))
      observe_label_write = [&](const auto& root, auto id) {
        MMLTK_BENCHMARK_TRACE(trace, "benchmark.labels.slot_written", {"root", root.string()},
                              {"image_id", id});
      };
    pipeline.label_configuration(config.resolution, config.resize_mode,
                                 std::move(observe_label_projection),
                                 std::move(observe_label_write));
    // Inventory, annotation prerequisites, prefetched archives and later repair
    // may retain source leases before their first transfer. Protect their shared
    // fixed transport once, before any of those dependent producers are admitted.
    auto source_transport = pipeline.curl().channel(BenchmarkCurl::Class::Artifact,
                                                    cancel_requested, archive_image_resources());
    const auto fail_compile = [&](std::exception_ptr error) {
      cancellation_state.fail(std::move(error));
    };
    const auto custom_catalog = explicit_custom_catalog ? *explicit_custom_catalog
                                : coconut               ? CustomRecipeCatalog{}
                                                        : custom_recipe_catalog();
    std::optional<CompiledPublicationDirectory> staging_owner;
    if (!staging)
      staging_owner.emplace(config.output_dir, std::move(admitted), ".", ".benchmark.tmp.XXXXXX",
                            "cannot create benchmark dataset staging directory");
    auto& stage = staging_owner ? *staging_owner : *staging;
    const auto& staging_dir = stage.path();
    auto targets = staging_owner ? staging_owner->take_destinations(staging_dir, config.layout)
                                 : std::move(admitted);
    if (coconut) {
      return compile_coconut_sources(config, cache, coconut_catalog, explicit_catalog != nullptr,
                                     pipeline, progress, coconut_failures, cancel_requested, trace,
                                     image_opened, std::move(stock_input), fail_compile,
                                     source_labels_started, selection_started, targets, stage,
                                     staging_owner.has_value());
    }
    auto& physical_progress = progress.transfers();
    CompileAllowance preparation_allowance;
    constexpr std::size_t input_budget = 2;
    CustomRecipePreparation custom{};

    /// Transfers early COCO acquisition state once into selection-aware archive handling.
    struct PrefetchedArchive {
      /// Carries an already resolved archive transfer when prefetch acquired the artifact.
      std::optional<DownloadResult> download{};
      /// Shares the charged extraction lock across prefetch and final selection.
      std::shared_ptr<ArtifactLease> lease{};
      /// Holds an early extraction only when its selected IDs match final membership.
      std::optional<CachedImageDirectory> images{};
    };

    std::mutex archive_readiness_mutex;
    std::array<std::future<PrefetchedArchive>, 2> custom_transfers;
    StopFailedAttempt stop_failed_attempt{cancellation_state};
    if (progress.pixel_observer_enabled())
      progress.pixels(0, 0, false);
    auto train = make_split("train"), validation = make_split("val");
    const auto pixel_progress = legacy_pixel_progress(config.layout.format, progress);
    const auto train_request =
        make_split_write_request(train, 0, config, pipeline, compile_cpus, cancel_requested,
                                 pixel_progress, image_opened, targets, stage, trace);
    const auto validation_request =
        make_split_write_request(validation, 1, config, pipeline, compile_cpus, cancel_requested,
                                 pixel_progress, image_opened, targets, stage, trace);
    BenchmarkSplitWriter train_writer(train_request, true),
        validation_writer(validation_request, true);
    BenchmarkCompilePipeline::Attempt retire_pixels(pipeline);
    StopFailedAttempt stop_pixel_attempt{cancellation_state};
    pipeline.membership_ready();
    pipeline.bind_source(cache.source_images("coco") / "train2017", train_writer,
                         AnnotationSource::Coco);
    pipeline.bind_source(cache.source_images("coco") / "val2017", validation_writer,
                         AnnotationSource::Coco);
    pipeline.bind_source(cache.source_images("open-images") / "train", train_writer,
                         AnnotationSource::OpenImages);
    for (std::size_t shard = 0; shard < custom_catalog.objects_images.size(); ++shard)
      pipeline.bind_source(cache.source_images("objects365") / ("patch-" + std::to_string(shard)),
                           train_writer, AnnotationSource::Objects365);
    /// Indexes independent label plans in the custom train and validation recipe.
    enum class Position : std::size_t {
      /// Places COCO first when merging training metadata.
      CocoTrain,
      /// Collects all Objects365 patches into the second training component.
      Objects,
      /// Appends Open Images after the other training components.
      OpenImages,
      /// Keeps mandatory COCO validation independent of training readiness.
      Validation,
      /// Sets the plan count and progress denominator for the four independently tracked
      /// components.
      Count
    };
    constexpr auto kLabelPlanCount = std::to_underlying(Position::Count);
    constexpr std::array training{Position::CocoTrain, Position::Objects, Position::OpenImages};
    const auto position_for = [](BenchmarkDatasetSource source, std::string_view split) {
      if (source == BenchmarkDatasetSource::kCoco2017)
        return split == "val2017" ? Position::Validation : Position::CocoTrain;
      return source == BenchmarkDatasetSource::kObjects365V2 ? Position::Objects
                                                             : Position::OpenImages;
    };
    progress.label_plans(kLabelPlanCount);
    const auto publish_selected_labels = [&](const NormalizedAnnotationReadView& index) {
      progress.label_plan_started(std::to_underlying(position_for(index.source, index.split)));
      if (source_labels_started)
        source_labels_started(index.source, index.split);
      BenchmarkCompletionWindow labels(
          std::clamp<std::size_t>(pipeline.execution().workers() * 2, 2, 64));
      for (std::size_t position = 0; position < index.image_count(); ++position) {
        const auto& image = index.image(position);
        if (!image.width || !image.height)
          continue;
        throw_if_benchmark_cancelled(cancel_requested);
        labels.make_room();
        const auto root = index.source == BenchmarkDatasetSource::kCoco2017
                              ? cache.source_images("coco") / index.split
                          : index.source == BenchmarkDatasetSource::kObjects365V2
                              ? cache.source_images("objects365") /
                                    ("patch-" + std::to_string(image.source_shard))
                              : cache.source_images("open-images") / "train";
        const auto id = image.source_image_id;
        const auto generation = pipeline.image_generation(root, id);
        // Acquisition can retire a damaged image while these early labels run.
        // Required assembly replays missing labels after that source settles.
        if (!pipeline.labels_ready(pipeline.source_publication(root, {}, id), id,
                                   BenchmarkLabelInput(index, position), index.annotation_sha256))
          continue;
        labels.push(pipeline.label_completion(root, id, index.annotation_sha256),
                    [&, root, id, generation](std::exception_ptr error) {
                      throw_if_benchmark_cancelled(cancel_requested);
                      if (error && pipeline.image_generation(root, id) == generation)
                        std::rethrow_exception(error);
                    });
      }
      labels.drain();
    };
    const auto custom_transfer_budget = input_budget;
    if (custom_transfer_budget) {
      // Prefetched leases may wait for metadata to select images. Reserve that
      // metadata's existing envelope before either prefetch can retain capacity.
      preparation_allowance = pipeline.execution().reserve(annotation_preparation_resources());
      // These two source controllers wait on I/O and lifecycle custody. CPU
      // parsing remains in the pipeline; a CPU-clamped pool would serialize
      // independent sources when the compile owns a single CPU lane.
      for (std::size_t source = 0; source < 2; ++source)
        custom_transfers[source] = std::async(std::launch::async, [&, source] {
          try {
            const std::string shard = source ? "val2017" : "train2017";
            const auto root = cache.source_images("coco") / shard;
            // A proof allows the selection-aware owner to admit a warm group without
            // requiring its original archive to remain present.
            if (std::filesystem::is_regular_file(root / ".complete.json"))
              return PrefetchedArchive{};
            auto lease = ArtifactLease::acquire_charged(
                cache.locks / ("coco-" + shard + ".images.lock"), cancel_requested,
                &pipeline.execution(), archive_image_resources());
            const auto request = make_download_request(
                cache, "coco",
                source ? custom_catalog.coco_val_images : custom_catalog.coco_train_images);
            auto download =
                download_artifacts({request}, pipeline.curl().limit(BenchmarkCurl::Class::Artifact),
                                   cancel_requested, physical_progress.sink(progress), trace, {},
                                   &pipeline, lease->allowance())
                    .front();
            MMLTK_BENCHMARK_TRACE(trace, "benchmark.archive.prefetched",
                                  {"path", download.path.string()}, {"shard", shard});
            throw_if_benchmark_cancelled(cancel_requested);
            return PrefetchedArchive{std::move(download), std::move(lease)};
          } catch (...) {
            fail_compile(std::current_exception());
            throw;
          }
        });
    }
    std::array<std::vector<std::uint64_t>, 2> early_coco_ids;
    std::array<bool, 2> early_coco_ready{};
    std::array<std::future<CachedImageDirectory>, 2> early_coco_images;
    StopFailedAttempt stop_early_inputs{cancellation_state};
    const auto start_coco_images = [&](const NormalizedAnnotationReadView& index,
                                       std::size_t source) {
      if (early_coco_images[source].valid())
        return;
      early_coco_ids[source] = image_ids(index);
      early_coco_images[source] = std::async(std::launch::async, [&, source] {
        /// Signals early COCO completion on both success and exception so selection can consume the
        /// future.
        struct Ready {
          /// Borrows the lock shared by the archive readiness scan.
          std::mutex& mutex;
          /// References the completion flag for this COCO split.
          bool& ready;
          /// Borrows the compile owner for waking blocked archive selection.
          BenchmarkCompilePipeline& pipeline;
          /// Sets readiness under lock before issuing a local scheduler notification.
          ~Ready() {
            {
              const std::lock_guard lock(mutex);
              ready = true;
            }
            pipeline.execution().notify_change(CompileChange::Local);
          }
        } ready{archive_readiness_mutex, early_coco_ready[source], pipeline};
        try {
          auto prefetched = custom_transfers[source].valid() ? custom_transfers[source].get()
                                                             : PrefetchedArchive{};
          detail::StorageReservationPool storage(cache.root, storage_observer(trace),
                                                 &pipeline.storage());
          return acquire_archive_images(
              cache, BenchmarkDatasetSource::kCoco2017, source ? "val2017" : "train2017",
              early_coco_ids[source],
              source ? custom_catalog.coco_val_images : custom_catalog.coco_train_images,
              cancel_requested, &progress, &progress.transfers(), &storage,
              custom_catalog.coco_train_images_count + custom_catalog.coco_validation_images_count,
              1, pipeline.curl().limit(BenchmarkCurl::Class::Artifact), trace, {},
              prefetched.download ? &*prefetched.download : nullptr, std::move(prefetched.lease),
              &pipeline);
        } catch (...) {
          fail_compile(std::current_exception());
          throw;
        }
      });
    };
    {
      const auto preparation_budget = effective_num_workers;
      custom = prepare_custom_recipe(
          config, cache, custom_catalog, progress, preparation_budget, cancel_requested, trace,
          std::span(compile_cpus).last(preparation_budget), &pipeline,
          std::move(preparation_allowance),
          [&](CocoAnnotationSplit split) {
            const auto root =
                cache.source_images("coco") / (split.training ? "train2017" : "val2017");
            pipeline.original_generation(root, split.generation, !split.index);
            if (split.index) {
              const NormalizedAnnotationReadView index(std::move(*split.index));
              start_coco_images(index, split.training ? 0 : 1);
              publish_selected_labels(index);
            }
          },
          publish_selected_labels);
    }
    auto& coco_train_index_path = custom.coco_train_index_path;
    auto& coco_val_index_path = custom.coco_val_index_path;
    auto& objects_index_path = custom.objects_index_path;
    auto& open_images_index_path = custom.open_images_index_path;
    auto& coco_train = custom.coco_train;
    auto& coco_val = custom.coco_val;
    auto& objects = custom.objects;
    auto& open_images = custom.open_images;
    auto& coco_indexes_cache_hit = custom.coco_indexes_cache_hit;
    auto& objects_index_cache_hit = custom.objects_index_cache_hit;
    auto& open_images_index_cache_hit = custom.open_images_index_cache_hit;
    auto& combined_sampling = custom.combined_sampling;
    auto& objects_sampling = custom.objects_sampling;
    auto& open_images_sampling = custom.open_images_sampling;
    auto& sampling_object_artifacts = custom.sampling_object_artifacts;
    std::uint64_t selected_train_images = 0, selected_val_images = 0, selected_train_labels = 0,
                  selected_val_labels = 0;
    std::uint64_t train_masks = 0, val_masks = 0;
    const auto count_index = [&](const NormalizedAnnotationReadView& index, bool is_validation) {
      auto& images = is_validation ? selected_val_images : selected_train_images;
      auto& labels = is_validation ? selected_val_labels : selected_train_labels;
      auto& masks = is_validation ? val_masks : train_masks;
      images = common_math::checked_add(images, index.image_count(),
                                        "benchmark selected image count overflow");
      labels = common_math::checked_add(labels, index.box_count(),
                                        "benchmark selected label count overflow");
      masks = common_math::checked_add(masks, index.run_count(),
                                       "benchmark selected mask count overflow");
    };
    std::vector<std::uint64_t> archive_sizes;
    {
      count_index(*coco_train, false);
      count_index(*objects, false);
      count_index(*open_images, false);
      count_index(*coco_val, true);
      archive_sizes = {custom_catalog.coco_train_images.expected_size,
                       custom_catalog.coco_val_images.expected_size};
      for (const auto shard : combined_sampling.objects365_shards)
        archive_sizes.push_back(sampling_object_artifacts.at(shard).expected_size);
    }
    const auto selected_total_images = common_math::checked_add(
        selected_train_images, selected_val_images, "benchmark image count overflow");
    if (progress.pixel_observer_enabled())
      progress.pixels(config.layout.format == CompileFormat::Tensor13
                          ? 0
                          : train_writer.completed() + validation_writer.completed(),
                      selected_total_images);
    const auto projected_output_bytes =
        common_math::checked_add(estimate_output_bytes(selected_train_images, selected_train_labels,
                                                       config.resolution, train_masks),
                                 estimate_output_bytes(selected_val_images, selected_val_labels,
                                                       config.resolution, val_masks),
                                 "benchmark projected output overflow");
    std::uint64_t retained_archive_bytes = 0U;
    for (const std::uint64_t archive_size : archive_sizes) {
      retained_archive_bytes = common_math::checked_add(
          retained_archive_bytes, archive_size, "benchmark archive cache estimate overflow");
    }
    const std::uint64_t projected_cache = common_math::checked_add(
        common_math::checked_multiply(selected_total_images, kEstimatedJpegBytes,
                                      "benchmark cache estimate overflow"),
        common_math::checked_add(retained_archive_bytes, 0U,
                                 "benchmark annotation cache estimate overflow"),
        "benchmark cache estimate overflow");
    MMLTK_BENCHMARK_TRACE(trace, "benchmark.storage.projection",
                          {"cache_bytes_upper_bound", projected_cache},
                          {"compiled_output_bytes", projected_output_bytes},
                          {"selected_images", selected_total_images});
    progress.projected(projected_output_bytes);
    progress.activity("Checking projected benchmark storage");
    require_storage(cache.root, projected_cache, "benchmark image cache and active archives",
                    trace);
    const auto retained_allocation =
        train_writer.allocated_bytes() + validation_writer.allocated_bytes();
    if (config.layout.format == CompileFormat::Legacy12)
      require_storage(output_parent,
                      projected_output_bytes > retained_allocation
                          ? projected_output_bytes - retained_allocation
                          : 0,
                      "benchmark pixels and currently admitted annotations", trace);
    progress.phase(DatasetCompilePhase::Extracting);
    if (selection_started)
      selection_started();
    stage.check_staging();
    auto& image_transfer_progress = progress.transfers();
    detail::StorageReservationPool cache_storage_reservations(cache.root, storage_observer(trace),
                                                              &pipeline.storage());
    std::vector<QuarantinedImage> quarantined;
    const std::vector<std::uint64_t> coco_train_ids = image_ids(*coco_train);
    const std::vector<std::uint64_t> coco_val_ids = image_ids(*coco_val);
    const std::uint64_t coco_selected_images = common_math::checked_add(
        coco_train_ids.size(), coco_val_ids.size(), "COCO selected image count overflow");
    const std::vector<CatalogArtifact> object_artifacts = custom_catalog.objects_images;

    /// Groups selected image IDs by the physical archive that supplies them.
    struct ArchiveTask {
      /// Determines the cache namespace and source progress totals.
      BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
      /// Names the COCO split or Objects365 patch under the image cache.
      std::string shard;
      /// Lists the selected source IDs to resolve under this extraction lock.
      std::vector<std::uint64_t> image_ids;
      /// Carries the catalog download and verification requirements for this group.
      CatalogArtifact artifact;
      /// Maps normalized shard references to stable physical source slots.
      std::uint16_t numeric_shard = 0;
      /// Locates the extracted images and identifies their repair task.
      std::filesystem::path root{};
      /// Indexes the stable cache directory within this source plan.
      std::size_t directory = 0;
    };

    std::vector<ArchiveTask> archive_tasks;
    {
      archive_tasks.reserve(object_artifacts.size() + 2U);
      archive_tasks.push_back(ArchiveTask{BenchmarkDatasetSource::kCoco2017, "train2017",
                                          coco_train_ids, custom_catalog.coco_train_images});
      archive_tasks.push_back(ArchiveTask{BenchmarkDatasetSource::kCoco2017, "val2017",
                                          coco_val_ids, custom_catalog.coco_val_images});
      std::vector<std::vector<std::uint64_t>> shard_ids(object_artifacts.size());
      for (const auto& image : objects->images())
        if (image.source_shard < shard_ids.size())
          shard_ids[image.source_shard].push_back(image.source_image_id);
      for (std::size_t shard = 0U; shard < object_artifacts.size(); ++shard) {
        const std::uint16_t numeric_shard =
            common_math::checked_cast<std::uint16_t>(shard, "Objects365 shard index overflow");
        auto ids = std::move(shard_ids[shard]);
        if (!ids.empty()) {
          archive_tasks.push_back(ArchiveTask{BenchmarkDatasetSource::kObjects365V2,
                                              "patch-" + std::to_string(shard), std::move(ids),
                                              object_artifacts[shard], numeric_shard});
        }
      }
    }
    if (archive_tasks.empty())
      throw std::runtime_error("benchmark recipe has no physical image membership");
    std::map<BenchmarkDatasetSource, std::uint64_t> source_totals;

    /// Coordinates physical acquisition with independent label preparation for one normalized
    /// component.
    struct SourcePlan {
      /// Borrows normalized membership and annotations throughout assembly and repair.
      const NormalizedAnnotationReadView& index;
      /// Indexes the component's entries in the shared archive work list.
      std::vector<std::size_t> tasks{};
      /// Preallocates stable cache records for concurrent acquisition and in-place repair.
      std::vector<CachedImageDirectory> directories{};
      /// Caches sorted unique quarantined IDs for filtering during plan construction.
      std::vector<std::uint64_t> unavailable{};
      /// Requests rebuilding exclusions after cache state changes.
      bool refresh_unavailable = true;
      /// Holds ordered metadata until validation is ready or all training components can merge.
      PreparedBenchmarkSplit pending{};
      /// Retains the most recent selection and instance totals for this component.
      SourceCompileCount count{};
      /// Marks completion of initial label assembly under the shared merge lock.
      bool ready = false;
    };

    std::array<SourcePlan, kLabelPlanCount> sources{
      {{*coco_train}, {*objects}, {*open_images}, {*coco_val}}};
    const auto source_at = [&](Position position) -> SourcePlan& {
      return sources[std::to_underlying(position)];
    };
    const auto archive_directory = [&](const ArchiveTask& task) -> CachedImageDirectory& {
      return source_at(position_for(task.source, task.shard)).directories.at(task.directory);
    };
    std::map<std::filesystem::path, std::size_t> root_tasks;
    for (std::size_t i = 0; i < archive_tasks.size(); ++i) {
      auto& task = archive_tasks[i];
      task.root = cache.source_images(benchmark_source_name(task.source)) / task.shard;
      root_tasks.emplace(task.root, i);
      source_totals[task.source] = common_math::checked_add(
          source_totals[task.source], task.image_ids.size(), "benchmark source total overflow");
      auto& tasks = source_at(position_for(task.source, task.shard)).tasks;
      task.directory = tasks.size();
      tasks.push_back(i);
    }
    // Keep directory addresses stable through concurrent acquisition and in-place repair.
    for (auto& source : sources)
      source.directories.resize(source.tasks.size());
    auto& open_source = source_at(Position::OpenImages);
    open_source.directories.resize(1);
    // Assign stable physical slots for the current normalized membership.
    // Label projection and acquisition publish independently into these slots.
    PreparedBenchmarkSplit pixel_train = make_split("train"), pixel_validation = make_split("val");
    const auto append_pixel_members = [&](Position position) {
      const auto& source = source_at(position);
      const auto& index = source.index;
      const bool validation_split = position == Position::Validation;
      auto& split = validation_split ? pixel_validation : pixel_train;
      std::unordered_map<std::uint16_t, std::uint16_t> source_slots;
      for (const auto task_index : source.tasks) {
        const auto& task = archive_tasks[task_index];
        source_slots.emplace(task.numeric_shard,
                             common_math::checked_cast<std::uint16_t>(
                                 split.sources.size(), "benchmark pixel source count overflow"));
        split.sources.push_back({task.root});
      }
      if (index.source == BenchmarkDatasetSource::kOpenImagesV7) {
        source_slots.emplace(0, common_math::checked_cast<std::uint16_t>(
                                    split.sources.size(), "benchmark pixel source count overflow"));
        split.sources.push_back({cache.source_images("open-images") / "train"});
      }
      for (std::size_t i = 0; i < index.image_count(); ++i) {
        const auto& image = index.image(i);
        if (!validation_split && !image.box_count)
          continue;
        const auto shard = image.source_shard;
        split.images.push_back(
            {image.source_image_id, image.width, image.height, 0, source_slots.at(shard)});
      }
    };
    for (const auto position : training)
      append_pixel_members(position);
    append_pixel_members(Position::Validation);
    const auto append_metadata = [&](PreparedBenchmarkSplit& target,
                                     PreparedBenchmarkSplit source) {
      const auto base = target.sources.size();
      for (auto image : source.images) {
        image.source_index = common_math::checked_cast<std::uint16_t>(
            base + image.source_index, "benchmark source count overflow");
        target.images.push_back(image);
      }
      target.sources.insert(target.sources.end(), std::make_move_iterator(source.sources.begin()),
                            std::make_move_iterator(source.sources.end()));
      target.labels =
          common_math::checked_add(target.labels, source.labels, "benchmark label count overflow");
      target.runs =
          common_math::checked_add(target.runs, source.runs, "benchmark run count overflow");
    };
    const std::size_t configured_workers = pipeline.execution().workers();
    const int acquisition_num_workers = static_cast<int>(configured_workers);
    const std::size_t open_cache_workers = 0;
    std::optional<AcquiredOpenImages> open_image_result;
    std::mutex repair_mutex;
    std::set<std::pair<std::filesystem::path, std::uint64_t>> repaired_images;
    const std::size_t decompression_workers = 1;
    const std::size_t archive_download_connections =
        pipeline.curl().limit(BenchmarkCurl::Class::Artifact);
    const BenchmarkImageRepair repair_image_input = [&](const std::filesystem::path& source_root,
                                                        const BenchmarkImageReadError& error) {
      {
        const std::lock_guard lock(repair_mutex);
        if (!repaired_images.emplace(source_root, error.source_image_id()).second)
          throw error;
      }
      const EncodedImageRecord* failed_record = nullptr;
      for (const auto* split : {&pixel_train, &pixel_validation}) {
        const auto found =
            std::ranges::find_if(split->images, [&](const EncodedImageRecord& image) {
              return image.source_image_id == error.source_image_id() &&
                     split->sources.at(image.source_index).root == source_root;
            });
        if (found != split->images.end()) {
          failed_record = &*found;
          break;
        }
      }
      if (!failed_record)
        throw std::runtime_error(
            "benchmark image repair record is absent from the pixel membership");
      const auto geometry = pipeline.geometry(source_root, error.source_image_id());
      const ImageDecodeProbe decode_probe{
        error.source_image_id(), geometry ? geometry->width : failed_record->source_width,
        geometry ? geometry->height : failed_record->source_height};
      MMLTK_BENCHMARK_TRACE(trace, "benchmark.pixel_compile.cache_repair",
                            {"source", source_root.string()}, {"image_id", error.source_image_id()},
                            {"attempt", 1}, {"reason", error.what()});
      // Retain the failed generation before withdrawing its pipeline product.
      {
        const auto failed_input = trace.accepts("benchmark.images.failure_sha256")
                                      ? pipeline.image_input(source_root, error.source_image_id())
                                      : nullptr;
        pipeline.retire_image(source_root, error.source_image_id());
        if (trace.accepts("benchmark.images.failure_sha256"))
          try {
            const auto image_path = cached_image_path(source_root, error.source_image_id());
            if ((failed_input && !failed_input->encoded().empty()) ||
                std::filesystem::is_regular_file(image_path)) {
              throw_if_benchmark_cancelled(cancel_requested);
              const auto digest =
                  common_io::sha256_hex(failed_input && !failed_input->encoded().empty()
                                            ? common_io::sha256_bytes(failed_input->encoded())
                                            : common_io::sha256_file(image_path, [&] {
                                                return cancel_requested.requested();
                                              }));
              MMLTK_BENCHMARK_TRACE(trace, "benchmark.images.failure_sha256",
                                    {"path", image_path.string()},
                                    {"image_id", error.source_image_id()}, {"sha256", digest},
                                    {"reason", error.what()});
            }
          } catch (...) {
            throw_if_benchmark_cancelled(cancel_requested);
          }
      }  // Release the failed encoded backing before replacement admission.
      if (source_root == cache.source_images("open-images") / "train") {
        progress.source_activity(
            BenchmarkDatasetSource::kOpenImagesV7,
            "Repairing failed Open Images JPEG " + std::to_string(error.source_image_id()));
        std::vector<QuarantinedImage> repaired_quarantined;
        open_image_result = acquire_open_images(
            cache, *open_images, &repaired_quarantined, cancel_requested, &progress,
            acquisition_num_workers, open_cache_workers, trace, decode_probe, &pipeline);
        quarantined = std::move(repaired_quarantined);
        open_source.directories.front() = std::move(open_image_result->directory);
        open_source.refresh_unavailable = true;
        return std::ranges::binary_search(open_image_result->available_image_ids,
                                          error.source_image_id());
      }
      const auto route = root_tasks.find(source_root);
      if (route == root_tasks.end())
        throw std::runtime_error("benchmark image repair cannot identify its source archive");
      const auto& task = archive_tasks[route->second];
      progress.source_activity(task.source, "Repairing failed cached JPEG " +
                                                std::to_string(error.source_image_id()) + " from " +
                                                task.shard);
      auto repaired = acquire_archive_images(
          cache, task.source, task.shard, task.image_ids, task.artifact, cancel_requested,
          &progress, &progress.transfers(), &cache_storage_reservations,
          source_totals.at(task.source), decompression_workers, archive_download_connections, trace,
          decode_probe, nullptr, {}, &pipeline);
      if (repaired.image_count + repaired.quarantined.size() != task.image_ids.size())
        throw std::runtime_error("archive repair did not resolve every selected image");
      const bool available = std::ranges::none_of(repaired.quarantined, [&](const auto& rejected) {
        return rejected.image_id == error.source_image_id();
      });
      auto& directory = archive_directory(task);
      if (directory.path != repaired.path)
        throw std::runtime_error("benchmark image repair cannot update its cache directory");
      directory = std::move(repaired);
      source_at(position_for(task.source, task.shard)).refresh_unavailable = true;
      return available;
    };
    std::mutex custom_labels_mutex;
    std::atomic<std::size_t> pending_object_archives{source_at(Position::Objects).tasks.size()};
    const auto prepare_source = [&](Position position, PreparedBenchmarkSplit& target,
                                    bool initial) {
      auto& source = source_at(position);
      const auto& index = source.index;
      const bool strict = position == Position::Validation;
      const auto slot = std::to_underlying(position);
      if (initial && source_images_acquired)
        source_images_acquired(index.source, index.split);
      if (source.refresh_unavailable) {
        auto& ids = source.unavailable;
        ids.clear();
        for (const auto& directory : source.directories)
          for (const auto& rejected : directory.quarantined)
            ids.push_back(rejected.image_id);
        if (position == Position::OpenImages)
          for (const auto& image : quarantined)
            ids.push_back(image.image_id);
        mmltk::common::sort_unique(ids);
        source.refresh_unavailable = false;
      }
      if (initial || !strict)
        progress.label_plan_started(slot);
      source.count = append_source_plan(
          pipeline, repair_image_input, index, source.directories, source.unavailable, strict,
          &target, strict ? validation_writer : train_writer, cancel_requested, 0);
      if (initial) {
        const std::lock_guard lock(custom_labels_mutex);
        source.ready = true;
        if (strict)
          validation = std::move(target);
        else if (std::ranges::all_of(training,
                                     [&](Position member) { return source_at(member).ready; })) {
          for (const auto member : training)
            append_metadata(train, std::move(source_at(member).pending));
        }
      }
      if (initial || !strict)
        progress.label_plan_completed(slot);
    };
    const auto labels_ready = [&](Position position) {
      auto& pending = source_at(position).pending;
      pending = make_split(position == Position::Validation ? "val" : "train");
      prepare_source(position, pending, true);
    };
    std::exception_ptr pipeline_error;
    std::mutex pipeline_error_mutex;
    const auto record_pipeline_error = [&] {
      const std::lock_guard lock(pipeline_error_mutex);
      if (!pipeline_error) {
        pipeline_error = std::current_exception();
        fail_compile(pipeline_error);
      }
    };
    // Validation depends only on its own completed releases/original split and
    // physical geometry. It does not depend on training release completion.
    StopFailedAttempt stop_validation_attempt{cancellation_state};
    // These are I/O controllers. Their CPU chunks use the compile owner, with
    // no reserved pixel/input/archive partition or nested cache CPU pool.
    const int archive_workers =
        static_cast<int>(std::min<std::size_t>(archive_tasks.size(), kArchivePipelineConcurrency));
    std::thread open_images_thread([&] {
      try {
        const auto cpus = pipeline.execution().cpus();
        common_system::set_thread_affinity(std::vector<int>(cpus.begin(), cpus.end()));
        open_image_result =
            acquire_open_images(cache, *open_images, &quarantined, cancel_requested, &progress,
                                acquisition_num_workers, open_cache_workers, trace, {}, &pipeline);
        open_source.directories.front() = std::move(open_image_result->directory);
        labels_ready(Position::OpenImages);
      } catch (...) {
        record_pipeline_error();
      }
    });
    try {
      /// Keeps skipped archive work eligible for later scans without occupying a controller.
      struct WaitingArchive {
        /// Identifies the unclaimed task in the physical archive table.
        std::size_t index;
        /// Defers lock contention retries for 100 milliseconds while other archives remain
        /// eligible.
        Clock::time_point retry{};
      };

      std::list<WaitingArchive> waiting_archives;
      for (std::size_t index = 0; index < archive_tasks.size(); ++index)
        waiting_archives.push_back({index});
      // A completed prefetch hands its value into selection exactly once. Warm
      // proofs can return without a lease; those sources use the same charged
      // nonblocking lock admission as every other unclaimed archive.
      std::array<PrefetchedArchive, 2> ready_prefetch;
      const auto take_archive = [&] {
        for (;;) {
          MMLTK_BENCHMARK_TRACE(trace, "benchmark.archive.selection");
          const auto observed = pipeline.execution().admission_generation();
          std::unique_lock lock(archive_readiness_mutex);
          std::pair<std::size_t, PrefetchedArchive> selected{archive_tasks.size(), {}};
          auto deadline = Clock::time_point::max();
          bool capacity_denied = false;
          throw_if_benchmark_cancelled(cancel_requested);
          for (auto it = waiting_archives.begin(); it != waiting_archives.end(); ++it) {
            const auto index = it->index;
            const bool coco = index < custom_transfers.size();
            if (coco && early_coco_images[index].valid()) {
              if (!early_coco_ready[index])
                continue;
              auto images = early_coco_images[index].get();
              if (early_coco_ids[index] == archive_tasks[index].image_ids)
                ready_prefetch[index].images = std::move(images);
            }
            if (coco && ready_prefetch[index].images) {
              selected = {index, std::move(ready_prefetch[index])};
              waiting_archives.erase(it);
              break;
            }
            if (it->retry > Clock::now()) {
              deadline = std::min(deadline, it->retry);
              continue;
            }
            std::shared_ptr<ArtifactLease> lease;
            if (coco)
              lease = ready_prefetch[index].lease;
            if (!lease) {
              // A sole controller never claims independent work while either its
              // physical lock or complete source continuation is unavailable.
              auto grant = pipeline.execution().try_reserve(archive_image_resources());
              if (!grant) {
                capacity_denied = true;
                continue;
              }
              const auto& task = archive_tasks[index];
              const auto path = cache.locks / (std::string(benchmark_source_name(task.source)) +
                                               "-" + task.shard + ".images.lock");
              lease = ArtifactLease::try_acquire_charged(path, cancel_requested, std::move(*grant));
              if (!lease) {
                // flock alone has no readiness fd. Failed attempts release all
                // credits and cannot consume a controller or block a ready source.
                it->retry = Clock::now() + std::chrono::milliseconds{100};
                deadline = std::min(deadline, it->retry);
                continue;
              }
            }
            selected.first = index;
            if (coco)
              selected.second = std::move(ready_prefetch[index]);
            selected.second.lease = std::move(lease);
            waiting_archives.erase(it);
            break;
          }
          if (selected.first != archive_tasks.size() || waiting_archives.empty()) {
            lock.unlock();
            pipeline.execution().notify_change(CompileChange::Local);
            return selected;
          }
          lock.unlock();
          // A nonblocking draw registers no pressure. Give returned directory
          // credits a chance to wake this scan through its original generation.
          if (capacity_denied) {
            train_writer.release_input_directory();
            validation_writer.release_input_directory();
          }
          trace_benchmark_event(trace, "benchmark.archive.admission_wait", [&] {
            const auto used = pipeline.execution().resource_usage();
            return nlohmann::json{{"reason", "source_admission"},
                                  {"bytes", used.bytes},
                                  {"descriptors", used.descriptors},
                                  {"committed_descriptors", used.continuation_descriptors},
                                  {"descriptor_capacity", pipeline.execution().descriptor_limit()},
                                  {"producer_ceiling", pipeline.execution().descriptor_ceiling(
                                                           archive_image_resources())},
                                  {"active_cpus", used.cpu_workers}};
          });
          try {
            throw_if_benchmark_cancelled(cancel_requested);
            pipeline.execution().wait_for_admission_change(observed, deadline);
          } catch (...) {
            MMLTK_BENCHMARK_TRACE(trace, "benchmark.archive.admission_stopped");
            throw;
          }
        }
      };
      common_concurrency::parallel_for_range_indexed<int>(
          0, archive_workers, archive_workers, pipeline.execution().cpus(),
          [&](const int, const int begin, const int end) {
            for (int worker = begin; worker < end; ++worker) {
              const auto cpus = pipeline.execution().cpus();
              common_system::set_thread_affinity(std::vector<int>(cpus.begin(), cpus.end()));
              while (true) {
                auto [task_index, prefetch] = take_archive();
                if (task_index >= archive_tasks.size()) {
                  break;
                }
                const ArchiveTask& task = archive_tasks[task_index];
                const std::uint64_t source_total = source_totals.at(task.source);
                try {
                  if (prefetch.images)
                    archive_directory(task) = std::move(*prefetch.images);
                  else
                    archive_directory(task) = acquire_archive_images(
                        cache, task.source, task.shard, task.image_ids, task.artifact,
                        cancel_requested, &progress, &image_transfer_progress,
                        &cache_storage_reservations, source_total, decompression_workers,
                        archive_download_connections, trace, {},
                        prefetch.download ? &*prefetch.download : nullptr,
                        std::move(prefetch.lease), &pipeline);
                  const auto position = position_for(task.source, task.shard);
                  if (position != Position::Objects ||
                      pending_object_archives.fetch_sub(1, std::memory_order_acq_rel) == 1)
                    labels_ready(position);
                } catch (...) {
                  record_pipeline_error();
                  return;
                }
              }
            }
          });
    } catch (...) {
      record_pipeline_error();
    }
    open_images_thread.join();
    if (pipeline_error) {
      try {
        pipeline.drain();
      } catch (...) { /* Every reader has retired; propagate the initiating failure. */
      }
      cancellation_state.rethrow_failure();
      std::rethrow_exception(pipeline_error);
    }
    if (!open_image_result) {
      throw std::runtime_error("Open Images acquisition did not complete");
    }
    const auto& coco_train_images = source_at(Position::CocoTrain).directories;
    const auto& coco_val_images = source_at(Position::Validation).directories;
    const auto& object_images = source_at(Position::Objects).directories;
    const auto& open_image_directories = open_source.directories;
    if (!source_at(Position::CocoTrain).ready || !source_at(Position::Validation).ready)
      throw std::runtime_error("COCO image extraction did not complete");
    if (!source_at(Position::Objects).ready)
      throw std::runtime_error("Objects365 shard extraction did not complete");
    if (!open_source.ready)
      throw std::logic_error("benchmark source label preparation did not settle");
    {
      if (coco_train_images.front().image_count + coco_train_images.front().quarantined.size() !=
              coco_train_ids.size() ||
          !coco_val_images.front().quarantined.empty() ||
          coco_val_images.front().image_count != coco_val_ids.size()) {
        throw std::runtime_error("COCO acquisition did not restore every selected image");
      }
      for (std::size_t index = 0U; index < object_images.size(); ++index) {
        if (object_images[index].image_count + object_images[index].quarantined.size() !=
            archive_tasks[source_at(Position::Objects).tasks[index]].image_ids.size()) {
          throw std::runtime_error(
              "Objects365 acquisition did not resolve every selected "
              "training image");
        }
      }
      if (open_image_result->available_image_ids.size() + quarantined.size() !=
              open_images->image_count() ||
          open_image_directories.front().image_count !=
              open_image_result->available_image_ids.size()) {
        throw std::runtime_error("Open Images acquisition resolution count is inconsistent");
      }
    }
    const auto source_complete = [&](Position position) {
      const auto source = source_at(position).index.source;
      const bool hit =
          source == BenchmarkDatasetSource::kCoco2017
              ? coco_indexes_cache_hit && coco_train_images.front().cache_hit &&
                    coco_val_images.front().cache_hit
          : source == BenchmarkDatasetSource::kObjects365V2
              ? objects_index_cache_hit &&
                    std::ranges::all_of(object_images, &CachedImageDirectory::cache_hit)
              : open_images_index_cache_hit && open_image_directories.front().cache_hit;
      progress.source_complete(source, hit);
    };
    progress.source_images(BenchmarkDatasetSource::kCoco2017, coco_selected_images,
                           coco_selected_images);
    for (const auto position : training)
      source_complete(position);
    progress.acquisition_complete();
    progress.phase(DatasetCompilePhase::Labels, 0, kLabelPlanCount);
    progress.phase(DatasetCompilePhase::Labels, kLabelPlanCount, kLabelPlanCount);
    const auto expected_validation_images = custom_catalog.coco_validation_images_count;
    if (validation.images.size() != expected_validation_images)
      throw std::runtime_error("compiled validation plan does not match admitted membership");
    const auto calculate_output_estimate = [&] {
      return common_math::checked_add(
          estimate_output_bytes(train.images.size(), train.labels, config.resolution, train.runs),
          estimate_output_bytes(validation.images.size(), validation.labels, config.resolution,
                                validation.runs),
          "benchmark total output estimate overflow");
    };
    std::uint64_t total_output_estimate = calculate_output_estimate();
    progress.projected(total_output_estimate);
    progress.activity("Checking exact compiled output storage");
    const auto require_additional_output = [&](std::uint64_t estimate) {
      const auto allocated = common_math::checked_add(train_writer.allocated_bytes(),
                                                      validation_writer.allocated_bytes(),
                                                      "benchmark allocated output overflow");
      if (config.layout.format == CompileFormat::Legacy12)
        require_storage(output_parent, estimate > allocated ? estimate - allocated : 0,
                        "additional benchmark compiled output staging", trace);
    };
    require_additional_output(total_output_estimate);
    pipeline.drain();
    std::uint64_t total_compile_images = common_math::checked_add(
        train.images.size(), validation.images.size(), "benchmark compile image count overflow");
    const auto refresh_output_after_rebuild = [&] {
      total_compile_images = common_math::checked_add(train.images.size(), validation.images.size(),
                                                      "benchmark compile image count overflow");
      if (progress.pixel_observer_enabled())
        progress.pixels(config.layout.format == CompileFormat::Tensor13
                            ? 0
                            : train_writer.completed() + validation_writer.completed(),
                        total_compile_images);
      const std::uint64_t repaired_output_estimate = calculate_output_estimate();
      if (repaired_output_estimate > total_output_estimate) {
        progress.activity(
            "Checking expanded compiled output storage after image "
            "repair");
        require_additional_output(repaired_output_estimate);
      }
      total_output_estimate = repaired_output_estimate;
      progress.projected(total_output_estimate);
    };
    const auto repair_cached_image = [&](const PreparedBenchmarkSplit& split,
                                         const BenchmarkImageReadError& error) {
      if (error.source_index() >= split.sources.size())
        throw std::runtime_error("benchmark image repair source index is invalid");
      const auto source_root = split.sources[error.source_index()].root;
      (void)repair_image_input(source_root, error);
      auto position = Position::OpenImages;
      if (const auto route = root_tasks.find(source_root); route != root_tasks.end()) {
        const auto& task = archive_tasks[route->second];
        position = position_for(task.source, task.shard);
      }
      if (position == Position::Validation) {
        auto prepared = make_split("val");
        prepare_source(position, prepared, false);
        if (prepared.images.size() != expected_validation_images)
          throw std::runtime_error("compiled validation plan does not match admitted membership");
        validation = std::move(prepared);
      } else {
        progress.activity("Rebuilding training labels after image quarantine");
        auto prepared = make_split("train");
        for (const auto member : training)
          prepare_source(member, prepared, false);
        train = std::move(prepared);
      }
      refresh_output_after_rebuild();
      source_complete(position);
      progress.acquisition_complete();
    };
    const auto compile_split = [&](BenchmarkSplitWriter& writer,
                                   const BenchmarkWriteRequest& request) {
      for (;;) {
        try {
          write_split_with_progress(writer, request, &progress, trace,
                                    config.layout.format == CompileFormat::Tensor13);
          return;
        } catch (const BenchmarkImageReadError& error) {
          repair_cached_image(request.split, error);
          progress.activity("Retrying " + request.split.name +
                            " unfinished pixels after bounded cache "
                            "repair");
        }
      }
    };
    if (progress.pixel_observer_enabled())
      progress.pixels(config.layout.format == CompileFormat::Tensor13
                          ? 0
                          : train_writer.completed() + validation_writer.completed(),
                      total_compile_images);
    compile_split(train_writer, train_request);
    compile_split(validation_writer, validation_request);
    if (config.layout.format == CompileFormat::Legacy12)
      progress.phase(DatasetCompilePhase::Finalizing, 0, 2);
    auto sealed_splits = seal_benchmark_splits(pipeline, [&](std::size_t i) {
      return i ? validation_writer.seal(validation_request) : train_writer.seal(train_request);
    });
    if (config.layout.format == CompileFormat::Legacy12)
      progress.phase(DatasetCompilePhase::Finalizing, 2, 2);
    progress.activity("Finalizing rejected and quarantined records");
    for (const auto position : {Position::CocoTrain, Position::Objects}) {
      const auto& source = source_at(position);
      for (const auto& directory : source.directories)
        for (const auto& rejection : directory.quarantined)
          quarantined.push_back({source.index.source, rejection.image_id, rejection.reason});
    }
    std::ranges::sort(quarantined);
    quarantined.erase(std::unique(quarantined.begin(), quarantined.end(),
                                  [](const QuarantinedImage& left, const QuarantinedImage& right) {
                                    return left.source == right.source &&
                                           left.image_id == right.image_id;
                                  }),
                      quarantined.end());
    constexpr std::string_view kQuarantineImage = "benchmark.quarantine.image";
    if (trace.accepts(kQuarantineImage)) {
      for (const QuarantinedImage& image : quarantined) {
        MMLTK_BENCHMARK_TRACE(trace, kQuarantineImage,
                              {"source", benchmark_source_name(image.source)},
                              {"image_id", image.image_id}, {"reason", image.reason});
      }
    }
    MMLTK_BENCHMARK_TRACE(trace, "benchmark.quarantine.final", {"images", quarantined.size()});
    std::uint64_t annotation_drops = 0U;
    const auto add_annotation_drops = [&](const NormalizedAnnotationMetadata& index) {
      annotation_drops = common_math::checked_add(annotation_drops, index.rejected.degenerate_boxes,
                                                  "benchmark rejected annotation count overflow");
      annotation_drops = common_math::checked_add(annotation_drops, index.rejected.duplicate_boxes,
                                                  "benchmark rejected annotation count overflow");
    };
    std::uint64_t target_dropped_boxes = 0;
    for (const auto& source : sources) {
      add_annotation_drops(source.index);
      target_dropped_boxes =
          common_math::checked_add(target_dropped_boxes, source.count.dropped_boxes,
                                   "benchmark target annotation count overflow");
    }
    progress.rejected(common_math::checked_add(annotation_drops, target_dropped_boxes,
                                               "benchmark rejected annotation count overflow"),
                      quarantined.size());
    constexpr std::uint64_t kSyncStepCount = 4U;
    if (config.layout.format == CompileFormat::Legacy12)
      progress.phase(DatasetCompilePhase::Syncing, 0U, kSyncStepCount);
    progress.activity("Inspecting staged training dataset");
    const auto& train_info = sealed_splits[0].info;
    if (config.layout.format == CompileFormat::Legacy12)
      progress.phase(DatasetCompilePhase::Syncing, 1U, kSyncStepCount);
    progress.activity("Inspecting staged validation dataset");
    const auto& val_info = sealed_splits[1].info;
    if (config.layout.format == CompileFormat::Legacy12)
      progress.phase(DatasetCompilePhase::Syncing, 2U, kSyncStepCount);
    if (train_info.image_count != train.images.size() ||
        val_info.image_count != expected_validation_images ||
        !std::ranges::equal(train_info.class_names(), train.class_names) ||
        !std::ranges::equal(val_info.class_names(), validation.class_names)) {
      throw std::runtime_error("staged benchmark compiled files do not match their plans");
    }
    progress.activity("Building benchmark manifest");
    nlohmann::json manifest{
      {"supplemental_sampling",
       {{"revision", kSupplementalSamplingRevision},
        {"target_images", combined_sampling.target_images},
        {"open_images_floor", combined_sampling.open_images_floor},
        {"open_images_ceiling", combined_sampling.open_images_ceiling},
        {"objects365_shards", combined_sampling.objects365_shards},
        {"objects365_archive_bytes", combined_sampling.objects365_archive_bytes}}},
      {"projected_output_bytes", total_output_estimate},
      {"train",
       {{"images", train.images.size()},
        {"boxes", train.labels},
        {"mask_rle_pairs", train.runs},
        {"bytes", 0U}}},
      {"val",
       {{"source", "coco"},
        {"images", validation.images.size()},
        {"boxes", validation.labels},
        {"mask_rle_pairs", validation.runs},
        {"bytes", 0U}}},
      {"sources", nlohmann::json::array()},
      {"image_cache", nlohmann::json::array()},
      {"quarantined_images", nlohmann::json::array()},
    };
    const auto append_source_manifest = [&](const NormalizedAnnotationReadView& source_index,
                                            const SourceCompileCount& count,
                                            const std::string_view annotation_url,
                                            const std::filesystem::path& normalized_index_path,
                                            const SupplementalSamplingStats* sampling) {
      nlohmann::json source_manifest{
        {"name", benchmark_source_name(source_index.source)},
        {"version", benchmark_source_version(source_index.source)},
        {"annotation_url", annotation_url},
        {"annotation_sha256", source_index.annotation_sha256},
        {"normalized_index", normalized_index_path.lexically_relative(cache.root).string()},
        {"normalized_index_identity", source_index.completion->identity},
        {"indexed_images",
         sampling != nullptr ? sampling->full_images : source_index.image_count()},
        {"indexed_boxes", sampling != nullptr ? sampling->full_boxes : source_index.box_count()},
        {"indexed_mask_rle_pairs", source_index.run_count()},
        {"selected_images", count.selected_images},
        {"selected_boxes", source_index.box_count()},
        {"compiled_images", count.compiled_images},
        {"compiled_boxes", count.compiled_boxes},
        {"rejected_records", reject_json(source_index.rejected)},
      };
      if (sampling != nullptr) {
        source_manifest["sampling"] = {
          {"revision", kSupplementalSamplingRevision},
          {"available_class_images", sampling->available_class_images},
          {"selected_class_images", sampling->selected_class_images},
        };
      }
      manifest["sources"].push_back(std::move(source_manifest));
    };
    {
      manifest["source_catalog"] = source_catalog_manifest(custom_catalog);
      append_source_manifest(*coco_train, source_at(Position::CocoTrain).count,
                             custom_catalog.coco_annotations.url, coco_train_index_path, nullptr);
      append_source_manifest(*objects, source_at(Position::Objects).count,
                             custom_catalog.objects_annotations.url, objects_index_path,
                             &objects_sampling.stats);
      append_source_manifest(*open_images, source_at(Position::OpenImages).count,
                             custom_catalog.open_images_boxes.url, open_images_index_path,
                             &open_images_sampling.stats);
      const auto& validation_count = source_at(Position::Validation).count;
      manifest["validation_source"] = {
        {"name", "coco"},
        {"version", benchmark_source_version(BenchmarkDatasetSource::kCoco2017)},
        {"annotation_sha256", coco_val->annotation_sha256},
        {"normalized_index", coco_val_index_path.lexically_relative(cache.root).string()},
        {"normalized_index_identity", coco_val->completion->identity},
        {"selected_images", validation_count.selected_images},
        {"compiled_images", validation_count.compiled_images},
        {"compiled_boxes", validation_count.compiled_boxes},
        {"compiled_mask_rle_pairs", validation.runs},
        {"rejected_records", reject_json(coco_val->rejected)},
      };
    }
    std::uint64_t cached_image_bytes = 0U;
    const auto append_image_cache = [&](const std::vector<CachedImageDirectory>& directories) {
      for (const CachedImageDirectory& directory : directories) {
        manifest["image_cache"].push_back(
            {{"source", directory.source},
             {"shard", directory.shard},
             {"path", directory.path.lexically_relative(cache.root).string()},
             {"identity", directory.identity},
             {"selection_sha256", directory.selection_sha256},
             {"images", directory.image_count},
             {"bytes", directory.image_bytes},
             {"cache_hit", directory.cache_hit}});
        cached_image_bytes = common_math::checked_add(cached_image_bytes, directory.image_bytes,
                                                      "benchmark cached image byte total overflow");
      }
    };
    append_image_cache(coco_train_images);
    append_image_cache(coco_val_images);
    append_image_cache(object_images);
    append_image_cache(open_image_directories);
    manifest["cached_image_bytes"] = cached_image_bytes;
    manifest["compiled_bytes"] = 0U;
    for (const QuarantinedImage& image : quarantined) {
      manifest["quarantined_images"].push_back({{"source", benchmark_source_name(image.source)},
                                                {"image_id", image.image_id},
                                                {"reason", image.reason}});
    }
    progress.activity("Writing benchmark manifest");
    const auto published =
        publish_benchmark_outputs(config, stage, cache.root, std::move(manifest), cancel_requested,
                                  pipeline, progress, trace, sealed_splits, targets);
    progress.phase(DatasetCompilePhase::Syncing, 3U, kSyncStepCount);
    progress.activity("Syncing staged benchmark dataset");
    sync_directory(stage, trace);
    progress.phase(DatasetCompilePhase::Syncing, kSyncStepCount, kSyncStepCount);
    progress.phase(DatasetCompilePhase::Publishing, 0U, 1U);
    progress.activity("Atomically publishing benchmark dataset");
    throw_if_benchmark_cancelled(cancel_requested);
    progress.flush();
    coconut_failures.flush();
    throw_if_benchmark_cancelled(cancel_requested);
    publish_dataset_directory(config, cache.root, stage, staging_owner.has_value(),
                              cancel_requested, trace, published);
    progress.phase(DatasetCompilePhase::Publishing, 1U, 1U);
    progress.flush();
    MMLTK_BENCHMARK_TRACE(
        trace, "benchmark.publication.complete", {"output", config.output_dir.string()},
        {"train_images", train.images.size()}, {"val_images", validation.images.size()},
        {"train_mask_rle_pairs", train.runs}, {"val_mask_rle_pairs", validation.runs},
        {"bytes", total_output_estimate});
    return published;
  } catch (...) {
    cancellation_state.rethrow_failure();
    throw;
  }
}

std::optional<common_io::FileSnapshot> compile_benchmark_dataset(
    BenchmarkCompilerConfig config, CompiledPublicationDirectory* staging) {
  return benchmark_internal::compile_benchmark_recipe(std::move(config), nullptr, nullptr, {}, {},
                                                      {}, {}, {}, {}, staging);
}

std::string format_benchmark_source_status(const BenchmarkSourceProgress& progress,
                                           const std::string_view default_status) {
  std::string status;
  if (progress.complete && progress.cache_hit) {
    status = "Cache hit";
  } else if (progress.complete) {
    status = "complete";
  } else if (!progress.activity.empty()) {
    status = progress.activity;
  } else {
    status = default_status;
  }
  if (!progress.complete && progress.transfer) {
    const auto& transfer = *progress.transfer;
    status += " · " + std::to_string(transfer.completed_bytes);
    if (transfer.total_bytes != 0U)
      status += " / " + std::to_string(transfer.total_bytes);
    status += transfer.cache_hit ? " bytes reused" : " bytes";
    if (!transfer.cache_hit && transfer.total_bytes == 0U)
      status += " (total unknown)";
    if (!transfer.cache_hit && transfer.attempt != 0U)
      status += " · attempt " + std::to_string(transfer.attempt);
    if (transfer.resumed)
      status += " · retained " + std::to_string(transfer.retained_bytes) + " bytes";
  }
  if (progress.resumed) {
    status += " · resumed";
  }
  if (progress.retry_count != 0U) {
    status += " · " + std::to_string(progress.retry_count) + " retries";
  }
  return status;
}
}  // namespace mmltk::backend::data
