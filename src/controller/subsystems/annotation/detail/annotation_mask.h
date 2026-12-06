#pragma once
#include "src/controller/contracts/annotation.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <vector>
#include "src/backend/imaging/visual_geometry.h"
namespace mmltk::controller {
enum class AnnotationMaskApplication : std::uint8_t;
template <class Knot, class Point>
void visit_annotation_spline(std::size_t count, bool closed, Knot knot, Point point) {
 if (!count) return;
 point(knot(0).point);
 for (std::size_t i = 0; i < count - (closed ? 0U : 1U); ++i) {
  const auto a = knot(i), b = knot((i + 1) % count);
  const auto c1 = a.out.enabled ? a.out.point : a.point, c2 = b.in.enabled ? b.in.point : b.point;
  for (unsigned sample = 1; sample <= 16; ++sample) {
   const float t = static_cast<float>(sample) / 16, u = 1 - t;
   point(contracts::AnnotationPoint{
    u * u * u * a.point.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * b.point.x, u * u * u * a.point.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y + t * t * t * b.point.y
   });
  }
 }
}
}  // namespace mmltk::controller
namespace mmltk::controller::subsystems::annotation {
struct MaskScratch final {
 std::vector<contracts::AnnotationMaskRun> stroke;
 std::vector<contracts::AnnotationMaskRun> result;
};
// Two-level row index. Render snapshots retain immutable rows; editing copies
// only the index blocks and rows actually touched by a stroke.
class MaskRows final {
 using Runs = std::vector<contracts::AnnotationMaskRun>;
 static constexpr std::size_t kRowsPerBlock = 64U;
 struct Block final {
  std::array<std::shared_ptr<Runs>, kRowsPerBlock> rows;
 };
 struct Index final {
  std::vector<std::shared_ptr<Block>> blocks;
  std::size_t run_count = 0U;
  std::shared_ptr<Block>& EnsureBlock(std::size_t);
 };

public:
 void Assign(const contracts::AnnotationObject&);
 void Stroke(contracts::AnnotationPoint, contracts::AnnotationPoint, std::uint16_t radius, std::uint16_t width, std::uint16_t height, bool erase, MaskScratch&);
 void Materialize(contracts::AnnotationObject&) const;

private:
 std::shared_ptr<Index> index_;
};
// Run storage stays normalized: sorted rows, disjoint inclusive intervals.
// An authored closed contour supplies support until an explicit mask is set.
[[nodiscard]] std::optional<std::span<const contracts::AnnotationMaskRun>> effective_mask_rows(
 const contracts::AnnotationObject&, backend::imaging::VisualExtent, std::vector<contracts::AnnotationMaskRun>& contour);
void apply_selection_rows(contracts::AnnotationObject&, std::vector<contracts::AnnotationMaskRun>, AnnotationMaskApplication, backend::imaging::VisualExtent);
void normalize_mask(contracts::AnnotationObject&);
void cleanup_mask(contracts::AnnotationObject&, contracts::AnnotationMaskCleanup, std::uint16_t radius, std::uint16_t width, std::uint16_t height);
void transform_mask(contracts::AnnotationObject&, contracts::AnnotationBox, contracts::AnnotationBox, MaskScratch&);
void fill_mask(contracts::AnnotationObject&, contracts::AnnotationPoint, std::uint16_t width, std::uint16_t height);
}  // namespace mmltk::controller::subsystems::annotation
