#pragma once
#include <array>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <iosfwd>
#include <span>

namespace mmltk::acceptance::wayland {
inline constexpr double kEditorWidth = 216.0;
inline constexpr double kFieldGap = 6.0;
inline constexpr double kFieldPairWidth = 2.0 * kEditorWidth + kFieldGap;
inline constexpr double kWorkerPairBreakpoint = 410.0;

struct Bounds final {
  double x = 0.0;
  double y = 0.0;
  double width = 0.0;
  double height = 0.0;

  [[nodiscard]] static constexpr Bounds from_rect(const std::array<double, 4>& rect) noexcept {
    return {rect[0], rect[1], rect[2], rect[3]};
  }

  [[nodiscard]] bool valid() const noexcept {
    return width > 0.0 && height > 0.0 && std::isfinite(x) && std::isfinite(y) &&
           std::isfinite(width) && std::isfinite(height);
  }

  [[nodiscard]] bool centers_horizontally(const Bounds& inner) const noexcept {
    return contains_horizontally(inner) &&
           std::abs(inner.x + inner.width / 2.0 - x - width / 2.0) < 1.0;
  }

  [[nodiscard]] bool aligned_with(const Bounds& peer) const noexcept {
    return std::abs(x - peer.x) < 1.0 && std::abs(width - peer.width) < 1.0;
  }

  [[nodiscard]] bool contains_separated(
      std::initializer_list<std::span<const Bounds>> groups) const;
  [[nodiscard]] bool contains_compact_inputs(std::span<const Bounds> fields,
                                             std::size_t group_size = 0) const;

  [[nodiscard]] bool contains_horizontally(const Bounds& inner,
                                           const double tolerance = 1.0) const noexcept {
    return inner.x >= x - tolerance && inner.x + inner.width <= x + width + tolerance;
  }

  [[nodiscard]] bool contains(const Bounds& inner, const double tolerance = 1.0) const noexcept {
    return contains_horizontally(inner, tolerance) && inner.y >= y - tolerance &&
           inner.y + inner.height <= y + height + tolerance;
  }
};

std::ostream& operator<<(std::ostream& out, const Bounds& bounds);
[[nodiscard]] bool contains_worker_controls(const Bounds& area,
                                            const std::array<Bounds, 3>& workers, double row_width);
}  // namespace mmltk::acceptance::wayland
