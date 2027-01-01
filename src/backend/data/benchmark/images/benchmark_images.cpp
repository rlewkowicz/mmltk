#include "acquisition/detail/benchmark_cache.h"
#include "pipeline/detail/benchmark_trace.h"
#include "storage/storage_reservation.h"
#include "acquisition/detail/benchmark_storage.h"
#include "benchmark_images.h"
#include "benchmark_image_publication.h"
#include "pipeline/detail/benchmark_pipeline.h"
#include "benchmark_image_decoder.h"
#include "acquisition/detail/benchmark_archive.h"
#include "pch_linux.h"
#include "pch_std.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"

namespace mmltk::backend::data::benchmark_internal {
/// Provides optional scheduler admission during cache checks and extraction.
using detail::CompileExecution;
/// Carries source capacity through header validation and publication.
using mmltk::backend::data::detail::CompileAllowance;
/// Describes the protected handle set for an archive image source.
using mmltk::backend::data::detail::CompileResources;

CompileResources archive_image_resources() {
  return CompileResources::handles(1, true, 4);
}

CachedImageWriteProgress::CachedImageWriteProgress(CachedImageProgress callback,
                                                   const std::uint64_t initial,
                                                   const std::uint64_t expected)
    : callback_(std::move(callback)), initial_(initial), expected_(expected) {
}

void CachedImageWriteProgress::completed(const std::uint64_t writes) {
  if (!callback_ || ((writes & 127U) != 0U && writes != expected_)) {
    return;
  }
  const std::lock_guard lock(mutex_);
  if (writes <= published_) {
    return;
  }
  published_ = writes;
  callback_(initial_ + writes, initial_ + expected_);
}

/// Preserves operating system details on directory access failures.
using mmltk::common::io::errno_error;
/// Owns the cache directory descriptor across relative image operations.
using mmltk::common::io::FileHandle;
/// Checks accumulated encoded byte totals for overflow.
using mmltk::common::math::checked_add;
/// Rejects archive extents that do not fit the target count type.
using mmltk::common::math::checked_cast;

namespace {
/// Rejects selected archive members larger than the 32 MiB input window.
constexpr std::size_t kMaximumArchiveImageBytes = BenchmarkEncodedImage::normal_window_bytes;

/// Adds encoded byte totals with an explicit cache overflow diagnostic.
[[nodiscard]] std::uint64_t checked_byte_add(const std::uint64_t left, const std::uint64_t right) {
  return checked_add(left, right, "cached image byte total overflow");
}

/// Filters sorted requested IDs by their ordered quarantine subset without changing survivor order.
[[nodiscard]] std::vector<std::uint64_t> available_image_ids(
    const std::span<const std::uint64_t> requested,
    const std::span<const CachedImageRejection> quarantined) {
  std::vector<std::uint64_t> available;
  available.reserve(requested.size() - quarantined.size());
  std::size_t quarantine_index = 0U;
  for (const std::uint64_t image_id : requested) {
    if (quarantine_index < quarantined.size() &&
        quarantined[quarantine_index].image_id == image_id) {
      ++quarantine_index;
      continue;
    }
    available.push_back(image_id);
  }
  return available;
}

/// Reports the missing image count and up to eight of the missing identifiers.
[[nodiscard]] std::string missing_archive_images_message(
    const std::span<const std::uint64_t> missing) {
  std::string message = "verified benchmark archive is missing " + std::to_string(missing.size()) +
                        " selected images";
  constexpr std::size_t kReportedIds = 8U;
  const std::size_t reported = std::min(missing.size(), kReportedIds);
  if (reported != 0U) {
    message += " (first IDs:";
    for (std::size_t index = 0U; index < reported; ++index) {
      message += index == 0U ? " " : ", ";
      message += std::to_string(missing[index]);
    }
    message += ')';
  }
  return message;
}
}  // namespace

std::string cached_image_selection_digest(const std::span<const std::uint64_t> image_ids) {
  return mmltk::common::io::sha256_hex(mmltk::common::io::sha256_bytes(
      std::span(reinterpret_cast<const std::uint8_t*>(image_ids.data()), image_ids.size_bytes())));
}

void prepare_cached_image_directory(const std::filesystem::path& root) {
  std::filesystem::create_directories(root);
  std::array<char, 3> shard{};
  for (std::uint32_t value = 0U; value <= 0xFFU; ++value) {
    const int length = std::snprintf(shard.data(), shard.size(), "%02x", value);
    if (length != 2) {
      throw std::runtime_error("cannot format cached benchmark image shard");
    }
    std::filesystem::create_directories(root / std::string(shard.data(), 2U));
  }
}

void invalidate_cached_image_proofs(const std::filesystem::path& root) {
  remove_cache_path(root / ".complete.json");
  const auto proofs = root / ".recipe-proofs";
  const auto status = std::filesystem::symlink_status(proofs);
  if (!std::filesystem::exists(status))
    return;
  if (!std::filesystem::is_directory(status))
    throw std::runtime_error("benchmark recipe proof root is not an ordinary directory");
  for (const auto& entry : std::filesystem::directory_iterator(proofs))
    remove_cache_path(entry.path());
}

namespace {
/// Checks manifest generation, membership, quarantine and policy-specific geometry before admitting
/// a cached group.
std::optional<CachedImageProof> admit_image_group(
    const nlohmann::json& manifest, const std::filesystem::path& root, std::string_view identity,
    std::span<const std::uint64_t> requested, ImageGroupPolicy policy,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const BenchmarkTraceSink& trace) {
  if (manifest.value("schema_version", 0U) != kBenchmarkCacheSchemaVersion ||
      !manifest.value("complete", false) || manifest.value("identity", std::string{}) != identity)
    return {};
  CachedImageProof proof;
  proof.requested = requested;
  const auto count = manifest.value("image_count", std::size_t{0});
  const auto digest = manifest.value("selection_sha256", std::string{});
  if (count > requested.size())
    return {};
  if (policy != ImageGroupPolicy::Exact) {
    if (manifest.value("requested_image_count", count) != requested.size())
      return {};
    proof.digest = cached_image_selection_digest(requested);
    if (manifest.value("requested_selection_sha256", digest) != proof.digest)
      return {};
    if (const auto records = manifest.find("quarantined"); records != manifest.end()) {
      if (!records->is_array() || records->size() != requested.size() - count)
        return {};
      proof.quarantined.reserve(records->size());
      for (const auto& record : *records) {
        const auto id = record.value("image_id", std::uint64_t{0});
        auto reason = record.value("reason", std::string{});
        if (reason.empty() || !std::ranges::binary_search(requested, id))
          return {};
        proof.quarantined.push_back({id, std::move(reason)});
      }
      std::ranges::sort(proof.quarantined, {}, &CachedImageRejection::image_id);
      if (std::ranges::adjacent_find(proof.quarantined, {}, &CachedImageRejection::image_id) !=
          proof.quarantined.end())
        return {};
      if (!proof.quarantined.empty())
        proof.filtered = available_image_ids(requested, proof.quarantined);
    }
  }
  const auto available = proof.available();
  if (count != available.size())
    return {};
  if (policy == ImageGroupPolicy::Exact || !proof.quarantined.empty())
    proof.digest = cached_image_selection_digest(available);
  if (digest != proof.digest)
    return {};
  if (policy == ImageGroupPolicy::OpenImages) {
    const auto dimensions = manifest.find("dimensions");
    if (dimensions == manifest.end() || !dimensions->is_array() || dimensions->size() != count * 3U)
      return {};
    proof.dimensions.reserve(count);
    const auto dimension = [](const nlohmann::json& value) -> std::uint32_t {
      if (!value.is_number_unsigned())
        return 0;
      const auto pixels = value.get<std::uint64_t>();
      return pixels <= UINT32_MAX ? static_cast<std::uint32_t>(pixels) : 0;
    };
    for (std::size_t i = 0; i < count; ++i) {
      const auto width = dimension((*dimensions)[i * 3 + 1]);
      const auto height = dimension((*dimensions)[i * 3 + 2]);
      if ((*dimensions)[i * 3].get<std::uint64_t>() != available[i] || !width || !height)
        return {};
      proof.dimensions.push_back({width, height});
    }
    if (available.empty())
      return proof;
  }
  if (!std::filesystem::is_directory(root))
    return {};
  throw_if_benchmark_cancelled(cancellation);
  proof.image_bytes = manifest.value("image_bytes", std::uint64_t{0});
  if (!proof.image_bytes)
    return {};
  MMLTK_BENCHMARK_TRACE(
      trace, "benchmark.images.cache_hit", {"identity", identity}, {"images", count},
      {"quarantined", policy == ImageGroupPolicy::OpenImages ? 0U : proof.quarantined.size()});
  return proof;
}
}  // namespace

std::optional<CachedImageProof> read_cached_image_group(
    const std::filesystem::path& root, const std::filesystem::path& completion_path,
    std::string_view identity, std::span<const std::uint64_t> requested, ImageGroupPolicy policy,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const BenchmarkTraceSink& trace) {
  try {
    if (requested.empty() || !std::filesystem::is_regular_file(completion_path))
      return {};
    return admit_image_group(read_json_file(completion_path), root, identity, requested, policy,
                             cancellation, trace);
  } catch (const std::exception& error) {
    if (is_benchmark_cache_failure(error))
      throw;
    throw_if_benchmark_cancelled(cancellation);
    return {};
  }
}

std::string complete_cached_image_group(
    const std::filesystem::path& root, const std::filesystem::path& completion_path,
    std::string_view identity, std::span<const std::uint64_t> requested, std::uint64_t image_bytes,
    mmltk::common::concurrency::CancellationObservation cancellation,
    const BenchmarkTraceSink& trace, std::span<const CachedImageRejection> quarantined,
    detail::StorageReservationPool* storage, std::optional<OpenImagesGroupGeometry> geometry) {
  std::vector<std::uint64_t> filtered;
  if (!geometry && !quarantined.empty())
    filtered = available_image_ids(requested, quarantined);
  const auto available = geometry              ? geometry->available
                         : quarantined.empty() ? requested
                                               : std::span<const std::uint64_t>(filtered);
  auto digest = cached_image_selection_digest(available);
  nlohmann::json manifest{{"schema_version", kBenchmarkCacheSchemaVersion},
                          {"complete", true},
                          {"identity", identity},
                          {"image_count", available.size()},
                          {"image_bytes", image_bytes},
                          {"selection_sha256", digest}};
  if (geometry || !quarantined.empty()) {
    manifest["requested_image_count"] = requested.size();
    manifest["requested_selection_sha256"] =
        quarantined.empty() ? digest : cached_image_selection_digest(requested);
    auto& records = manifest["quarantined"] = nlohmann::json::array();
    for (const auto& image : quarantined)
      records.push_back({{"image_id", image.image_id}, {"reason", image.reason}});
  }
  if (geometry) {
    auto& dimensions = manifest["dimensions"] = nlohmann::json::array();
    for (const auto id : available) {
      const auto size = geometry->execution.geometry(root, id);
      if (!size || !size->width || !size->height)
        throw std::runtime_error("Open Images cache completion has missing dimensions");
      dimensions.push_back(id);
      dimensions.push_back(size->width);
      dimensions.push_back(size->height);
    }
  } else
    throw_if_benchmark_cancelled(cancellation);
  write_json_atomically(completion_path, manifest, cancellation, storage);
  MMLTK_BENCHMARK_TRACE(trace, "benchmark.images.complete", {"root", root.string()},
                        {"identity", identity}, {"images", available.size()},
                        {"quarantined", quarantined.size()});
  return digest;
}

CachedImageDirectory extract_selected_archive_images(ArchiveExtractionRequest request) {
  if (request.selected_image_ids.empty() || !request.image_id_parser || request.source.empty() ||
      request.shard.empty() || request.source_identity.empty()) {
    throw std::runtime_error("benchmark archive extraction configuration is incomplete");
  }
  if (!std::ranges::is_sorted(request.selected_image_ids) ||
      std::ranges::adjacent_find(request.selected_image_ids) != request.selected_image_ids.end()) {
    throw std::runtime_error("benchmark archive extraction IDs must be sorted and unique");
  }
  prepare_cached_image_directory(request.output_root);
  const std::filesystem::path completion = request.completion_path.empty()
                                               ? request.output_root / ".complete.json"
                                               : request.completion_path;
  const std::string& identity = request.source_identity;
  std::uint64_t image_bytes = 0U;
  std::vector<CachedImageRejection> quarantined;
  auto* const execution = request.execution ? &request.execution->execution() : nullptr;
  const auto window_size = execution ? std::clamp<std::size_t>(execution->workers() * 2, 2, 64) : 1;
  // Ready completions can drain without entering the interruptible wait.
  const auto check_completion = [&] {
    if (execution)
      if (auto error = execution->interruption())
        std::rethrow_exception(error);
    throw_if_benchmark_cancelled(request.cancel_requested);
  };
  const auto policy =
      request.quarantine_unavailable ? ImageGroupPolicy::AllowQuarantine : ImageGroupPolicy::Exact;
  if (auto proof = read_cached_image_group(request.output_root, completion, identity,
                                           request.selected_image_ids, policy,
                                           request.cancel_requested, request.trace)) {
    bool healthy = true;
    BenchmarkCompletionWindow pixels(window_size);
    if (request.image_ready)
      for (const auto id : proof->available()) {
        pixels.make_room();
        const auto generation =
            request.execution ? request.execution->image_generation(request.output_root, id) : 0;
        request.image_ready({id});
        pixels.push(request.execution ? request.execution->image_completion(request.output_root, id)
                                      : CompileExecution::Completion{},
                    [&, id, generation](std::exception_ptr failure) {
                      if (request.execution && request.execution->image_generation(
                                                   request.output_root, id) != generation)
                        throw std::runtime_error("custom cached publication generation retired");
                      if (!failure)
                        return;
                      try {
                        std::rethrow_exception(failure);
                      } catch (const BenchmarkImageReadError&) {
                      } catch (const InvalidImageError&) {
                      }
                      healthy = false;
                      if (request.execution)
                        request.execution->retire_image(request.output_root, id);
                      invalidate_cached_image_proofs(request.output_root);
                      remove_cache_path(cached_image_path(request.output_root, id));
                    });
      }
    pixels.drain();
    if (healthy) {
      if (request.progress) {
        request.progress(request.selected_image_ids.size(), request.selected_image_ids.size());
      }
      check_completion();
      return {request.source,
              request.shard,
              std::move(request.output_root),
              identity,
              std::move(proof->digest),
              proof->available().size(),
              proof->image_bytes,
              true,
              std::move(proof->quarantined)};
    }
  }
  std::optional<BenchmarkImageDecoder> default_decoder;
  if (!request.validator) {
    default_decoder.emplace();
    request.validator = [&](std::uint64_t, std::span<const std::uint8_t> bytes) {
      return default_decoder->read_header(bytes);
    };
  }
  const std::unordered_set<std::uint64_t> selected(request.selected_image_ids.begin(),
                                                   request.selected_image_ids.end());
  std::unordered_set<std::uint64_t> completed;
  completed.reserve(request.selected_image_ids.size());
  std::unordered_set<std::uint64_t> unavailable;
  unavailable.reserve(64U);
  CachedImageWriteProgress resolved_progress(request.progress, 0, selected.size());
  std::unique_ptr<BenchmarkArchive> archive_reader;
  CompileAllowance directory_allowance;
  // The publication ticket's Header jobs borrow directly from the source.
  // Keep returned archive and write credits available to that same parent.
  const auto& source_allowance =
      request.parent_allowance ? request.parent_allowance : directory_allowance;
  const auto quiesce = [&] {
    if (archive_reader && archive_reader->reclamation_useful())
      archive_reader->suspend(source_allowance);
  };
  BenchmarkCompletionWindow pixels(window_size, execution, quiesce);
  const auto publish = [&](CachedImageReady ready, bool source_read, bool delivered = false,
                           std::exception_ptr publication_error = {},
                           std::optional<BenchmarkSourceGeneration> admitted = {}) {
    pixels.make_room();
    const auto id = ready.image_id;
    if (publication_error && !ready.payload)
      std::rethrow_exception(publication_error);
    const auto bytes = ready.payload
                           ? ready.payload->size()
                           : std::filesystem::file_size(cached_image_path(request.output_root, id));
    const auto generation = admitted ? *admitted
                            : request.execution
                                ? request.execution->image_generation(request.output_root, id)
                                : 0;
    CompileExecution::Completion image_completion;
    try {
      if (publication_error)
        std::rethrow_exception(publication_error);
      if (!delivered && request.image_ready)
        request.image_ready(std::move(ready));
      if (request.execution)
        image_completion = request.execution->image_completion(request.output_root, id);
    } catch (const InvalidImageError&) {
      CompileExecution::CompletionSource rejected;
      rejected.settle(std::current_exception());
      image_completion = rejected.completion();
    }
    pixels.push(std::move(image_completion),
                [&, id, bytes, source_read, generation](std::exception_ptr failure) {
                  if (request.execution &&
                      request.execution->image_generation(request.output_root, id) != generation)
                    throw std::runtime_error("custom image publication generation retired");
                  if (failure) {
                    std::string reason;
                    try {
                      std::rethrow_exception(failure);
                    } catch (const BenchmarkImageReadError& error) {
                      reason = error.what();
                    } catch (const InvalidImageError& error) {
                      reason = error.what();
                    }
                    if (request.execution)
                      request.execution->retire_image(request.output_root, id);
                    invalidate_cached_image_proofs(request.output_root);
                    remove_cache_path(cached_image_path(request.output_root, id));
                    if (source_read) {
                      if (!request.quarantine_unavailable)
                        std::rethrow_exception(failure);
                      quarantined.push_back({id, std::move(reason)});
                      unavailable.emplace(id);
                      resolved_progress.completed(completed.size() + unavailable.size());
                    }
                    return;
                  }
                  if (completed.emplace(id).second)
                    image_bytes = checked_byte_add(image_bytes, bytes);
                  resolved_progress.completed(completed.size() + unavailable.size());
                });
  };
  if (execution)
    directory_allowance =
        execution->reserve(CompileResources::handles(1, true, request.parent_allowance ? 0U : 3U),
                           request.parent_allowance);
  const int output_descriptor =
      ::open(request.output_root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (output_descriptor < 0) {
    throw errno_error("cannot open cached benchmark image directory", request.output_root.string());
  }
  FileHandle output_directory(output_descriptor);
  if (request.activity) {
    request.activity("Checking individually cached images");
  }
  std::size_t inspected = 0U;
  for (const std::uint64_t image_id : request.selected_image_ids) {
    throw_if_benchmark_cancelled(request.cancel_requested);
    if (request.trace.accepts("benchmark.images.cache_scan") && inspected != 0U &&
        inspected % 128U == 0U) {
      MMLTK_BENCHMARK_TRACE(request.trace, "benchmark.images.cache_scan",
                            {"source", request.source}, {"shard", request.shard},
                            {"inspected_images", inspected}, {"reused_images", completed.size()},
                            {"total_images", request.selected_image_ids.size()});
    }
    if (request.trace.accepts("benchmark.images.cache_scan")) {
      ++inspected;
    }
    auto allowance = execution
                         ? execution->reserve(CompileResources::handles(1, true), source_allowance)
                         : CompileAllowance{};
    std::shared_ptr<const BenchmarkEncodedImage> payload;
    try {
      payload = BenchmarkEncodedImage::open(
          output_directory.get(), image_id, request.validator, request.cancel_requested, execution,
          std::move(allowance),
          request.execution ? request.execution->image_input(request.output_root, image_id)
                            : nullptr);
    } catch (const InvalidImageError&) {
      invalidate_cached_image_proofs(request.output_root);
      remove_cache_path(cached_image_path(request.output_root, image_id));
      continue;
    }
    if (payload) {
      const auto dimensions = std::pair{payload->header().width, payload->header().height};
      publish({image_id, dimensions, true, std::move(payload)}, false);
    }
  }
  pixels.drain();
  if (request.progress) {
    request.progress(completed.size(), selected.size());
  }
  MMLTK_BENCHMARK_TRACE(request.trace, "benchmark.images.cache_reuse", {"source", request.source},
                        {"shard", request.shard}, {"inspected_images", selected.size()},
                        {"reused_images", completed.size()}, {"reused_bytes", image_bytes});
  const auto publish_directory = [&] {
    check_completion();
    auto digest = complete_cached_image_group(
        request.output_root, completion, identity, request.selected_image_ids, image_bytes,
        request.cancel_requested, request.trace, quarantined, request.storage);
    return CachedImageDirectory{request.source,
                                request.shard,
                                std::move(request.output_root),
                                identity,
                                std::move(digest),
                                request.selected_image_ids.size() - quarantined.size(),
                                image_bytes,
                                false,
                                std::move(quarantined)};
  };
  if (completed.size() == selected.size())
    return publish_directory();
  const std::size_t pending_writes = selected.size() - completed.size() - unavailable.size();
  if (request.activity)
    request.activity("Preparing bounded selected-image cache writes");
  std::unordered_set<std::uint64_t> scheduled;
  scheduled.reserve(pending_writes);
  std::unordered_map<std::uint64_t, std::uint64_t> required_positions;
  required_positions.reserve(pending_writes);
  archive_reader = std::make_unique<BenchmarkArchive>(
      request.archive_path, execution, 0, source_allowance, request.decompression_workers, true,
      CompileAllowance{}, 1024, 0, 32768, request.trace);
  auto& reader = *archive_reader;
  BenchmarkImagePublication write_pool(
      request.output_root, request.cancel_requested, request.storage, source_allowance,
      request.execution, output_directory.get(), request.retain_encoded, reader, request.trace);
  BenchmarkImagePublication::Input input;
  if (request.activity) {
    request.activity("Scanning archive headers for selected images");
  }
  bool extraction_announced = false;
  std::uint64_t inspected_headers = 0U;
  while (scheduled.size() < pending_writes) {
    throw_if_benchmark_cancelled(request.cancel_requested);
    if (!reader.next(request.cancel_requested))
      break;
    if (request.trace.accepts("benchmark.archive.scan") && (++inspected_headers % 1024U == 0U)) {
      MMLTK_BENCHMARK_TRACE(request.trace, "benchmark.archive.scan", {"source", request.source},
                            {"shard", request.shard}, {"inspected_headers", inspected_headers},
                            {"scheduled_images", scheduled.size()},
                            {"reused_images", completed.size()});
    }
    const std::string pathname = reader.member();
    const std::optional<std::uint64_t> image_id = request.image_id_parser(pathname);
    if (image_id && selected.contains(*image_id)) {
      const auto [position, inserted] = required_positions.emplace(*image_id, reader.position());
      if (!inserted && position->second != reader.position())
        throw BenchmarkArchiveError("conflicting requested benchmark image identity");
    }
    if (!image_id || !selected.contains(*image_id) || completed.contains(*image_id) ||
        scheduled.contains(*image_id) || unavailable.contains(*image_id)) {
      continue;
    }
    reader.require_regular(kMaximumArchiveImageBytes);
    const auto entry_size = reader.size();
    if (entry_size <= 0 || static_cast<std::uint64_t>(entry_size) > kMaximumArchiveImageBytes) {
      throw std::runtime_error("selected benchmark archive image has an invalid size");
    }
    if (!extraction_announced && request.activity) {
      request.activity("Extracting selected image payloads into the cache-write queue");
      extraction_announced = true;
    }
    input = write_pool.acquire(
        checked_cast<std::size_t>(entry_size, "benchmark archive image size overflow"));
    const auto encoded = input->encoded;
    write_pool.read(input);
    BenchmarkImageHeader header;
    {
      try {
        const auto validate = [&](std::size_t) {
          header = request.validator(*image_id, encoded);
        };
        // The reader may already be suspended. Header work belongs to the retained
        // image input, including its exclusive arena under a small normal budget.
        if (execution)
          execution->run(detail::CompileTaskKind::Header, {}, validate, input->allowance);
        else
          validate(0);
      } catch (const std::bad_alloc&) {
        throw;
      } catch (const std::exception& error) {
        throw_if_benchmark_cancelled(request.cancel_requested);
        if (is_benchmark_capacity_failure(error))
          throw;
        MMLTK_BENCHMARK_TRACE(request.trace, "benchmark.images.validation_failed",
                              {"source", request.source}, {"shard", request.shard},
                              {"member", pathname}, {"image_id", *image_id},
                              {"bytes", encoded.size()}, {"reason", error.what()});
        if (!request.quarantine_unavailable) {
          throw;
        }
        quarantined.push_back(CachedImageRejection{*image_id, error.what()});
        unavailable.emplace(*image_id);
        scheduled.emplace(*image_id);
        input.reset();
        continue;
      }
    }
    // New members cannot invalidate existing subsets; replacements already invalidated during the scan.
    if (std::filesystem::exists(cached_image_path(request.output_root, *image_id)))
      invalidate_cached_image_proofs(request.output_root);
    try {
      const auto generation =
          request.execution ? request.execution->image_generation(request.output_root, *image_id)
                            : 0;
      write_pool.submit(*image_id, std::move(input), header, request.image_ready,
                        [&, generation](const CachedImageReady& ready, std::exception_ptr error) {
                          publish(ready, true, true, error, generation);
                        });
      scheduled.emplace(*image_id);
    } catch (const InvalidImageError& error) {
      if (!request.quarantine_unavailable)
        throw;
      invalidate_cached_image_proofs(request.output_root);
      remove_cache_path(cached_image_path(request.output_root, *image_id));
      quarantined.push_back({*image_id, error.what()});
      unavailable.emplace(*image_id);
      scheduled.emplace(*image_id);
    }
  }
  if (request.activity) {
    request.activity("Draining selected image cache writes");
  }
  write_pool.finish();
  pixels.drain();
  std::vector<std::uint64_t> missing;
  if (completed.size() + unavailable.size() != selected.size()) {
    missing.reserve(selected.size() - completed.size() - unavailable.size());
    for (const std::uint64_t image_id : request.selected_image_ids) {
      if (!completed.contains(image_id) && !unavailable.contains(image_id)) {
        missing.push_back(image_id);
      }
    }
    if (!request.quarantine_unavailable) {
      throw std::runtime_error(missing_archive_images_message(missing));
    }
    for (const std::uint64_t image_id : missing) {
      quarantined.push_back(CachedImageRejection{
        image_id, "verified official archive does not contain selected image"});
    }
    if (request.progress) {
      request.progress(selected.size(), selected.size());
    }
  }
  std::ranges::sort(quarantined, {}, &CachedImageRejection::image_id);
  if (request.progress) {
    request.progress(selected.size(), selected.size());
  }
  if (request.activity) {
    if (quarantined.empty()) {
      request.activity("Publishing extracted-image cache status");
    } else {
      request.activity("Quarantined " + std::to_string(quarantined.size()) +
                       " unavailable training images; publishing cache status");
    }
  }
  return publish_directory();
}
}  // namespace mmltk::backend::data::benchmark_internal
