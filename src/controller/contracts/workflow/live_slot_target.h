#pragma once
#include <cstdint>
#include "backend/media/live/live_capture_geometry.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::controller::contracts {
/// Bind a live model edit to observed membership so a reused slot can be rejected.
struct LiveSlotTarget final {
  /// Zero-based slot within the live model limit.
  MMLTK_MAXIMUM(std::uint32_t, backend::media::live::kLiveModelSlots - 1) std::uint32_t slot {};
  /// Membership revision captured with the slot selection.
  std::uint64_t membership_version{};
  /// Compare both slot position and membership revision.
  bool operator==(const LiveSlotTarget&) const = default;
};
MMLTK_REFLECT_FIELDS(LiveSlotTarget)
}  // namespace mmltk::controller::contracts
