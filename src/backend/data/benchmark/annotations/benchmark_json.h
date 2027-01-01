#pragma once
#include "compile_execution.h"
#include "common/io/file_memory.h"
#include "common/types/cancellation_observation.h"
#include <simdjson.h>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <span>
#include <string_view>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Allows callers to schedule structural discovery alongside other metadata work.
using detail::CompileExecution;

/// Addresses a half-open sequence of bytes in a mapped annotation document.
struct ByteRange {
  /// Locates the first included byte from the start of the mapping.
  std::size_t begin = 0;
  /// Locates the byte immediately following the range.
  std::size_t end = 0;
};

/// Returns an exclusive chunk end covering at least the starting row and fitting further rows
/// within 256 KiB.
[[nodiscard]] inline std::size_t annotation_json_chunk_end(std::span<const ByteRange> rows,
                                                           std::size_t begin) {
  auto end = begin + 1;
  while (end < rows.size() && rows[end].end - rows[begin].begin <= (256U << 10))
    ++end;
  return end;
}

/// Owns a read-only file mapping with extra readable bytes for padded JSON parsing.
class PaddedMappedFile final {
public:
  /// Maps a nonempty input with parser padding and propagates size or operating system failures.
  explicit PaddedMappedFile(const std::filesystem::path&);
  /// Unmaps the padded region and invalidates every borrowed byte range.
  ~PaddedMappedFile();
  /// Keeps mapping ownership unique by disabling copies.
  PaddedMappedFile(const PaddedMappedFile&) = delete;
  /// Prevents replacing an owned mapping by copy assignment.
  PaddedMappedFile& operator=(const PaddedMappedFile&) = delete;

  /// Borrows the first mapped byte until destruction.
  const char* data() const noexcept { return data_; }

  /// Reports the input length in bytes excluding parser padding.
  std::size_t size() const noexcept { return size_; }

  /// Returns remaining readable bytes including padding and rejects offsets beyond capacity.
  std::size_t capacity_from(std::size_t) const;

private:
  /// Keeps the annotation input descriptor open for the mapping lifetime.
  mmltk::common::io::FileHandle file_;
  /// Points into the reserved read-only region while mapped.
  const char* data_ = nullptr;
  /// Counts actual document bytes used for structural bounds.
  std::size_t size_ = 0;
  /// Includes the extra readable tail required by the parser.
  std::size_t capacity_ = 0;
};

/// Updates quote and escape state and reports whether this byte belongs to a string token.
[[nodiscard]] bool consume_json_string_token(char, bool&, bool&) noexcept;
/// Requires all named arrays, honors the selected duplicate policy and lends each field index and
/// batch of row offsets outside scan work, including possibly empty final batches. Offsets refer to
/// the original input. Retain them only for outstanding semantic dependencies.
void discover_json_arrays(
    const PaddedMappedFile&, std::span<const std::string_view>, bool reject_duplicates,
    const std::function<void(std::size_t, std::span<const ByteRange>, bool complete)>&,
    mmltk::common::concurrency::CancellationObservation = {}, CompileExecution* = nullptr,
    const std::function<void(const std::function<void()>&)>& metadata_work = {});
/// Translates source syntax and value errors into document rejection while preserving allocation,
/// capacity and parser misuse errors.
[[noreturn]] void reject_json_document(const simdjson::simdjson_error&);
}  // namespace mmltk::backend::data::benchmark_internal
