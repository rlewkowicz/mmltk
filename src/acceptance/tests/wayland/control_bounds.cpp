#include "control_bounds.h"
#include "pch_std.h"

namespace mmltk::acceptance::wayland {
std::ostream& operator<<(std::ostream& out, const Bounds& bounds) {
  return out << '(' << bounds.x << ", " << bounds.y << ", " << bounds.width << ", " << bounds.height
             << ')';
}

bool Bounds::contains_separated(const std::initializer_list<std::span<const Bounds>> groups) const {
  if (!valid())
    return false;
  const auto cells = groups | std::views::join;
  for (auto it = cells.begin(); it != cells.end(); ++it) {
    const auto& cell = *it;
    if (!cell.valid() || !contains(cell))
      return false;
    for (auto earlier = cells.begin(); earlier != it; ++earlier) {
      const auto& peer = *earlier;
      const bool separate_rows = cell.y > peer.y + peer.height || peer.y > cell.y + cell.height;
      const bool separate_columns = cell.x > peer.x + peer.width || peer.x > cell.x + cell.width;
      if (!separate_rows && !separate_columns)
        return false;
    }
  }
  return cells.begin() != cells.end();
}

bool Bounds::contains_compact_inputs(const std::span<const Bounds> fields,
                                     const std::size_t group_size) const {
  if (!contains_separated({fields}))
    return false;
  for (std::size_t index = 0; index < fields.size(); ++index) {
    const auto& field = fields[index];
    // Leave room for two full-height glyphs. The same cap and dimensions
    // apply to a lone item, including Copy-paste alongside the six triplets.
    if (field.width < 2.0 * field.height || field.width > kEditorWidth + 1.0 ||
        std::abs(field.width - fields.front().width) > 1.0 ||
        std::abs(field.height - fields.front().height) > 1.0)
      return false;
    // Controls are measured in declaration order. A return to the first
    // column starts a row; augmentation sections each have an independent grid.
    const auto first = group_size ? index - index % group_size : 0U;
    if (index != first) {
      const auto& previous = fields[index - 1];
      if (field.x > previous.x + 1.0) {
        if (std::abs((field.y + field.height) - (previous.y + previous.height)) > 1.0)
          return false;
      } else if (field.y <= previous.y + previous.height ||
                 std::abs(field.x - fields[first].x) > 1.0)
        return false;
    }
  }
  return true;
}

bool contains_worker_controls(const Bounds& area, const std::array<Bounds, 3>& workers,
                              const double row_width) {
  const auto& [counts, caps, apply] = workers;
  if (!area.contains_compact_inputs(std::span{workers}.first<2>()) || !apply.valid() ||
      !area.contains(apply))
    return false;
  const bool paired = row_width >= kWorkerPairBreakpoint;
  if (paired != (caps.x > counts.x + counts.width))
    return false;
  const double expected =
      paired ? (row_width - kFieldGap) / 2.0 : std::min(row_width, kEditorWidth);
  if (std::abs(counts.width - expected) > 1.0 ||
      (paired && std::abs(caps.x - counts.x - counts.width - kFieldGap) > 1.0))
    return false;
  const auto gap = apply.y - caps.y - caps.height;
  return std::abs(apply.x - counts.x) < 1.0 && apply.width <= kEditorWidth + 1.0 && gap > 0.0 &&
         gap <= 10.0;
}
}  // namespace mmltk::acceptance::wayland
