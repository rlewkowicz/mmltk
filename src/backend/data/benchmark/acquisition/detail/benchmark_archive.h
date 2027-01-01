#pragma once
#include "compile_execution.h"
#include "pipeline/detail/benchmark_trace.h"
#include "compile_resources.h"
#include "common/types/cancellation_observation.h"
#include <array>
#include <optional>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

/// Implements private dataset acquisition and compilation services.
namespace mmltk::backend::data::benchmark_internal {
/// Schedules archive reads within compilation capacity.
using detail::CompileExecution;
/// Shares admitted archive resources across reader handoffs.
using mmltk::backend::data::detail::CompileAllowance;

/// Identifies rejected archive content separately from allocation, storage and local I/O failures.
class BenchmarkArchiveError : public std::runtime_error {
public:
  /// Preserves the rejection diagnostic in the runtime exception.
  using std::runtime_error::runtime_error;
};

/// Measures traversal costs only when archive tracing is enabled.
struct BenchmarkArchiveObservation {
  /// Counts fresh and replacement gzip decoders.
  std::uint64_t decoder_opens = 0;
  /// Counts pauses that released an active reader.
  std::uint64_t suspensions = 0;
  /// Counts reader admissions after the initial open.
  std::uint64_t restores = 0;
  /// Counts new source cursor bytes, excluding speculative physical prefetch.
  std::uint64_t forward_source_bytes = 0;
  /// Counts source cursor bytes revisited below the previous high mark.
  std::uint64_t replay_source_bytes = 0;
  /// Counts decoded bytes beyond the previous logical frontier.
  std::uint64_t forward_decoded_bytes = 0;
  /// Counts decoded bytes revisited during replay.
  std::uint64_t replay_decoded_bytes = 0;
  /// Counts nonmatching entries skipped in header searches.
  std::uint64_t skipped_headers = 0;
  /// Totals bytes copied into member destinations.
  std::uint64_t copied_bytes = 0;
  /// Counts requested archive data blocks and direct destination reads.
  std::uint64_t read_blocks = 0;
  /// Counts scheduled turns copying member data into caller storage.
  std::uint64_t read_turns = 0;
  /// Largest block count in one destination-copy turn.
  std::uint64_t max_turn_blocks = 0;
  /// Largest destination byte count in one turn.
  std::uint64_t max_turn_bytes = 0;
  /// Aggregates measured archive task CPU time in nanoseconds.
  std::uint64_t body_cpu_ns = 0;
  /// Maximum observed CPU nanoseconds for one destination-copy turn.
  std::uint64_t max_turn_cpu_ns = 0;
  /// Flags missing clock evidence or unmeasured native decoder workers.
  bool cpu_incomplete = false;
};
MMLTK_REFLECT_FIELDS(BenchmarkArchiveObservation)

/// Keeps positions and decoder state local to one open inode without forcing traversal to EOF.
class BenchmarkArchive final {
public:
  /// Sizes source admission using a signature probe and the reader's backing requirements.
  struct InputRequirement {
    /// Bytes needed for reader and requested consumer storage combined.
    std::uint64_t workspace_bytes = 0;
    /// Requires one source descriptor plus a second for gzip.
    std::size_t descriptors = 1;
  };

  /// Probes two signature bytes without enumerating members and returns the combined resource
  /// bound.
  [[nodiscard]] static InputRequirement input_requirement(const std::filesystem::path&,
                                                          std::uint64_t consumer_workspace,
                                                          std::size_t gzip_workers = 1);
  /// Opens the archive under an optional borrowed scheduler, validating supplied workspace and
  /// enabling gzip CRC checks by default.
  explicit BenchmarkArchive(const std::filesystem::path&, CompileExecution* = nullptr,
                            std::uint64_t workspace = 0, const CompileAllowance& parent = {},
                            std::size_t gzip_workers = 1, bool verify_gzip_crc = true,
                            CompileAllowance workspace_allowance = {},
                            std::size_t retained_gzip_windows = 1024,
                            std::size_t consumer_descriptors = 0,
                            std::size_t gzip_index_entries = 32768,
                            const BenchmarkTraceSink& trace = {});
  /// Closes reader resources and reports enabled completion counters.
  ~BenchmarkArchive();
  /// Keeps decoder and continuation ownership unique.
  BenchmarkArchive(const BenchmarkArchive&) = delete;
  /// Prevents replacing the opened generation by copying.
  BenchmarkArchive& operator=(const BenchmarkArchive&) = delete;
  /// Advances one header with cancellation support and returns false at end of archive.
  bool next(mmltk::common::concurrency::CancellationObservation = {});
  /// Borrows the current name until cursor movement changes it.
  [[nodiscard]] const std::string& member() const;
  /// Reports regular entries excluding symbolic and hard links.
  [[nodiscard]] bool regular() const;
  /// Returns the current member's logical length in bytes.
  [[nodiscard]] std::uint64_t size() const;
  /// Returns the stable zero-based entry ordinal independent of read and skip offsets.
  [[nodiscard]] std::uint64_t position() const;

  /// Carries a reader-issued location for compile-local reuse across matching file generations.
  class MemberPosition {
    friend class BenchmarkArchive;
    /// Binds the location to inode, length and timestamp evidence.
    std::array<std::uint64_t, 7> generation_{};
    /// Owns the member spelling across parser advancement.
    std::string member_;
    /// Logical byte offset of this entry's header.
    std::uint64_t header_ = 0;
    /// Expected member length in bytes on replay.
    std::uint64_t bytes_ = 0;
    /// Expected entry number within the opened archive.
    std::uint64_t ordinal_ = 0;
    /// Optional direct byte offset for a contiguous payload.
    std::optional<std::uint64_t> extent_;
    /// Marks unfiltered nonsparse USTAR header positioning as available.
    bool raw_ = false;
  };

  /// Snapshots the active member and file generation for later validated seeking.
  [[nodiscard]] MemberPosition member_position() const;
  /// Rejects mismatched open-file generation fingerprints, out-of-bounds direct extents and
  /// conflicting positions before seeking.
  bool seek(const MemberPosition&, mmltk::common::concurrency::CancellationObservation = {});
  /// Rejects unsafe names, links, conflicts and payloads exceeding the byte limit or host size
  /// range.
  void require_regular(std::uint64_t limit) const;
  /// Visits borrowed data and zero-filled holes with logical byte offsets outside cooperative CPU
  /// turns.
  void consume(std::uint64_t limit,
               const std::function<void(std::span<const std::uint8_t>, std::uint64_t)>&,
               mmltk::common::concurrency::CancellationObservation = {});
  /// Requires an exact-size destination and copies in cancellable turns of at most eight blocks or
  /// 1 MiB.
  void read_into(std::span<std::uint8_t>, mmltk::common::concurrency::CancellationObservation = {});
  /// Materializes a bounded regular member and lends its bytes until another read, pause or
  /// destruction.
  [[nodiscard]] std::span<const std::uint8_t> read(
      std::uint64_t limit, mmltk::common::concurrency::CancellationObservation = {});
  /// Returns false for unknown names and otherwise seeks by known extent or header, replaying
  /// prefixes when required. Safe raw extents use positioned reads. Retained gzip indexes allow
  /// dictionary reuse.
  bool seek(std::string_view member, mmltk::common::concurrency::CancellationObservation = {});
  /// Visits known members synchronously in archive order with original request indices, rejecting
  /// missing, duplicate or conflicting entries. One format context serves the batch, including
  /// extended or sparse archives and paused gzip streams.
  void visit_known(std::span<const std::string> members, const std::function<void(std::size_t)>&,
                   mmltk::common::concurrency::CancellationObservation = {});
  /// Drops decoder and buffer capacity while preserving the file and encountered positions.
  void pause() noexcept;
  /// Checks whether releasing locally owned decoder resources would relieve scheduler pressure.
  [[nodiscard]] bool reclamation_useful() const;
  /// Sizes a serial restart with consumer storage and dependent descriptors, excluding the retained
  /// input descriptor.
  [[nodiscard]] detail::CompileResources resume_requirement(
      std::uint64_t workspace, std::size_t consumer_descriptors = 0) const;
  /// Copies enabled traversal counters, all zero when archive tracing is disabled.
  [[nodiscard]] BenchmarkArchiveObservation observation() const;
  /// Saves the forward cursor without allocation and pauses decoding while retaining the
  /// continuation across failed restoration attempts. The next read or advance restores the exact
  /// consumed position on the retained inode, including before the first header.
  void suspend() noexcept;
  /// Retires physical decoder storage before changing its parent grant, preserving file descriptor
  /// ancestry.
  void suspend(const CompileAllowance& parent) noexcept;
  /// Requires a paused reader and admits a new consumer continuation on the retained inode.
  void resume(std::uint64_t workspace, const CompileAllowance& parent = {},
              std::size_t consumer_descriptors = 0);
  /// Attempts complete serial admission without waiting for capacity, leaving the cursor paused on
  /// refusal.
  [[nodiscard]] bool try_resume(std::uint64_t workspace, const CompileAllowance& parent = {},
                                std::size_t consumer_descriptors = 0);
  /// Resizes the active workspace without losing seek state or resumes a paused reader, returning
  /// false when capacity is unavailable.
  bool try_resize_workspace(std::uint64_t workspace);
  /// Checks previously encountered names without reading more headers.
  [[nodiscard]] bool has_member(const std::string&) const;
  /// Identifies known uncompressed USTAR entries that can be revisited without prefix replay.
  [[nodiscard]] bool direct_member(const std::string&) const;
  /// Lends each encountered name and conflict flag to a synchronous visitor.
  void inspect_members(const std::function<void(std::string_view, bool conflict)>&) const;

  /// Describes current gzip seek resources and fallback history.
  struct GzipSeekState {
    /// Counts available parallel decoder dictionaries.
    std::size_t dictionaries;
    /// Indicates a live parallel decoder with seek state.
    bool retained;
    /// Indicates serial gzip decoding mode.
    bool streaming;
    /// Records whether dictionary eviction has been enabled.
    bool rolling;
    /// Indicates index exhaustion forced serial replay.
    bool control_capacity_reached;
    /// Counts entries in the active parallel index.
    std::size_t index_entries;
    /// Reports active parallel index storage in bytes.
    std::size_t index_bytes;
  };

  /// Samples decoder state without exporting an index, reading input or altering retention.
  [[nodiscard]] GzipSeekState gzip_seek_state() const;
  /// Includes active decoder and prefetch bounds plus retained member bytes even between reads.
  [[nodiscard]] std::uint64_t retained_workspace_bytes() const;
  /// Shares the active archive resource grant with dependent work.
  [[nodiscard]] CompileAllowance allowance() const;
  /// Runs a synchronous callback under the reader's execution policy.
  void cpu(const std::function<void()>&) const;

private:
  /// Restores the suspended header on demand and preserves the continuation on failure.
  void restore(mmltk::common::concurrency::CancellationObservation);
  struct Impl;
  /// Owns the open file, position map and decoder generations.
  std::unique_ptr<Impl> impl_;
};

/// Normalizes relative names and rejects empty, absolute, traversing, backslash or NUL-containing
/// paths.
[[nodiscard]] std::string canonical_benchmark_archive_member(std::string_view);
/// Parses decimal digits after the last underscore of the filename stem or the whole numeric stem,
/// leaving namespace and payload checks to the caller.
[[nodiscard]] std::optional<std::uint64_t> benchmark_archive_image_candidate(std::string_view);
}  // namespace mmltk::backend::data::benchmark_internal
