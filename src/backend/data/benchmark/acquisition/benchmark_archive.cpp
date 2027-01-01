#include "compile_execution.h"
#include "common/system/cpu_affinity.h"
#include "detail/benchmark_archive.h"
#include "detail/benchmark_cache.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include <archive.h>
#include <archive_entry.h>
#include <filereader/Standard.hpp>
#include <rapidgzip/ParallelGzipReader.hpp>
#include <rapidgzip/gzip/isal.hpp>
#include "pch_std.h"
#include "pch_linux.h"

namespace mmltk::backend::data::benchmark_internal {
/// Schedules extraction alongside other compilation work.
using detail::CompileExecution;
/// Keeps compiler resource grants alive across archive callbacks.
using mmltk::backend::data::detail::CompileAllowance;
/// Expresses workspace, descriptor and CPU needs for reader admission.
using mmltk::backend::data::detail::CompileResources;
/// Identifies archive work for cooperative scheduling.
using mmltk::backend::data::detail::CompileTaskKind;

namespace {
/// Limits each input block to 128 KiB.
constexpr std::size_t kBlock = 128U << 10;
/// Supplies reusable 4 KiB zero spans for sparse holes.
constexpr std::array<std::uint8_t, 4096> kSparseZeros{};
/// Reserves 64 MiB for retained gzip dictionaries and index tables.
constexpr std::uint64_t kGzipIndexBytes = 64ULL << 20;

/// Interrupts oversized expansion before allocation escapes its bound, bypassing decoder catches
/// for malformed candidates. A single valid deflate block can cross the library’s soft chunk limit.
struct ArchiveChunkCapacity final {};

/// Enforces hard per-chunk limits even when one deflate block exceeds the decoder's soft threshold.
struct ArchiveChunk final : rapidgzip::ChunkData {
  /// Inherits the decoder's chunk constructors and starts with zero charged symbols.
  using rapidgzip::ChunkData::ChunkData;
  /// Bounds one chunk to 33,554,432 decoded symbols.
  static constexpr std::size_t decoded_limit = 32U << 20;
  /// Caps each boundary and footer list at 4,096 records.
  static constexpr std::size_t control_limit = 4096;
  /// Counts decoded symbols already accepted into this chunk.
  std::size_t appended = 0;

  /// Rejects an append exceeding the remaining symbol allowance.
  void check(std::size_t count) const {
    if (count > decoded_limit - appended)
      throw ArchiveChunkCapacity{};
  }

  /// Transfers a decoded vector only after checking its expansion.
  void append(rapidgzip::deflate::DecodedVector&& decoded) {
    const auto count = decoded.size();
    check(count);
    rapidgzip::ChunkData::append(std::move(decoded));
    appended += count;
  }

  /// Appends a bounded decoded view and charges its symbol count.
  void append(const rapidgzip::deflate::DecodedDataView& decoded) {
    const auto count = decoded.size();
    check(count);
    rapidgzip::ChunkData::append(decoded);
    appended += count;
  }

  /// Checks the boundary budget before forwarding encoded and decoded positions.
  bool appendDeflateBlockBoundary(std::size_t encoded, std::size_t decoded) {
    if (blockBoundaries.size() >= control_limit)
      throw ArchiveChunkCapacity{};
    return rapidgzip::ChunkData::appendDeflateBlockBoundary(encoded, decoded);
  }

  /// Rejects excess gzip footers before retaining another record.
  void appendFooter(const rapidgzip::Footer& footer) {
    if (footers.size() >= control_limit)
      throw ArchiveChunkCapacity{};
    rapidgzip::ChunkData::appendFooter(footer);
  }
};

/// Observes cancellation across header traversal and payload delivery.
using Cancellation = mmltk::common::concurrency::CancellationObservation;
/// Rejects overflow when combining offsets or workspace requirements.
using mmltk::common::math::checked_add;
/// Checks representability before narrowing archive sizes and positions.
using mmltk::common::math::checked_cast;

/// Adds consumer bytes to a 4 MiB serial allowance or 84 MiB per cache, prefetch and worker slot
/// plus 64 MiB for the parallel gzip index.
std::uint64_t archive_workspace(bool compressed, std::size_t workers, std::uint64_t workspace) {
  // Ordinary forward gzip uses the ISA-L stream, the 128-KiB read block,
  // compressed BitReader input, and bounded library state within 4 MiB.
  // Each parallel chunk retains at most 32 MiB of symbols (64 MiB while
  // markers are present), bounded control vectors, compressed input and decode
  // scratch. At most 1024 old 32-KiB windows (under 40 MiB with compression
  // and node backing) plus bounded control tables fit the 64-MiB index grant.
  // Each <=32-MiB chunk has <=64 subchunks at the reader's minimum 512-KiB
  // spacing; new/in-flight windows and container slack fit its 84-MiB slot.
  // C=max(16,w) cache slots, 2w prefetch slots and <=w decoder futures are live.
  // Opt-in bounded fetchers keep no detached speculative marker futures.
  // Control-table exhaustion retires all slots before serial replay.
  const auto backing =
      compressed && workers > 1
          ? checked_add((std::max<std::size_t>(16, workers) + 3 * workers) * (84ULL << 20),
                        kGzipIndexBytes, "archive seek workspace overflow")
          : (4ULL << 20);
  return checked_add(backing, workspace, "archive workspace overflow");
}

/// Probes the first two bytes without advancing the file cursor and treats shorter inputs as
/// uncompressed.
bool gzip_magic(const mmltk::common::io::FileHandle& file, std::uint64_t bytes) {
  std::array<unsigned char, 2> magic{};
  if (bytes >= magic.size())
    file.pread_all(magic.data(), magic.size(), 0);
  return magic[0] == 0x1f && magic[1] == 0x8b;
}

/// Separates allocation and system failures from rejected archive contents.
[[noreturn]] void failure(archive* reader, std::string_view operation) {
  const int error = archive_errno(reader);
  if (error == ENOMEM)
    throw std::bad_alloc{};
  const char* detail = archive_error_string(reader);
  const auto message = std::string(operation) + ": " + (detail ? detail : "archive failure") +
                       " (errno=" + std::to_string(error) + ")";
  if (error > 0 && error != EINVAL && error != EILSEQ)
    throw std::runtime_error(message);
  throw BenchmarkArchiveError(message);
}
}  // namespace

std::string canonical_benchmark_archive_member(std::string_view raw) {
  while (raw.starts_with("./"))
    raw.remove_prefix(2);
  if (raw.empty() || raw.front() == '/' || raw.find('\\') != std::string_view::npos ||
      raw.find('\0') != std::string_view::npos)
    throw BenchmarkArchiveError("unsafe archive member: " + std::string(raw));
  const std::filesystem::path path(raw);
  for (const auto& part : path)
    if (part == "..")
      throw BenchmarkArchiveError("traversing archive member: " + std::string(raw));
  return path.lexically_normal().generic_string();
}

std::optional<std::uint64_t> benchmark_archive_image_candidate(std::string_view path) {
  const std::size_t slash = path.find_last_of('/');
  std::string_view filename = path.substr(slash == std::string_view::npos ? 0U : slash + 1U);
  const std::size_t dot = filename.find_last_of('.');
  if (dot != std::string_view::npos)
    filename = filename.substr(0U, dot);
  const std::size_t underscore = filename.find_last_of('_');
  const std::string_view digits =
      filename.substr(underscore == std::string_view::npos ? 0U : underscore + 1U);
  if (digits.empty())
    return std::nullopt;
  std::uint64_t image_id = 0U;
  const auto parsed = std::from_chars(digits.data(), digits.data() + digits.size(), image_id);
  if (parsed.ec != std::errc{} || parsed.ptr != digits.data() + digits.size())
    return std::nullopt;
  return image_id;
}

/// Binds decoding, member locations, resource grants and observations to one open file.
struct BenchmarkArchive::Impl {
  /// Records the first encountered location and any conflicting member identity.
  struct Position {
    /// Logical byte position of the archive header including the replay origin.
    std::uint64_t header = 0;
    /// Declared member length in bytes including sparse holes.
    std::uint64_t bytes = 0;
    /// Zero-based traversal order independent of physical seek behavior.
    std::uint64_t ordinal = 0;
    /// Physical starting byte proven contiguous during consumption, when available.
    std::optional<std::uint64_t> extent;
    /// Marks unfiltered nonsparse USTAR entries eligible for header-based replay.
    bool raw = false;
    /// Indicates the same member name occurred at another ordinal.
    bool conflict = false;
  };

  /// Receives enabled suspension and completion observations.
  BenchmarkTraceSink trace;
  /// Gates byte counters and CPU timing on selected trace events.
  bool observation_enabled = false;
  /// Distinguishes first admission from later decoder restorations in observations.
  bool resumed_once = false;
  /// Stores the opened path for enabled trace events only.
  std::string source;
  /// Accumulates optional measurements across reader restarts.
  mutable BenchmarkArchiveObservation observation;
  /// Tracks the furthest source byte reached for replay accounting.
  std::uint64_t source_high = 0;
  /// Tracks the furthest decoded byte reached across seeks.
  std::uint64_t decoded_high = 0;

  /// Splits source and decoded cursor movement into fresh and repeated bytes.
  void account_read(std::uint64_t start, std::size_t count, std::uint64_t source_start,
                    std::uint64_t source_end) {
    if (!observation_enabled)
      return;
    const auto replay =
        std::min<std::uint64_t>(count, decoded_high > start ? decoded_high - start : 0);
    observation.replay_decoded_bytes += replay;
    observation.forward_decoded_bytes += count - replay;
    decoded_high = std::max(decoded_high, start + count);
    if (source_end >= source_start) {
      const auto consumed = source_end - source_start;
      const auto repeated =
          std::min(consumed, source_high > source_start ? source_high - source_start : 0);
      observation.replay_source_bytes += repeated;
      observation.forward_source_bytes += consumed - repeated;
      source_high = std::max(source_high, source_end);
    }
  }

  /// Borrows the optional compile scheduler for the reader lifetime.
  CompileExecution* execution;
  /// Keeps extraction work registered while the archive owner exists.
  CompileExecution::Producer producer;
  /// Supplies the resource ancestry for the next consumer and decoder.
  CompileAllowance parent_allowance;
  /// Accounts for the open descriptor independently of decoder suspension.
  CompileAllowance file_allowance;
  /// Covers the duplicated gzip descriptor until decoder teardown.
  CompileAllowance decoder_allowance;
  /// Holds the active reader and consumer workspace grant.
  CompileAllowance credits;
  /// Retains any caller-provided workspace until pause or destruction.
  CompileAllowance supplied_workspace;
  /// Pins the input inode through seeks, pauses and restores.
  mmltk::common::io::FileHandle file;
  /// Owns parallel decoding, prefetch and bounded gzip seek state.
  std::unique_ptr<rapidgzip::ParallelGzipReader<ArchiveChunk>> gzip;
  /// Owns the forward-only inflater for serial operation or fallback.
  std::unique_ptr<rapidgzip::IsalInflateWrapper> streaming;
  /// Checks consumed gzip members when verification is enabled.
  rapidgzip::CRC32Calculator stream_crc;
  /// Counts decoded member bytes modulo two to the power of 32 for footer comparison.
  std::uint32_t stream_member_bytes = 0;
  /// Tracks the serial decoder's logical byte cursor.
  std::uint64_t stream_offset = 0;
  /// Selects serial inflation, including replay after parallel capacity exhaustion.
  bool streaming_mode = false;
  /// Distinguishes clean gzip member completion from premature input exhaustion.
  bool stream_boundary = false;
  /// Marks the switch to evicting old parallel decoder dictionaries.
  bool rolling_windows = false;
  /// Remembers exhaustion of bounded gzip control storage.
  bool control_capacity_reached = false;
  /// Supplies the current consumer's cancellation observation to nested reads.
  Cancellation cancellation;
  /// Backs libarchive callbacks and bounded positional reads.
  std::vector<char> block;
  /// Owns materialized member data returned as a borrowed span.
  std::vector<std::uint8_t> bytes;
  /// Owns format parsing and releases the archive handle on reset.
  std::unique_ptr<archive, decltype(&archive_read_free)> reader{nullptr, archive_read_free};
  /// Borrows the current header from the active format reader.
  archive_entry* entry = nullptr;
  /// Retains stable name keys and encountered positions across decoder teardown.
  std::unordered_map<std::string, Position> positions;
  /// Holds the canonical current name or its unsafe spelling for diagnostics.
  std::string name;
  /// Logical start byte for the next input callback.
  std::uint64_t offset = 0;
  /// Logical starting byte of the block currently lent to the parser.
  std::uint64_t block_offset = 0;
  /// Adds the replay base to format-relative header offsets.
  std::uint64_t origin = 0;
  /// Opened file length in bytes used to bound direct reads.
  std::uint64_t file_size = 0;
  /// Assigns the next stable zero-based member number.
  std::uint64_t next_ordinal = 0;
  /// Identifies the opened file by device, inode, length and modification and change timestamps.
  std::array<std::uint64_t, 7> generation{};
  /// Bounds borrowed addresses within the current input block.
  std::size_t block_size = 0;
  /// Records whether forward traversal has entered the archive.
  bool started = false;
  /// Selects positional reads from a proven physical extent.
  bool direct = false;
  /// Excludes symbolic and hard links from regular payload consumption.
  bool is_regular = false;
  /// Records successful normalization of the current member path.
  bool safe_name = true;
  /// Allows physical skipping and extent discovery only for uncompressed nonsparse USTAR.
  bool raw_tar = false;
  /// Indicates a gzip signature on the opened source.
  bool compressed = false;
  /// Enables gzip checksum checks on consumed data.
  bool verify_crc = true;
  /// Number of admitted decoder workers, with one selecting serial inflation.
  std::size_t decoders = 1;
  /// Requests at least one worker before resource negotiation.
  std::size_t requested_decoders = 1;
  /// Sets the dictionary eviction threshold to the requested count capped at 1,024.
  std::size_t retained_windows = 1024;
  /// Limits the gzip index to between one and 32,768 entries.
  std::size_t index_entries = 32768;
  /// Marks an admitted CPU set covering the calling thread and parallel decoder workers.
  bool external_cpus = false;
  /// Authorizes explicit retirement of independently reserved reader resources.
  bool owns_workspace = false;
  /// Counts dependent descriptors needed by the consumer continuation.
  std::size_t consumer_descriptors = 0;
  /// Records the current consumer workspace in bytes.
  std::uint64_t workspace_bytes = 0;
  /// Describes the selected member for traversal, replay or direct reads.
  Position current;

  /// Saves a continuation without allocating or copying a mutable member name. Map keys remain
  /// stable through rehash. A null member means before the first header, while an absent
  /// continuation means no suspension.
  struct Suspended {
    /// Borrows a stable map key, with null representing the position before the first header.
    const std::string* member = nullptr;
  };

  /// Distinguishes a paused forward cursor from an archive with no continuation.
  std::optional<Suspended> suspended;

  /// Opens and fingerprints one input, clamps gzip limits and admits reader backing before
  /// decoding.
  Impl(const std::filesystem::path& path, CompileExecution* owner, std::uint64_t workspace,
       const CompileAllowance& parent, std::size_t workers, bool verify_gzip_crc,
       CompileAllowance workspace_allowance, std::size_t retained_gzip_windows,
       std::size_t dependent_descriptors, std::size_t gzip_index_entries,
       const BenchmarkTraceSink& sink)
      : trace(sink),
        observation_enabled(sink.accepts("benchmark.archive.completed") ||
                            sink.accepts("benchmark.archive.suspended")),
        source(observation_enabled ? path.string() : std::string{}),
        execution(owner),
        producer(owner ? owner->open_class(detail::CompileWorkClass::Extraction)
                       : CompileExecution::Producer{}),
        parent_allowance(parent),
        file_allowance(owner ? owner->reserve(CompileResources::handles(1), parent)
                             : CompileAllowance{}),
        supplied_workspace(std::move(workspace_allowance)),
        file(mmltk::common::io::FileHandle::open_readonly(path.string())) {
    struct stat status{};
    if (::fstat(file.get(), &status) != 0)
      throw mmltk::common::io::errno_error("cannot inspect opened archive generation",
                                           path.string());
    if (status.st_size < 0)
      throw BenchmarkArchiveError("negative archive size");
    file_size = static_cast<std::uint64_t>(status.st_size);
    generation = {static_cast<std::uint64_t>(status.st_dev),
                  static_cast<std::uint64_t>(status.st_ino),
                  file_size,
                  static_cast<std::uint64_t>(status.st_mtim.tv_sec),
                  static_cast<std::uint64_t>(status.st_mtim.tv_nsec),
                  static_cast<std::uint64_t>(status.st_ctim.tv_sec),
                  static_cast<std::uint64_t>(status.st_ctim.tv_nsec)};
    consumer_descriptors = dependent_descriptors;
    compressed = gzip_magic(file, file_size);
    verify_crc = verify_gzip_crc;
    retained_windows = std::min<std::size_t>(1024, retained_gzip_windows);
    index_entries = std::clamp<std::size_t>(gzip_index_entries, 1, 32768);
    requested_decoders = std::max<std::size_t>(1, workers);
    decoders = execution ? std::size_t{1} : requested_decoders;
    resume(workspace);
  }

  /// Reports enabled totals and releases decoder and file backing before returning their credits.
  ~Impl() {
    trace_benchmark_event(trace, "benchmark.archive.completed", [&] {
      auto fields = benchmark_observation_fields(observation);
      fields["source"] = source;
      return fields;
    });
    reader.reset();
    gzip.reset();
    streaming.reset();
    decoder_allowance.retire_descriptors();
    decoder_allowance = {};
    file = {};
    file_allowance.retire_descriptors();
    file_allowance.retire_workspace();
    std::vector<std::uint8_t>().swap(bytes);
    std::vector<char>().swap(block);
    if (owns_workspace) {
      credits.retire_workspace();
      credits.retire_descriptors();
    }
  }

  /// Uses supplied capacity or reserves a complete reader, falling back to cooperative serial
  /// decoding if parallel workers cannot fit.
  void resume(std::uint64_t workspace) {
    if (reader)
      return;
    if (observation_enabled) {
      if (resumed_once)
        ++observation.restores;
      resumed_once = true;
    }
    workspace_bytes = workspace;
    external_cpus = false;
    if (!credits)
      owns_workspace = false;
    if (execution) {
      const auto workspace_for = [&](std::size_t workers) {
        return archive_workspace(compressed, workers, workspace);
      };
      if (supplied_workspace) {
        if (supplied_workspace.bytes() < workspace_for(1))
          throw BenchmarkArchiveError("archive format exceeds its admitted consumer envelope");
        credits = supplied_workspace;
      }
      // The fixed grant includes the calling CPU and decoder workers, leaving a
      // CPU for consumers. Otherwise use a cooperatively admitted serial reader.
      if (!credits && compressed && !streaming_mode && requested_decoders > 1 &&
          execution->workers() > 3) {
        for (auto wanted = std::min(execution->workers() - 1, requested_decoders + 1); wanted > 2;
             --wanted) {
          auto available =
              execution->try_reserve({workspace_for(wanted - 1), 0, consumer_descriptors == 0,
                                      wanted, false, consumer_descriptors},
                                     parent_allowance);
          if (available) {
            credits = std::move(*available);
            decoders = wanted - 1;
            external_cpus = true;
            owns_workspace = true;
            break;
          }
        }
      }
      // Metadata sources already committed their input descriptor pair before
      // transfer. The consumer continuation is admitted against physical capacity
      // before allocating a decoder or retaining any archive input bytes.
      if (!credits) {
        decoders = 1;
        credits = execution->reserve(
            {workspace_for(decoders), 0, consumer_descriptors == 0, 0, false, consumer_descriptors},
            parent_allowance);
        owns_workspace = true;
      }
    }
    streaming_mode = compressed && decoders == 1;
    block.resize(kBlock);
    if (compressed && execution && !decoder_allowance)
      decoder_allowance = execution->reserve(CompileResources::handles(1), parent_allowance);
    cpu([&] {
      if (compressed)
        reset_decoder();
      open(0);
    });
  }

  /// Retires prior decoder backing before constructing a replacement under the same grant.
  void reset_decoder() {
    if (observation_enabled)
      ++observation.decoder_opens;
    // Retire worker, cache, dictionary and compressed-reader backing before
    // constructing a replacement under the same allowance.
    gzip.reset();
    streaming.reset();
    if (execution && !decoder_allowance)
      decoder_allowance = execution->reserve(CompileResources::handles(1), parent_allowance);
    if (streaming_mode) {
      streaming = std::make_unique<rapidgzip::IsalInflateWrapper>(
          rapidgzip::gzip::BitReader(std::make_unique<rapidgzip::StandardFileReader>(file.get())));
      streaming->setFileType(rapidgzip::FileType::GZIP);
      streaming->setStartWithHeader(true);
      streaming->setStoppingPoints(rapidgzip::StoppingPoint::END_OF_STREAM);
      stream_offset = 0;
      stream_member_bytes = 0;
      stream_boundary = false;
      stream_crc.reset();
      stream_crc.setEnabled(verify_crc);
    } else {
      gzip = std::make_unique<rapidgzip::ParallelGzipReader<ArchiveChunk>>(
          std::make_unique<rapidgzip::StandardFileReader>(file.get()), decoders);
      gzip->setCRC32Enabled(verify_crc);
      gzip->setIndexEntryLimit(index_entries);
      rolling_windows = false;
    }
  }

  /// Enables dictionary eviction once the retained-window limit is reached.
  void roll_windows() {
    if (gzip && !rolling_windows && gzip->availableWindowCount() >= retained_windows) {
      gzip->setKeepIndex(false);
      rolling_windows = true;
    }
  }

  /// Switches to a fresh serial decoder for bounded replay.
  void use_streaming() {
    streaming_mode = true;
    reset_decoder();
  }

  /// Inflates up to the requested bytes, checking member sizes, enabled CRCs and truncation.
  std::size_t stream_read(char* output, std::size_t count) {
    for (;;) {
      throw_if_benchmark_cancelled(cancellation);
      const auto source_start = observation_enabled ? streaming->tellCompressed() / 8 : 0;
      const auto decoded_start = observation_enabled ? stream_offset : 0;
      const auto [read, footer] =
          streaming->readStream(reinterpret_cast<std::uint8_t*>(output), count);
      if (observation_enabled)
        account_read(decoded_start, read, source_start, streaming->tellCompressed() / 8);
      stream_crc.update(output, read);
      stream_member_bytes += static_cast<std::uint32_t>(read);
      stream_offset = checked_add(stream_offset, read, "gzip stream offset overflow");
      if (footer) {
        (void)stream_crc.verify(footer->gzipFooter.crc32);
        if (stream_member_bytes != footer->gzipFooter.uncompressedSize)
          throw BenchmarkArchiveError("consumed gzip member size mismatch");
        stream_member_bytes = 0;
        stream_crc.reset();
        stream_boundary = true;
      } else if (read)
        stream_boundary = false;
      else if (!stream_boundary)
        throw BenchmarkArchiveError("truncated consumed gzip stream");
      if (read || !footer)
        return read;
    }
  }

  /// Seeks within retained gzip history or replays a prefix, rejecting premature exhaustion.
  void position_decoder(std::uint64_t start) {
    if (gzip) {
      try {
        if (start < gzip->tell()) {
          if (rolling_windows)
            use_streaming();
          else
            gzip->seek(checked_cast<long long>(start, "archive seek overflow"));
        }
        while (gzip && gzip->tell() < start) {
          throw_if_benchmark_cancelled(cancellation);
          roll_windows();
          const auto decoded_start = observation_enabled ? gzip->tell() : 0;
          const auto source_start = observation_enabled ? gzip->tellCompressed() / 8 : 0;
          const auto count =
              gzip->read(-1, nullptr, std::min<std::uint64_t>(kBlock, start - gzip->tell()));
          if (observation_enabled)
            account_read(decoded_start, count, source_start, gzip->tellCompressed() / 8);
          if (!count)
            throw BenchmarkArchiveError("gzip seek exceeds consumed source");
          roll_windows();
        }
      } catch (const ArchiveChunkCapacity&) {
        use_streaming();
      } catch (const rapidgzip::IndexCapacityExceeded&) {
        control_capacity_reached = true;
        use_streaming();
      }
    }
    if (streaming) {
      if (start < stream_offset)
        reset_decoder();
      while (stream_offset < start) {
        if (!stream_read(block.data(),
                         std::min<std::uint64_t>(block.size(), start - stream_offset)))
          throw BenchmarkArchiveError("gzip replay exceeds consumed source");
      }
    }
  }

  /// Fills one input block, replaying only to this callback's cursor on parallel capacity failure.
  std::size_t read_source() {
    if (!compressed) {
      const auto count = checked_cast<std::size_t>(
          std::min<std::uint64_t>(block.size(), file_size - offset), "archive read size overflow");
      if (count)
        file.pread_all(block.data(), count, offset);
      if (observation_enabled)
        account_read(offset, count, offset, offset + count);
      return count;
    }
    roll_windows();
    if (gzip) {
      try {
        const auto decoded_start = observation_enabled ? gzip->tell() : 0;
        const auto source_start = observation_enabled ? gzip->tellCompressed() / 8 : 0;
        const auto count = gzip->read(block.data(), block.size());
        if (observation_enabled)
          account_read(decoded_start, count, source_start, gzip->tellCompressed() / 8);
        roll_windows();
        return count;
      } catch (const ArchiveChunkCapacity&) {
        use_streaming();
      } catch (const rapidgzip::IndexCapacityExceeded&) {
        control_capacity_reached = true;
        use_streaming();
      }
    }
    // A failed chunk has delivered none of this callback's bytes to libarchive.
    // Replay only to that callback's logical cursor, leaving the format reader
    // and all already delivered member spans intact. No tail is drained.
    position_decoder(offset);
    return stream_read(block.data(), block.size());
  }

  /// Lends the current block to libarchive and translates read exceptions into fatal status.
  static la_ssize_t read_callback(archive* reader, void* context, const void** out) noexcept {
    auto& self = *static_cast<Impl*>(context);
    try {
      self.block_offset = self.offset;
      self.block_size = self.read_source();
      self.offset += self.block_size;
      *out = self.block.data();
      return checked_cast<la_ssize_t>(self.block_size, "archive read size overflow");
    } catch (const std::bad_alloc&) {
      archive_set_error(reader, ENOMEM, "%s", "archive allocation failed");
    } catch (const std::exception& error) {
      archive_set_error(reader, self.compressed ? EINVAL : EIO, "%s", error.what());
    }
    return ARCHIVE_FATAL;
  }

  /// Skips bounded uncompressed USTAR bytes only when decoder and sparse state permit it.
  static la_int64_t skip_callback(archive* reader, void* context, la_int64_t requested) noexcept {
    auto& self = *static_cast<Impl*>(context);
    // libarchive asks only after its format/filter has accounted for buffered
    // data and format records. Never skip decoder state or sparse logical data.
    if (requested <= 0 || self.compressed || !self.raw_tar ||
        archive_format(reader) != ARCHIVE_FORMAT_TAR_USTAR || archive_filter_count(reader) != 1 ||
        archive_filter_code(reader, 0) != ARCHIVE_FILTER_NONE || !self.entry ||
        archive_entry_sparse_count(self.entry) != 0)
      return 0;
    const auto count = static_cast<std::uint64_t>(requested);
    if (self.offset > self.file_size || count > self.file_size - self.offset) {
      archive_set_error(reader, EINVAL, "%s", "raw archive skip exceeds opened file extent");
      return ARCHIVE_FATAL;
    }
    self.offset += count;
    self.block_size = 0;
    return requested;
  }

  /// Starts a format reader at the selected logical offset with cancellation support.
  void open(std::uint64_t start, Cancellation requested_cancellation = {},
            std::uint64_t ordinal = 0) {
    cancellation = requested_cancellation;
    reader.reset();
    entry = nullptr;
    started = false;
    raw_tar = false;
    direct = false;
    origin = offset = start;
    next_ordinal = ordinal;
    try {
      position_decoder(start);
    } catch (const std::bad_alloc&) {
      throw;
    } catch (const std::exception& error) {
      throw_if_benchmark_cancelled(cancellation);
      throw BenchmarkArchiveError(error.what());
    }
    reader.reset(archive_read_new());
    if (!reader)
      throw std::bad_alloc{};
    if (archive_read_support_filter_all(reader.get()) < ARCHIVE_WARN ||
        archive_read_support_format_tar(reader.get()) < ARCHIVE_WARN ||
        archive_read_support_format_zip(reader.get()) < ARCHIVE_WARN)
      failure(reader.get(), "cannot configure archive");
    const auto status =
        archive_read_open2(reader.get(), this, nullptr, read_callback, skip_callback, nullptr);
    throw_if_benchmark_cancelled(cancellation);
    if (status < ARCHIVE_WARN)
      failure(reader.get(), "cannot open archive");
  }

  /// Advances one entry and records conflicts as encountered without scanning unused tails.
  bool next_header(Cancellation observed) {
    auto& s = *this;
    s.cancellation = observed;
    throw_if_benchmark_cancelled(observed);
    if (s.direct) {
      s.open(s.current.header, observed, s.current.ordinal);
      s.direct = false;
      if (!next_header(observed))
        return false;
    }
    int status = ARCHIVE_RETRY;
    for (int retry = 0; retry < 8 && status == ARCHIVE_RETRY; ++retry)
      status = archive_read_next_header(s.reader.get(), &s.entry);
    throw_if_benchmark_cancelled(observed);
    s.started = true;
    if (status == ARCHIVE_EOF)
      return false;
    if (status != ARCHIVE_OK && status != ARCHIVE_WARN)
      failure(s.reader.get(), "cannot read archive header");
    const char* path = archive_entry_pathname(s.entry);
    if (!path)
      throw BenchmarkArchiveError("archive member has no name");
    s.safe_name = true;
    try {
      s.name = (std::string_view(path) == "." || std::string_view(path) == "./")
                   ? "."
                   : canonical_benchmark_archive_member(path);
    } catch (const BenchmarkArchiveError&) {
      s.name = path;
      s.safe_name = false;
    }
    s.is_regular = archive_entry_filetype(s.entry) == AE_IFREG && !archive_entry_symlink(s.entry) &&
                   !archive_entry_hardlink(s.entry);
    const auto size = archive_entry_size(s.entry);
    if (size < 0)
      throw BenchmarkArchiveError("negative archive member size");
    s.current = {
      checked_add(s.origin,
                  checked_cast<std::uint64_t>(archive_read_header_position(s.reader.get()),
                                              "archive header position overflow"),
                  "archive position overflow"),
      static_cast<std::uint64_t>(size),
      s.next_ordinal++,
      {}};
    s.raw_tar = !s.compressed && archive_filter_count(s.reader.get()) == 1 &&
                archive_filter_code(s.reader.get(), 0) == ARCHIVE_FILTER_NONE &&
                archive_format(s.reader.get()) == ARCHIVE_FORMAT_TAR_USTAR &&
                archive_entry_sparse_count(s.entry) == 0;
    // Member locations are canonical metadata; conflicting required identities are
    // checked by consumers when encountered, never by draining an unused tail.
    s.current.raw = archive_format(s.reader.get()) == ARCHIVE_FORMAT_TAR_USTAR &&
                    archive_entry_sparse_count(s.entry) == 0 &&
                    archive_filter_count(s.reader.get()) == 1 &&
                    archive_filter_code(s.reader.get(), 0) == ARCHIVE_FILTER_NONE;
    const auto [stored, inserted] = s.positions.try_emplace(s.name, s.current);
    if (!inserted && stored->second.ordinal != s.current.ordinal)
      stored->second.conflict = true;
    return true;
  }

  /// Tracks a single member's logical output, pending borrowed data and possible direct extent.
  struct MemberRead {
    /// Counts logical bytes delivered, including synthesized zeros.
    std::uint64_t written = 0;
    /// Logical member offset at which the next data block begins.
    std::uint64_t offset = 0;
    /// Borrows unread payload until the next libarchive block request.
    std::span<const std::uint8_t> pending{};
    /// Tracks the first physical payload byte while direct contiguity remains possible.
    std::optional<std::uint64_t> extent{};
    /// Requires successive borrowed blocks to follow exactly in file and member order.
    bool contiguous = false;
    /// Marks completion of archive data blocks, allowing any final sparse hole.
    bool eof = false;
  };

  /// Requires the entire direct member range to fit the opened file.
  void validate_direct() const {
    if (!current.extent || *current.extent > file_size ||
        current.bytes > file_size - *current.extent)
      throw BenchmarkArchiveError("archive member position exceeds opened file bounds");
  }

  /// Checks a borrowed block against logical member bounds and detects truncated nonsparse
  /// payloads.
  void read_block(MemberRead& state) {
    throw_if_benchmark_cancelled(cancellation);
    const void* data = nullptr;
    std::size_t count = 0;
    la_int64_t block_member_offset = 0;
    int status = ARCHIVE_RETRY;
    for (int retry = 0; retry < 8 && status == ARCHIVE_RETRY; ++retry)
      status = archive_read_data_block(reader.get(), &data, &count, &block_member_offset);
    throw_if_benchmark_cancelled(cancellation);
    if (observation_enabled)
      ++observation.read_blocks;
    if (status == ARCHIVE_EOF) {
      state.eof = true;
      state.offset = current.bytes;
      if (state.written != current.bytes && (!entry || archive_entry_sparse_count(entry) == 0))
        throw BenchmarkArchiveError("truncated archive member: " + name);
      return;
    }
    if (status != ARCHIVE_OK)
      failure(reader.get(), "cannot read archive member");
    if (block_member_offset < 0 ||
        static_cast<std::uint64_t>(block_member_offset) < state.written ||
        static_cast<std::uint64_t>(block_member_offset) > current.bytes ||
        count > current.bytes - static_cast<std::uint64_t>(block_member_offset))
      throw BenchmarkArchiveError("archive data block exceeds member extent");
    const auto address = reinterpret_cast<std::uintptr_t>(data),
               base = reinterpret_cast<std::uintptr_t>(block.data());
    const bool borrowed =
        address >= base && address - base <= block_size && count <= block_size - (address - base);
    if (state.contiguous && borrowed &&
        static_cast<std::uint64_t>(block_member_offset) == state.written) {
      const auto physical = checked_add(block_offset, address - base, "archive extent overflow");
      if (!state.extent)
        state.extent = physical;
      else
        state.contiguous = physical == *state.extent + state.written;
    } else
      state.contiguous = false;
    state.offset = static_cast<std::uint64_t>(block_member_offset);
    state.pending = {static_cast<const std::uint8_t*>(data), count};
  }

  /// Delivers holes and payload synchronously within a byte budget and returns the bytes consumed.
  template <class Consumer>
  std::uint64_t emit(MemberRead& state, std::uint64_t budget, Consumer&& consumer) {
    const auto before = state.written;
    while (budget && state.written < state.offset) {
      throw_if_benchmark_cancelled(cancellation);
      const auto count = std::min(
          {budget, state.offset - state.written, static_cast<std::uint64_t>(kSparseZeros.size())});
      consumer(std::span(kSparseZeros).first(count), state.written);
      state.written += count;
      budget -= count;
    }
    if (budget && !state.pending.empty()) {
      throw_if_benchmark_cancelled(cancellation);
      const auto count = std::min<std::uint64_t>(budget, state.pending.size());
      consumer(state.pending.first(count), state.written);
      state.pending = state.pending.subspan(count);
      state.written += count;
    }
    return state.written - before;
  }

  /// Caches a proven contiguous range only for the matching header.
  void finish_member(const MemberRead& state) {
    if (state.contiguous && state.extent && *state.extent <= file_size &&
        current.bytes <= file_size - *state.extent) {
      current.extent = state.extent;
      auto& position = positions.at(name);
      if (position.header == current.header)
        position.extent = state.extent;
    }
  }

  /// Traverses until a header matches or input ends, checking cancellation and yielding after 64
  /// misses.
  template <class Match>
  bool scan(Match&& match, Cancellation observed) {
    for (;;) {
      bool found = false, exhausted = false;
      // Replaying a format context advances metadata under one bounded CPU grant.
      // Cancellation remains checked at every header, and unrelated classes get
      // another scheduling boundary after at most 64 skipped entries.
      cpu([&] {
        for (unsigned i = 0; i < 64; ++i) {
          if (!next_header(observed)) {
            exhausted = true;
            break;
          }
          if (match()) {
            found = true;
            break;
          }
          if (observation_enabled)
            ++observation.skipped_headers;
        }
      });
      if (found || exhausted)
        return found;
    }
  }

  /// Runs cooperative archive work or applies granted CPU affinity, restoring the caller's
  /// placement on return or exception.
  void cpu(const std::function<void()>& work, bool read_turn = false) const {
    const auto body = [&] {
      detail::CompileObservationClock clock(observation_enabled, true);
      const auto finish = [&] {
        if (!observation_enabled)
          return;
        const auto elapsed = clock.elapsed();
        observation.body_cpu_ns += elapsed;
        observation.cpu_incomplete |= clock.incomplete() || external_cpus;
        if (read_turn) {
          ++observation.read_turns;
          observation.max_turn_cpu_ns = std::max(observation.max_turn_cpu_ns, elapsed);
        }
      };
      try {
        work();
      } catch (...) {
        finish();
        throw;
      }
      finish();
    };
    if (execution && !external_cpus)
      execution->run(CompileTaskKind::Archive, {}, [&](std::size_t) { body(); }, credits);
    else if (external_cpus) {
      // Native decoder workers inherit exactly the elastic CPUs held by this
      // allowance. Restore each caller's affinity across shared reader handoffs.
      const auto previous = mmltk::common::system::allowed_cpu_set();
      const auto granted = credits.cpus();
      mmltk::common::system::set_thread_affinity(std::vector<int>(granted.begin(), granted.end()));
      try {
        body();
      } catch (...) {
        mmltk::common::system::set_thread_affinity(previous);
        throw;
      }
      mmltk::common::system::set_thread_affinity(previous);
    } else
      body();
  }
};

BenchmarkArchive::InputRequirement BenchmarkArchive::input_requirement(
    const std::filesystem::path& path, std::uint64_t workspace, std::size_t workers) {
  const auto file = mmltk::common::io::FileHandle::open_readonly(path.string());
  const bool compressed = gzip_magic(file, file.size());
  return {archive_workspace(compressed, std::max<std::size_t>(1, workers), workspace),
          compressed ? 2U : 1U};
}

BenchmarkArchive::BenchmarkArchive(const std::filesystem::path& path, CompileExecution* execution,
                                   std::uint64_t workspace, const CompileAllowance& parent,
                                   std::size_t workers, bool verify_gzip_crc,
                                   CompileAllowance workspace_allowance,
                                   std::size_t retained_gzip_windows,
                                   std::size_t consumer_descriptors, std::size_t gzip_index_entries,
                                   const BenchmarkTraceSink& trace)
    : impl_(std::make_unique<Impl>(path, execution, workspace, parent, workers, verify_gzip_crc,
                                   std::move(workspace_allowance), retained_gzip_windows,
                                   consumer_descriptors, gzip_index_entries, trace)) {
}

BenchmarkArchive::~BenchmarkArchive() = default;

bool BenchmarkArchive::next(Cancellation cancellation) {
  restore(cancellation);
  auto& s = *impl_;
  s.cancellation = cancellation;
  throw_if_benchmark_cancelled(cancellation);
  if (!s.reader)
    s.resume(s.workspace_bytes);
  bool result = false;
  s.cpu([&] { result = s.next_header(cancellation); });
  return result;
}

const std::string& BenchmarkArchive::member() const {
  return impl_->name;
}

bool BenchmarkArchive::regular() const {
  return impl_->is_regular;
}

std::uint64_t BenchmarkArchive::size() const {
  return impl_->current.bytes;
}

std::uint64_t BenchmarkArchive::position() const {
  return impl_->current.ordinal;
}

BenchmarkArchive::MemberPosition BenchmarkArchive::member_position() const {
  const auto& s = *impl_;
  MemberPosition result;
  result.generation_ = s.generation;
  result.member_ = s.name;
  result.header_ = s.current.header;
  result.ordinal_ = s.current.ordinal;
  result.bytes_ = s.current.bytes;
  result.extent_ = s.current.extent;
  result.raw_ = s.current.raw;
  return result;
}

bool BenchmarkArchive::seek(const MemberPosition& position, Cancellation cancellation) {
  auto& s = *impl_;
  if (position.generation_ != s.generation)
    throw BenchmarkArchiveError("archive member position belongs to a replaced source generation");
  if (position.extent_ &&
      (*position.extent_ > s.file_size || position.bytes_ > s.file_size - *position.extent_))
    throw BenchmarkArchiveError("archive member position exceeds opened file bounds");
  const auto [stored, inserted] = s.positions.try_emplace(
      position.member_, Impl::Position{position.header_, position.bytes_, position.ordinal_,
                                       position.extent_, position.raw_});
  if (!inserted &&
      (stored->second.ordinal != position.ordinal_ || stored->second.bytes != position.bytes_))
    throw BenchmarkArchiveError("archive member position conflicts with consumed identity");
  return seek(position.member_, cancellation);
}

void BenchmarkArchive::require_regular(std::uint64_t limit) const {
  if (!impl_->safe_name)
    throw BenchmarkArchiveError("unsafe consumed archive member: " + member());
  if (!regular() || size() > limit || size() > std::numeric_limits<std::size_t>::max())
    throw BenchmarkArchiveError("archive member type or size exceeds admission: " + member());
  if (impl_->positions.at(member()).conflict)
    throw BenchmarkArchiveError("conflicting consumed archive member: " + member());
}

void BenchmarkArchive::consume(
    std::uint64_t limit,
    const std::function<void(std::span<const std::uint8_t>, std::uint64_t)>& consumer,
    Cancellation cancellation) {
  restore(cancellation);
  auto& s = *impl_;
  s.cancellation = cancellation;
  require_regular(limit);
  if (s.direct) {
    s.validate_direct();
    const auto buffer = std::span(reinterpret_cast<std::uint8_t*>(s.block.data()), s.block.size());
    for (std::uint64_t offset = 0; offset < size();) {
      throw_if_benchmark_cancelled(cancellation);
      const auto count = std::min<std::uint64_t>(buffer.size(), size() - offset);
      s.file.pread_all(buffer.data(), count, *s.current.extent + offset);
      if (s.observation_enabled)
        s.account_read(*s.current.extent + offset, count, *s.current.extent + offset,
                       *s.current.extent + offset + count);
      consumer(buffer.first(count), offset);
      offset += count;
    }
    return;
  }
  Impl::MemberRead state{.contiguous = s.raw_tar};
  do {
    s.cpu([&] { s.read_block(state); });
    // Arbitrary consumers can admit, publish or wait; none holds a CPU grant.
    (void)s.emit(state, std::numeric_limits<std::uint64_t>::max(), consumer);
  } while (!state.eof);
  s.finish_member(state);
}

void BenchmarkArchive::read_into(std::span<std::uint8_t> output, Cancellation cancellation) {
  restore(cancellation);
  auto& s = *impl_;
  s.cancellation = cancellation;
  if (size() != output.size())
    throw BenchmarkArchiveError("archive member size disagrees with destination");
  require_regular(output.size());
  constexpr std::uint64_t turn_bytes = 1U << 20;
  constexpr unsigned turn_blocks = 8;
  Impl::MemberRead state{.contiguous = s.raw_tar};
  if (s.direct)
    s.validate_direct();
  do {
    s.cpu(
        [&] {
          unsigned blocks = 0;
          std::uint64_t copied = 0;
          const auto copy = [&](std::span<const std::uint8_t> bytes, std::uint64_t offset) {
            std::memcpy(output.data() + offset, bytes.data(), bytes.size());
            if (s.observation_enabled)
              s.observation.copied_bytes += bytes.size();
          };
          while (copied < turn_bytes) {
            throw_if_benchmark_cancelled(cancellation);
            if (s.direct) {
              if (state.written == size()) {
                state.eof = true;
                break;
              }
              if (blocks == turn_blocks)
                break;
              const auto count = std::min({static_cast<std::uint64_t>(kBlock),
                                           size() - state.written, turn_bytes - copied});
              s.file.pread_all(output.data() + state.written, count,
                               *s.current.extent + state.written);
              if (s.observation_enabled) {
                s.account_read(*s.current.extent + state.written, count,
                               *s.current.extent + state.written,
                               *s.current.extent + state.written + count);
                s.observation.copied_bytes += count;
                ++s.observation.read_blocks;
              }
              state.written += count;
              copied += count;
              ++blocks;
              continue;
            }
            copied += s.emit(state, turn_bytes - copied, copy);
            if (state.eof || copied == turn_bytes || blocks == turn_blocks)
              break;
            s.read_block(state);
            ++blocks;
          }
          if (s.observation_enabled) {
            s.observation.max_turn_blocks =
                std::max<std::uint64_t>(s.observation.max_turn_blocks, blocks);
            s.observation.max_turn_bytes = std::max(s.observation.max_turn_bytes, copied);
          }
        },
        true);
  } while (!state.eof || state.written != size());
  if (!s.direct)
    s.finish_member(state);
}

std::span<const std::uint8_t> BenchmarkArchive::read(std::uint64_t limit,
                                                     Cancellation cancellation) {
  restore(cancellation);
  require_regular(limit);
  impl_->bytes.resize(checked_cast<std::size_t>(size(), "archive member size overflow"));
  read_into(impl_->bytes, cancellation);
  return impl_->bytes;
}

bool BenchmarkArchive::seek(std::string_view member, Cancellation cancellation) {
  auto& s = *impl_;
  s.suspended.reset();
  const auto found = s.positions.find(std::string(member));
  if (found == s.positions.end())
    return false;
  const auto position = found->second;
  if (position.conflict)
    throw BenchmarkArchiveError("conflicting requested archive member: " + std::string(member));
  if (!s.reader)
    s.resume(s.workspace_bytes);
  if (position.extent) {
    s.name = found->first;
    s.current = position;
    s.is_regular = true;
    s.safe_name = true;
    s.direct = true;
    return true;
  }
  if (position.raw) {
    s.cpu([&] { s.open(position.header, cancellation, position.ordinal); });
    if (!next(cancellation) || s.name != member)
      throw BenchmarkArchiveError("archive seek identity mismatch");
    return true;
  }
  // ZIP and extended tar keep the library's full format context. A requested
  // reread is necessary; this is never a census or separate validation pass.
  s.cpu([&] { s.open(0, cancellation); });
  if (s.scan([&] { return s.name == member; }, cancellation))
    return true;
  throw BenchmarkArchiveError("archive member disappeared from opened generation");
}

void BenchmarkArchive::visit_known(std::span<const std::string> members,
                                   const std::function<void(std::size_t)>& consume,
                                   Cancellation cancellation) {
  auto& s = *impl_;
  s.suspended.reset();

  /// Pairs a requested entry with its original index for physical-order visitation.
  struct Required {
    /// Identifies the caller's member slot after reordering.
    std::size_t index;
    /// Supplies the expected ordinal and extent for replay validation.
    Impl::Position position;
  };

  std::vector<Required> ordered;
  ordered.reserve(members.size());
  for (std::size_t i = 0; i < members.size(); ++i) {
    throw_if_benchmark_cancelled(cancellation);
    const auto found = s.positions.find(members[i]);
    if (found == s.positions.end())
      throw BenchmarkArchiveError("missing requested archive member: " + members[i]);
    ordered.push_back({i, found->second});
  }
  std::ranges::sort(ordered, {}, [](const Required& row) { return row.position.ordinal; });
  if (ordered.empty())
    return;
  for (std::size_t i = 1; i < ordered.size(); ++i)
    if (ordered[i - 1].position.ordinal == ordered[i].position.ordinal)
      throw BenchmarkArchiveError("duplicate required archive member: " +
                                  members[ordered[i].index]);
  if (!s.reader)
    s.resume(s.workspace_bytes);
  const bool direct = std::ranges::all_of(
      ordered, [](const Required& row) { return row.position.extent.has_value(); });
  // A fresh resumed reader is already at zero. Otherwise restart exactly once
  // for the batch; all context-dependent members share this forward traversal.
  if (!direct && (s.started || s.origin != 0 || s.direct))
    s.cpu([&] { s.open(0, cancellation); });
  for (const auto& required : ordered) {
    throw_if_benchmark_cancelled(cancellation);
    const auto& name = members[required.index];
    if (required.position.conflict)
      throw BenchmarkArchiveError("conflicting requested archive member: " + name);
    if (direct) {
      if (!seek(name, cancellation))
        throw BenchmarkArchiveError("archive member disappeared from opened generation");
    } else {
      restore(cancellation);
      if (!s.reader)
        s.resume(s.workspace_bytes);
      const bool found =
          s.scan([&] { return s.current.ordinal >= required.position.ordinal; }, cancellation);
      if (!found)
        throw BenchmarkArchiveError("archive member disappeared from opened generation");
      // ZIP data descriptors make byte positions depend on prior read/skip work.
      // Stable entry order preserves identity across both traversal paths.
      if (position() != required.position.ordinal || member() != name ||
          size() != required.position.bytes)
        throw BenchmarkArchiveError("archive visit identity mismatch: expected " + name +
                                    " at entry " + std::to_string(required.position.ordinal) +
                                    ", found " + member() + " at entry " +
                                    std::to_string(position()));
    }
    consume(required.index);
  }
}

void BenchmarkArchive::suspend() noexcept {
  auto& s = *impl_;
  if (s.reader && !s.suspended) {
    s.suspended.emplace();
    if (s.started || s.direct) {
      const auto found = s.positions.find(s.name);
      if (found != s.positions.end())
        s.suspended->member = &found->first;
    }
  }
  pause();
}

void BenchmarkArchive::suspend(const CompileAllowance& parent) noexcept {
  suspend();
  impl_->parent_allowance = parent;
}

void BenchmarkArchive::restore(Cancellation cancellation) {
  if (!impl_->suspended)
    return;
  const auto position = std::exchange(impl_->suspended, {});
  if (!position->member)
    return;
  try {
    if (!seek(*position->member, cancellation))
      throw BenchmarkArchiveError(
          "suspended archive cursor disappeared from its opened generation");
  } catch (...) {
    pause();
    impl_->suspended = position;
    throw;
  }
}

void BenchmarkArchive::pause() noexcept {
  auto& s = *impl_;
  if (s.reader && s.observation_enabled) {
    ++s.observation.suspensions;
    if (s.observation.suspensions <= 8)
      trace_benchmark_event(s.trace, "benchmark.archive.suspended", [&] {
        auto fields = benchmark_observation_fields(s.observation);
        fields["source"] = s.source;
        fields["member"] = s.name;
        return fields;
      });
  }
  s.reader.reset();
  s.entry = nullptr;
  s.gzip.reset();
  s.streaming.reset();
  s.decoder_allowance.retire_descriptors();
  s.decoder_allowance = {};
  std::vector<std::uint8_t>().swap(s.bytes);
  std::vector<char>().swap(s.block);
  if (s.owns_workspace) {
    s.credits.retire_workspace();
    s.credits.retire_descriptors();
  }
  s.credits = {};
  s.supplied_workspace = {};
  s.external_cpus = false;
}

bool BenchmarkArchive::reclamation_useful() const {
  const auto& s = *impl_;
  return s.reader && s.execution &&
         s.execution->reclamation_useful(s.owns_workspace ? s.credits : CompileAllowance{},
                                         s.decoder_allowance);
}

CompileResources BenchmarkArchive::resume_requirement(std::uint64_t workspace,
                                                      std::size_t consumer_descriptors) const {
  return {archive_workspace(impl_->compressed, 1, workspace),
          impl_->compressed ? 1U : 0U,
          consumer_descriptors == 0,
          0,
          false,
          consumer_descriptors};
}

BenchmarkArchiveObservation BenchmarkArchive::observation() const {
  return impl_->observation;
}

void BenchmarkArchive::resume(std::uint64_t workspace, const CompileAllowance& parent,
                              std::size_t consumer_descriptors) {
  if (impl_->reader)
    throw std::logic_error("archive continuation handoff requires a paused reader");
  impl_->parent_allowance = parent;
  impl_->consumer_descriptors = consumer_descriptors;
  impl_->resume(workspace);
}

bool BenchmarkArchive::try_resume(std::uint64_t workspace, const CompileAllowance& parent,
                                  std::size_t consumer_descriptors) {
  auto& s = *impl_;
  if (s.reader)
    throw std::logic_error("archive continuation handoff requires a paused reader");
  if (!s.execution) {
    resume(workspace, parent, consumer_descriptors);
    return true;
  }
  auto admitted =
      s.execution->try_reserve(resume_requirement(workspace, consumer_descriptors), parent);
  if (!admitted)
    return false;
  auto previous_parent = std::exchange(s.parent_allowance, parent);
  s.consumer_descriptors = consumer_descriptors;
  s.decoders = 1;
  s.credits = std::move(*admitted);
  s.owns_workspace = true;
  // This complete grant includes the descriptor duplicated by the serial gzip
  // decoder. Its alias suppresses any second, potentially blocking reservation.
  if (s.compressed)
    s.decoder_allowance = s.credits;
  try {
    s.resume(workspace);
  } catch (...) {
    pause();
    s.parent_allowance = std::move(previous_parent);
    throw;
  }
  return true;
}

bool BenchmarkArchive::try_resize_workspace(std::uint64_t workspace) {
  auto& s = *impl_;
  if (!s.reader) {
    s.resume(workspace);
    return true;
  }
  if (s.execution &&
      (!s.owns_workspace || !s.execution->try_resize_workspace(
                                s.credits, archive_workspace(s.compressed, s.decoders, workspace))))
    return false;
  s.workspace_bytes = workspace;
  return true;
}

void BenchmarkArchive::inspect_members(
    const std::function<void(std::string_view, bool)>& inspect) const {
  for (const auto& [name, position] : impl_->positions)
    inspect(name, position.conflict);
}

bool BenchmarkArchive::has_member(const std::string& member) const {
  return impl_->positions.contains(member);
}

bool BenchmarkArchive::direct_member(const std::string& member) const {
  const auto found = impl_->positions.find(member);
  return found != impl_->positions.end() && !impl_->compressed && found->second.raw;
}

BenchmarkArchive::GzipSeekState BenchmarkArchive::gzip_seek_state() const {
  return {impl_->gzip ? impl_->gzip->availableWindowCount() : 0,
          static_cast<bool>(impl_->gzip),
          impl_->streaming_mode,
          impl_->rolling_windows,
          impl_->control_capacity_reached,
          impl_->gzip ? impl_->gzip->indexEntryCount() : 0,
          impl_->gzip ? impl_->gzip->indexStorageBytes() : 0};
}

std::uint64_t BenchmarkArchive::retained_workspace_bytes() const {
  const auto& state = *impl_;
  return checked_add(
      state.reader ? archive_workspace(state.compressed, state.decoders, 0) : std::uint64_t{0},
      static_cast<std::uint64_t>(state.bytes.capacity()), "archive retained workspace overflow");
}

CompileAllowance BenchmarkArchive::allowance() const {
  return impl_->credits;
}

void BenchmarkArchive::cpu(const std::function<void()>& work) const {
  impl_->cpu(work);
}
}  // namespace mmltk::backend::data::benchmark_internal
