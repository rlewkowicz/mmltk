#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cmath>
#include <cstdint>
#include <optional>
#include "controller/contracts/visual_source.h"
#include "annotation_limits.h"

namespace mmltk::controller {
/// Pointer event delivered to the active workspace owner.
enum class WorkspaceMouseKind : std::uint8_t {
  /// The cursor moved within a workspace interaction.
  Motion,
  /// A mouse button went down.
  Press,
  /// A previously pressed button went up.
  Release,
  /// A scroll gesture supplied horizontal or vertical deltas.
  Wheel,
  /// The cursor crossed into the workspace.
  Enter,
  /// The cursor left the workspace bounds.
  Leave,
  /// Abandon the current pointer interaction.
  Cancel
};
/// Unit used to interpret scroll deltas.
enum class WorkspaceWheelUnit : std::uint8_t {
  /// Wheel displacement expressed in logical lines.
  Lines,
  /// Scroll displacement expressed in pixels.
  Pixels
};
/// Button associated with a workspace pointer event.
enum class WorkspaceMouseButton : std::uint8_t {
  /// Primary left mouse button.
  Left,
  /// Secondary right mouse button.
  Right,
  /// Middle button, often activated by pressing the wheel.
  Middle,
  /// Auxiliary button associated with backward navigation.
  Back,
  /// Auxiliary button associated with forward navigation.
  Forward,
  /// Additional device button identified by the accompanying numeric code.
  Other
};

/// Finite two-axis position or displacement in the event's coordinate system.
struct WorkspacePoint final {
  /// Horizontal coordinate or wheel delta.
  float x = 0.0F;
  /// Vertical coordinate or wheel delta.
  float y = 0.0F;

  /// Require finite values on both axes.
  [[nodiscard]] bool valid() const noexcept { return std::isfinite(x) && std::isfinite(y); }

  /// Compare the horizontal component first, followed by the vertical component.
  auto operator<=>(const WorkspacePoint&) const = default;
};

/// Mouse input bound to logical source and document ownership independently of rendered frames.
/// Empty workspaces can omit coordinates.
struct WorkspaceMouse final {
  /// Workspace producer for which this event was captured.
  PresentationSourceKind source = PresentationSourceKind::None;
  /// Nonzero connection lifetime used to reject input from a previous peer.
  std::uint64_t peer_epoch = 0U;
  /// Logical document lifetime associated with the captured input.
  std::uint64_t document_epoch = 0U;
  /// Pointer transition or scroll action being reported.
  WorkspaceMouseKind kind = WorkspaceMouseKind::Motion;
  /// Optional workspace coordinates, absent when no point is available.
  std::optional<WorkspacePoint> point{};
  /// Button involved in a press or release.
  WorkspaceMouseButton button = WorkspaceMouseButton::Left;
  /// Device-specific button number for additional mouse buttons.
  std::uint16_t other_button = 0U;
  /// Number of consecutive clicks reported for the gesture.
  std::uint8_t click_count = 0U;
  /// Keyboard modifier flags confined to the low four bits.
  std::uint8_t modifiers = 0U;
  /// Unit shared by both components of the scroll displacement.
  WorkspaceWheelUnit wheel_unit = WorkspaceWheelUnit::Lines;
  /// Finite horizontal and vertical scroll deltas.
  WorkspacePoint wheel{};
  /// Annotation brush size in pixels captured with the event, from 1 through 128.
  MMLTK_MINIMUM(std::uint16_t, contracts::kMinAnnotationBrushRadius)
  MMLTK_MAXIMUM(std::uint16_t, contracts::kMaxAnnotationBrushRadius)
  std::uint16_t brush_radius = contracts::kDefaultAnnotationBrushRadius;

  /// Check source session, peer, event codes, finite coordinates, modifier bits and brush range.
  [[nodiscard]] bool valid() const noexcept {
    /// Validate pointer event codes against their declared enumerations.
    namespace reflection = mmltk::frameworks::reflection;
    return presentation_source_session(source) != 0U && peer_epoch != 0U &&
           reflection::enum_contains(kind) && reflection::enum_contains(button) &&
           reflection::enum_contains(wheel_unit) && (!point || point->valid()) && wheel.valid() &&
           modifiers <= 15U && brush_radius >= contracts::kMinAnnotationBrushRadius &&
           brush_radius <= contracts::kMaxAnnotationBrushRadius;
  }

  /// Check validity and match the source kind and peer epoch. Document ownership is checked
  /// separately.
  [[nodiscard]] bool belongs_to(PresentationSourceKind expected,
                                std::uint64_t peer) const noexcept {
    return valid() && source == expected && peer_epoch == peer;
  }
};
MMLTK_REFLECT_ENUM(WorkspaceMouseKind)
MMLTK_REFLECT_ENUM(WorkspaceWheelUnit)
MMLTK_REFLECT_ENUM(WorkspaceMouseButton)
MMLTK_REFLECT_FIELDS(WorkspacePoint)
MMLTK_REFLECT_FIELDS(WorkspaceMouse)
}  // namespace mmltk::controller
