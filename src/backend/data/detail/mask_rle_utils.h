#pragma once  // backend.data private implementation boundary
#include "common/types/workspace_buffer.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <limits>
#include <stdexcept>
#include <vector>
#include <utility>
#include "compiled/compiled_format.h"
#include "backend/imaging/resample/image_resize.h"

/// Encode, validate and resize row-major masks for compiled datasets.
namespace mmltk::backend::data::dataset {
/// Define the pixel grid addressed by flattened mask runs.
struct MaskDimensions {
  /// Give the number of pixel positions in each row.
  std::uint32_t width = 0U;
  /// Give the number of rows in the mask.
  std::uint32_t height = 0U;
};

/// Describe the half-open pixel rectangle enclosing all foreground runs.
struct RowMajorMaskBounds {
  /// Identify the leftmost occupied column.
  std::uint32_t min_x = 0U;
  /// Identify the first row containing foreground.
  std::uint32_t min_y = 0U;
  /// Give the exclusive right edge of the foreground rectangle.
  std::uint32_t max_x = 0U;
  /// Give the exclusive bottom edge of the foreground rectangle.
  std::uint32_t max_y = 0U;
  /// Distinguish an empty mask from a rectangle touching the origin.
  bool has_foreground = false;
};

/// Pair a compact run representation with the corresponding occupied rectangle.
struct EncodedRowMajorMask {
  /// Store contiguous nonzero pixels as ordered linear spans.
  std::vector<RLEPair> pairs;
  /// Retain the foreground rectangle measured during encoding.
  RowMajorMaskBounds bounds;
};

/// Provide reusable row storage for nearest-center mask projection.
struct MaskResizeScratch {
  /// Collect half-open horizontal ranges for the pending source row.
  mmltk::common::types::WorkspaceBuffer<std::pair<std::uint32_t, std::uint32_t>> intervals;
};

/// Signal that the exact output run count exceeds the configured bound.
class MaskRunCapacityError final : public std::length_error {
public:
  /// Carry the measured number of runs beyond the bounded attempt.
  explicit MaskRunCapacityError(std::size_t required)
      : std::length_error("row-major mask exceeds bounded output"), required_(required) {}

  /// Return the full run count needed to hold the result.
  [[nodiscard]] std::size_t required_runs() const noexcept { return required_; }

private:
  /// Preserve the count even when the current mask is rolled back.
  std::size_t required_;
};

/// Coalesce ordered nonoverlapping runs within one mask, leaving input validation and rollback to
/// the caller. A new mask starts a separate run even when adjacent to the previous mask.
class MaskRunEmitter final {
public:
  /// Bind output, mask boundary, row width and optional bounds and capacity for ordered emission.
  MaskRunEmitter(mmltk::common::types::WorkspaceOutput<RLEPair> output, std::size_t first_run,
                 std::uint32_t width, RowMajorMaskBounds* bounds = nullptr,
                 const char* start_error = "mask run start overflow",
                 const char* length_error = "mask run length overflow",
                 std::size_t maximum_runs = std::numeric_limits<std::size_t>::max())
      : output_(output),
        first_(first_run),
        width_(width),
        bounds_(bounds),
        start_error_(start_error),
        length_error_(length_error),
        maximum_(maximum_runs),
        required_(output.size()) {
    if (required_ > first_)
      last_ = output.back();
  }

  /// Append a half-open flattened range, coalescing directly adjacent pixels within this mask.
  void run(std::uint64_t begin, std::uint64_t end);

  /// Resume emission of a repeating set of horizontal intervals over a row range.
  struct Slab {
    /// Identify the next output row to process.
    std::uint32_t row = 0;
    /// Stop before this row when repeating the intervals.
    std::uint32_t end = 0;
    /// Borrow ordered column spans until the slab is exhausted.
    std::span<const std::pair<std::uint32_t, std::uint32_t>> intervals;
    /// Remember the next interval within the current row.
    std::size_t interval = 0;
  };

  /// Emit at most one interval or an entire contiguous full-width slab and report completion.
  [[nodiscard]] bool step_slab(Slab&);
  /// Write all supplied intervals across the half-open row range.
  void slab(std::uint32_t first_row, std::uint32_t end_row,
            std::span<const std::pair<std::uint32_t, std::uint32_t>>);
  /// Throw a capacity error carrying the required total run count if the configured limit was
  /// exceeded.
  void finish() const;

private:
  /// Borrow the caller's appendable run storage.
  mmltk::common::types::WorkspaceOutput<RLEPair> output_;
  /// Keep adjacency merging within the current mask's start position.
  std::size_t first_;
  /// Convert row positions to pixel offsets using this target width.
  std::uint32_t width_;
  /// Optionally extend the foreground rectangle as each run is emitted.
  RowMajorMaskBounds* bounds_;
  /// Supply the failure message for an unrepresentable start position.
  const char* start_error_;
  /// Supply the failure message for a run length that cannot be represented.
  const char* length_error_;
  /// Bound the total number of stored runs including the existing prefix.
  std::size_t maximum_;
  /// Measure the logical total even after reaching the storage limit.
  std::size_t required_;
  /// Remember the last logical run so adjacent ranges can still coalesce.
  RLEPair last_{};
};

/// Expand nonnull bounds to include a caller-validated half-open run. Require a nonzero width
/// and a begin position strictly before the end.
void include_row_major_mask_run(RowMajorMaskBounds* bounds, std::size_t begin, std::size_t end,
                                std::uint32_t width);
/// Validate ordered runs against the grid and optionally count all foreground pixels.
[[nodiscard]] RowMajorMaskBounds row_major_mask_bounds(std::span<const RLEPair> pairs,
                                                       MaskDimensions dimensions,
                                                       std::uint64_t* foreground = nullptr);
/// Encode nonzero dense bytes into contiguous row-major runs and their bounds.
[[nodiscard]] EncodedRowMajorMask encode_dense_row_major_mask(std::span<const std::uint8_t> dense,
                                                              MaskDimensions dimensions);
/// Validate and expand runs into a required zero-or-one byte vector, optionally returning bounds.
void materialize_row_major_mask(std::span<const RLEPair> pairs, MaskDimensions dimensions,
                                std::vector<std::uint8_t>* dense,
                                RowMajorMaskBounds* bounds = nullptr);

/// Resize a single mask by nearest-center sampling in bounded steps. Retain input, scratch and
/// output until completion or rollback. Early destruction rolls back only the current mask.
class RowMajorMaskProjection final {
public:
  /// Start an append transaction with required scratch, a positive resized rectangle inside the
  /// target canvas and an optional total run limit.
  RowMajorMaskProjection(std::span<const RLEPair>, MaskDimensions source, MaskDimensions target,
                         const mmltk::backend::imaging::resample::ImageResizeGeometry&,
                         MaskResizeScratch*, mmltk::common::types::WorkspaceOutput<RLEPair>,
                         std::size_t maximum_runs = std::numeric_limits<std::size_t>::max());
  /// Roll back this mask's appended runs if destruction precedes successful completion.
  ~RowMajorMaskProjection();
  /// Keep rollback ownership with one projection.
  RowMajorMaskProjection(const RowMajorMaskProjection&) = delete;
  /// Prevent reassignment from losing the original output boundary.
  RowMajorMaskProjection& operator=(const RowMajorMaskProjection&) = delete;
  /// Advance by a positive transition budget and report completion, rolling back if a transition
  /// throws and rejecting resumption after rollback.
  [[nodiscard]] bool step(std::size_t maximum_steps = 1024);

  /// Borrow the source foreground bounds accumulated during validation.
  [[nodiscard]] const RowMajorMaskBounds& source_bounds() const noexcept { return source_; }

  /// Borrow the output foreground bounds accumulated during emission.
  [[nodiscard]] const RowMajorMaskBounds& target_bounds() const noexcept { return target_; }

private:
  /// Track which part of a source run or final flush remains to be processed.
  enum class Stage {
    /// Validate the next ordered run and derive its starting row.
    Source,
    /// Process the partial leading row of the current source range.
    Head,
    /// Determine the number of completely covered source rows.
    Full,
    /// Project consecutive full rows as a single repeated slab.
    FullSlab,
    /// Handle the remaining partial row at the end of the run.
    Tail,
    /// Drain the last buffered intervals before completing the mask.
    FinalFlush,
    /// Check final output capacity and mark the append successful.
    Finish
  };
  /// Borrow the original flattened run sequence across all steps.
  std::span<const RLEPair> pairs_;
  /// Keep the source pixel grid for index and bounds validation.
  MaskDimensions source_dimensions_;
  /// Retain the image transform including the target content offsets.
  mmltk::backend::imaging::resample::ImageResizeGeometry geometry_;
  /// Borrow reusable row intervals for the duration of the projection.
  MaskResizeScratch* scratch_;
  /// Append to storage owned by the caller.
  mmltk::common::types::WorkspaceOutput<RLEPair> output_;
  /// Remember the original output size for transactional rollback.
  std::size_t first_;
  /// Index the next source run to validate.
  std::size_t cursor_ = 0;
  /// Bound all source run ends by the full pixel count.
  std::size_t pixels_ = 0;
  /// Accumulate a half-open rectangle in original image coordinates.
  RowMajorMaskBounds source_;
  /// Accumulate a half-open rectangle in target canvas coordinates.
  RowMajorMaskBounds target_;
  /// Coalesce projected output and measure the required storage.
  MaskRunEmitter emitter_;
  /// Retain progress within the currently emitting target rows.
  MaskRunEmitter::Slab slab_;
  /// Store the target horizontal interval for a fully covered source row.
  std::pair<std::uint32_t, std::uint32_t> full_;
  /// Reject input that overlaps the preceding exclusive end.
  std::uint64_t previous_end_ = 0;
  /// Count source pixels still to project from the active run.
  std::uint64_t remaining_ = 0;
  /// Identify the row whose partial intervals await a flush.
  std::uint32_t pending_row_ = 0;
  /// Track the source row being decomposed.
  std::uint32_t row_ = 0;
  /// Locate the current start within its source row.
  std::uint32_t x_ = 0;
  /// Count full source rows ready for slab projection.
  std::uint32_t rows_ = 0;
  /// Select the continuation to run after any pending slab settles.
  Stage stage_ = Stage::Source;
  /// Skip resampling when the source and destination coordinates coincide.
  bool identity_ = false;
  /// Resume a partially emitted slab before consuming more source data.
  bool slab_active_ = false;
  /// Clear row scratch only after its borrowed intervals are consumed.
  bool clear_intervals_ = false;
  /// Protect completed output from destructor rollback.
  bool finished_ = false;
  /// Disallow further steps after an exception restores the initial length.
  bool failed_ = false;
  /// Begin repeating intervals over a vertically offset target range with optional scratch release.
  void start_slab(std::uint32_t first, std::uint32_t end,
                  std::span<const std::pair<std::uint32_t, std::uint32_t>>, bool clear);
  /// Schedule the buffered partial row across its corresponding target rows.
  void flush();
  /// Project one partial span, flushing the previous row first when necessary.
  [[nodiscard]] bool partial(std::uint32_t row, std::uint32_t begin, std::uint32_t end);
  /// Perform a single bounded source transition or pending output step.
  void advance();
  /// Restore the original run vector length and prevent resumption.
  void rollback() noexcept;
};

/// Append the complete resized mask and return its target bounds, optionally reporting source
/// bounds for nonempty input. Empty input leaves source bounds untouched. On failure the prior
/// output and source bounds remain unchanged.
[[nodiscard]] RowMajorMaskBounds append_resized_row_major_mask(
    std::span<const RLEPair>, MaskDimensions source, MaskDimensions target,
    const mmltk::backend::imaging::resample::ImageResizeGeometry&, MaskResizeScratch*,
    mmltk::common::types::WorkspaceOutput<RLEPair> output,
    RowMajorMaskBounds* source_bounds = nullptr,
    std::size_t maximum_runs = std::numeric_limits<std::size_t>::max());
}  // namespace mmltk::backend::data::dataset
