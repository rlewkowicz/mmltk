#pragma once
#include "compile_resources.h"
#include "coconut_parquet.h"
#include <arrow/memory_pool.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
/// Limits live Arrow payload to 256 MiB while retaining fixed physical windows for immutable
/// outstanding buffers.
class CoconutParquetPool final : public arrow::MemoryPool {
  struct Window;
  /// Serializes allocation admission, concurrent releases and statistics.
  mutable std::mutex mutex_;
  /// Retains active and quiesced regions until their final borrowers release storage.
  std::vector<std::shared_ptr<Window>> windows_;
  /// Selects the only window accepting new allocations.
  std::shared_ptr<Window> active_;
  /// Tracks live logical payload bytes across all retained windows.
  std::int64_t live_ = 0;
  /// Records peak logical payload bytes after replacement accounting.
  std::int64_t peak_ = 0;
  /// Accumulates allocated bytes including growth of allocations resized in place.
  std::int64_t total_ = 0;
  /// Counts successful fresh allocations including moved replacements.
  std::int64_t allocations_ = 0;
  /// Records a larger byte extent for replay when logical capacity remains but no contiguous span
  /// fits.
  std::size_t fragmented_extent_ = 0;
  /// Claims aligned storage in the active window while crediting any replaced logical payload.
  arrow::Status allocate(std::int64_t, std::int64_t, std::uint8_t**, std::int64_t replaced = 0);
  /// Returns a known allocation to its window, merging adjacent spans and terminating on foreign
  /// storage.
  void free(std::uint8_t*, std::int64_t);

public:
  /// Opens a supplied or standalone locked window of at least 256 MiB.
  explicit CoconutParquetPool(detail::CompileAllowance,
                              std::size_t standalone_bytes = kParquetPoolBytes);
  /// Acquires a new complete physical window when inactive, preserving outstanding immutable
  /// borrowers.
  void resume(detail::CompileAllowance, std::size_t standalone_bytes = kParquetPoolBytes);
  /// Stops new allocation while retaining live addresses and their physical lease until final
  /// release.
  void quiesce();

  /// Quiesces allocation without invalidating outstanding Arrow buffers.
  void close() { quiesce(); }

  /// Clears the previous fit failure before a serialized library entry while concurrent borrowers
  /// may release buffers.
  void begin_call();
  /// Returns the measured replay extent in bytes or zero without a recorded contiguous-fit failure.
  [[nodiscard]] std::size_t fragmented_extent() const;
  /// Totals the physical byte extents of all retained windows, including inactive ones.
  [[nodiscard]] std::uint64_t retained_capacity() const;
  /// Requires active storage, nonnegative size and power-of-two alignment and distinguishes logical
  /// exhaustion from physical fragmentation.
  arrow::Status Allocate(std::int64_t, std::int64_t, std::uint8_t**) override;
  /// Resizes in place when possible or copies the common prefix into admitted storage, preserving
  /// the prior buffer on allocation failure.
  arrow::Status Reallocate(std::int64_t, std::int64_t, std::int64_t, std::uint8_t**) override;
  /// Releases a pool buffer with its original logical size and accepts null, including after
  /// quiescence.
  void Free(std::uint8_t*, std::int64_t, std::int64_t) override;
  /// Reports currently allocated logical Arrow bytes.
  std::int64_t bytes_allocated() const override;
  /// Reports the highest simultaneous logical payload in bytes.
  std::int64_t max_memory() const override;
  /// Reports cumulative allocated bytes without subtracting releases.
  std::int64_t total_bytes_allocated() const override;
  /// Reports the count of fresh buffer allocations, excluding in-place growth.
  std::int64_t num_allocations() const override;
  /// Identifies the allocator as the pinned source backend in Arrow diagnostics.
  std::string backend_name() const override;
};
}  // namespace mmltk::backend::data::benchmark_internal
