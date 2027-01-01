module;
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <vector>
#include "backend/data/compiled/compiled_dataset.h"
#include "backend/imaging/resample/image_resize.h"
#include "common/io/file_memory.h"
#include "common/concurrency/worker_pool.h"
/// Summarize compiled samples and schedule filtered gallery work.
export module mmltk.backend.imaging.explore.compiled_explore_store;

export namespace mmltk::backend::imaging::explore {
/// Number of 64-bit words covering the compiled class limit.
inline constexpr std::size_t kExploreClassMaskWords = mmltk::backend::data::MAX_CLASSES / 64U;
/// Maximum indices selected for one viewport update.
inline constexpr std::size_t kExploreWorkCapacity = 256U;
/// Fixed bitset indexed by compiled class number.
using ExploreClassMask = std::array<std::uint64_t, kExploreClassMaskWords>;

/// Cached filter facts for one compiled image.
struct ExploreImageSummary {
  /// Bits for classes represented by at least one instance.
  ExploreClassMask classes{};
  /// Source width in pixels before compilation.
  std::uint32_t original_width = 0U;
  /// Source height in pixels before compilation.
  std::uint32_t original_height = 0U;
  /// Number of labels in the eligible image.
  std::uint16_t instance_count = 0U;
  /// True when at least one label carries mask runs.
  bool has_masks = false;
  /// Allow this compiled entry to participate in filtering.
  bool eligible = true;
  /// True when any instance lacks the crowd flag.
  bool has_non_crowd = false;
};

/// Inclusive image and label criteria applied before optional shuffling.
struct ExploreSampleFilter {
  /// Accepted class bits when class restrictions are active.
  ExploreClassMask classes{};
  /// Smallest permitted label count.
  std::uint32_t min_instances = 0U;
  /// Largest permitted label count.
  std::uint32_t max_instances = 10'000U;
  /// First compiled index allowed by the filter.
  std::uint64_t min_compiled_index = 0U;
  /// Last compiled index allowed by the filter.
  std::uint64_t max_compiled_index = std::numeric_limits<std::uint64_t>::max();
  /// Exclude images with no instances.
  bool require_boxes = false;
  /// Exclude images without any masked instance.
  bool require_masks = false;
  /// Require at least one class in common with the selected bitset.
  bool restrict_classes = false;
  /// Compare all thresholds, flags and class words.
  [[nodiscard]] bool operator==(const ExploreSampleFilter&) const noexcept = default;
};

/// Current visible row interval and gallery column count.
struct ExploreViewport final {
  /// Zero-based first visible row in the filtered order.
  std::uint32_t first_row = 0U;
  /// Number of requested rows, required to be positive.
  std::uint32_t row_count = 0U;
  /// Positive number of card positions per row.
  std::uint32_t columns = 0U;

  /// Require a nonempty row range and at least one column.
  [[nodiscard]] bool valid() const noexcept { return row_count != 0U && columns != 0U; }
};

/// Pixel dimensions and grid shape for the entire filtered order.
struct ExploreAtlasLayout final {
  /// Total atlas width in pixels including unused final-row slots.
  std::uint32_t width = 0U;
  /// Total atlas height in pixels including the last partial row.
  std::uint32_t height = 0U;
  /// Card slots allocated across each row.
  std::uint32_t columns = 0U;
  /// Rows needed to hold all items.
  std::uint32_t rows = 0U;
  /// Square card side in pixels.
  std::uint32_t card_extent = 0U;

  /// Require every grid dimension and pixel extent to be nonzero.
  [[nodiscard]] bool valid() const noexcept {
    return width != 0U && height != 0U && columns != 0U && rows != 0U && card_extent != 0U;
  }
};

/// Collect filter facts by compiled index, optionally in parallel. Cancellation throws.
[[nodiscard]] std::vector<ExploreImageSummary> build_explore_summaries(
    const mmltk::backend::data::CompiledDataset& store,
    const std::atomic<bool>* cancel_requested = nullptr,
    mmltk::common::concurrency::WorkerPool* workers = nullptr);
/// Pack enabled class positions into bits, ignoring positions beyond the compiled limit.
[[nodiscard]] ExploreClassMask explore_class_mask(std::span<const bool> enabled) noexcept;
/// Filter and optionally shuffle using separate scratch. Swap into the current order only on
/// success, returning false for cancelled or stale work.
[[nodiscard]] bool rebuild_explore_order(
    std::span<const ExploreImageSummary> summaries, const ExploreSampleFilter& filter,
    bool shuffled, std::uint64_t shuffle_seed, std::vector<std::uint32_t>& current,
    std::vector<std::uint32_t>& scratch, const std::atomic<bool>* cancel_requested = nullptr,
    std::uint64_t expected_generation = 0U,
    const std::atomic<std::uint64_t>* current_generation = nullptr,
    mmltk::common::concurrency::WorkerPool* workers = nullptr);
/// Find the previous or next compiled index with wraparound. Missing selection yields no result.
[[nodiscard]] std::optional<std::uint32_t> adjacent_explore_index(
    std::span<const std::uint32_t> order, std::uint32_t selected, bool next) noexcept;
/// Compute full grid dimensions or return no layout for empty, invalid or overflowing input.
[[nodiscard]] std::optional<ExploreAtlasLayout> make_explore_atlas_layout(
    std::size_t item_count, ExploreViewport viewport, std::uint32_t card_extent) noexcept;
/// Given a unique order and optional member focus, write up to 256 indices prioritizing focus,
/// visible rows then background from the cursor. Return the count. Selection depends solely on the
/// supplied order and residency.
[[nodiscard]] std::size_t prioritize_explore_work(std::span<const std::uint32_t> order,
                                                  ExploreViewport viewport,
                                                  std::optional<std::uint32_t> focused_index,
                                                  std::uint32_t background_cursor,
                                                  std::span<std::uint32_t> output) noexcept;
}  // namespace mmltk::backend::imaging::explore
