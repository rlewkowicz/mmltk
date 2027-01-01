#pragma once
#include <compare>
#include <cstdint>
#include <limits>

namespace mmltk::controller::presentation {
/// Opaque logical image key independent of its physical mailbox slot.
struct WorkspaceContentIdentity final {
  /// Producer session distinguishing otherwise equal image numbers.
  std::uint64_t session = 0U;
  /// Content number scoped to that session.
  std::uint64_t sequence = 0U;

  /// Accept any pair other than the all-zero sentinel.
  [[nodiscard]] constexpr bool valid() const noexcept { return session != 0U || sequence != 0U; }

  /// Compare session first and sequence second.
  constexpr auto operator<=>(const WorkspaceContentIdentity&) const = default;
};
/// Shared wire selector for the plane carrying workspace content.
enum class WorkspacePresentationLayer : std::uint64_t {
  /// Main page-visible image plane.
  Primary = 0U,
  /// Sentinel indicating no plane was selected.
  Invalid = std::numeric_limits<std::uint64_t>::max(),
};
}  // namespace mmltk::controller::presentation
