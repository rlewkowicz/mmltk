#pragma once
#include "backend/data/mask_run.h"
#include "controller/contracts/workspace/annotation.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include "backend/imaging/visual_geometry.h"

namespace mmltk::controller {
enum class AnnotationMaskApplication : std::uint8_t;

/// Visits the initial knot and 16 cubic samples per segment, optionally closing the path.
template <class Knot, class Point>
void visit_annotation_spline(std::size_t count, bool closed, Knot knot, Point point) {
  if (!count)
    return;
  point(knot(0).point);
  for (std::size_t i = 0; i < count - (closed ? 0U : 1U); ++i) {
    const auto a = knot(i), b = knot((i + 1) % count);
    const auto c1 = a.out.enabled ? a.out.point : a.point, c2 = b.in.enabled ? b.in.point : b.point;
    for (unsigned sample = 1; sample <= 16; ++sample) {
      const float t = static_cast<float>(sample) / 16, u = 1 - t;
      point(contracts::AnnotationPoint{
        u * u * u * a.point.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * b.point.x,
        u * u * u * a.point.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y +
            t * t * t * b.point.y});
    }
  }
}
}  // namespace mmltk::controller

namespace mmltk::controller::subsystems::annotation {
/// Provides reusable interval buffers for mask painting and geometry edits.
struct MaskScratch final {
  /// Accumulates support contributed by the current brush segment.
  std::vector<contracts::AnnotationMaskRun> stroke;
  /// Holds intermediate transformed or combined intervals before replacement.
  std::vector<contracts::AnnotationMaskRun> result;
};

/// Shares immutable row snapshots while copying only blocks and rows affected by edits.
class MaskRows final {
  /// Stores the ordered pixel spans belonging to one row.
  using Runs = std::vector<contracts::AnnotationMaskRun>;
  /// Groups 64 image rows into each copy-on-write block.
  static constexpr std::size_t kRowsPerBlock = 64U;

  /// Shares individual rows across brush revisions.
  struct Block final {
    /// Indexes optional run lists by the row offset within this block.
    std::array<std::shared_ptr<Runs>, kRowsPerBlock> rows;
  };

  /// Tracks sparse blocks and aggregate run capacity for a mask.
  struct Index final {
    /// Stores independently shared groups of consecutive image rows.
    std::vector<std::shared_ptr<Block>> blocks;
    /// Counts stored intervals across all allocated rows for capacity checks.
    std::size_t run_count = 0U;
    /// Expands the block index and allocates the requested block on demand.
    std::shared_ptr<Block>& EnsureBlock(std::size_t);
  };

public:
  /// Imports an object mask while preserving existing render snapshots.
  void Assign(const contracts::AnnotationObject&);
  /// Paints or erases a clipped segment with pixel radius and bounded run count.
  void Stroke(contracts::AnnotationPoint, contracts::AnnotationPoint, std::uint16_t radius,
              std::uint16_t width, std::uint16_t height, bool erase, MaskScratch&);
  /// Flattens indexed rows into object geometry and updates its mask bounds.
  void Materialize(contracts::AnnotationObject&) const;

private:
  /// Shares row storage until a brush operation requires independent mutation.
  std::shared_ptr<Index> index_;
};

/// Converts inclusive row endpoints to a row-major pixel offset and length.
[[nodiscard]] constexpr backend::data::RLEPair linear_mask_run(contracts::AnnotationMaskRun run,
                                                               std::uint32_t width) noexcept {
  return {std::uint32_t{run.row} * width + run.first, std::uint32_t{run.last} - run.first + 1U};
}

/// Returns outer pixel edges enclosing all runs or empty bounds without support.
[[nodiscard]] contracts::AnnotationBox mask_bounds(
    std::span<const contracts::AnnotationMaskRun>) noexcept;

/// Computes per-axis box scale, defaulting degenerate source dimensions to unity.
[[nodiscard]] constexpr contracts::AnnotationPoint mask_scale(
    const contracts::AnnotationBox& source, const contracts::AnnotationBox& target) noexcept {
  const auto scale = [](float first, float second, float target_first, float target_second) {
    return second > first ? (target_second - target_first) / (second - first) : 1.0F;
  };
  return {scale(source.first.x, source.second.x, target.first.x, target.second.x),
          scale(source.first.y, source.second.y, target.first.y, target.second.y)};
}

/// Borrows explicit mask runs or rasterizes a closed spline into caller scratch, throwing if its
/// run count exceeds 65,535. Rows are ordered and their inclusive intervals disjoint.
[[nodiscard]] std::optional<std::span<const contracts::AnnotationMaskRun>> effective_mask_rows(
    const contracts::AnnotationObject&, backend::imaging::VisualExtent,
    std::vector<contracts::AnnotationMaskRun>& contour);
/// Combines normalized selection rows and preserves the original box for empty support.
void apply_selection_rows(contracts::AnnotationObject&, std::vector<contracts::AnnotationMaskRun>,
                          AnnotationMaskApplication, backend::imaging::VisualExtent);
/// Consolidates inclusive intervals and recomputes object bounds and mask presence.
void normalize_mask(contracts::AnnotationObject&);
/// Applies component filtering, hole filling or disk morphology within the supplied pixel
/// dimensions.
void cleanup_mask(contracts::AnnotationObject&, contracts::AnnotationMaskCleanup,
                  std::uint16_t radius, std::uint16_t width, std::uint16_t height);
/// Maps mask edges to the destination box and clears support for collapsed targets.
void transform_mask(contracts::AnnotationObject&, contracts::AnnotationBox,
                    contracts::AnnotationBox, MaskScratch&);
/// Adds the connected background region containing the selected pixel.
void fill_mask(contracts::AnnotationObject&, contracts::AnnotationPoint, std::uint16_t width,
               std::uint16_t height);
}  // namespace mmltk::controller::subsystems::annotation
