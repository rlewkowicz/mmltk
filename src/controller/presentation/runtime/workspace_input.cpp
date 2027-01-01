#include "workspace_input.h"

namespace mmltk::controller {
std::uint64_t WorkspaceInput::SetPeer(std::uint64_t epoch) noexcept {
  buttons_ = 0U;
  latest_.reset();
  return std::exchange(peer_, epoch);
}

void WorkspaceInput::Accept(WorkspaceMouse mouse, PresentationSourceKind source,
                            const char* unavailable) {
  if (unavailable)
    throw contracts::UnavailableError(unavailable);
  if (!mouse.belongs_to(source, peer_))
    throw contracts::InvalidIntentError("Workspace mouse ownership is invalid");
  const auto bit = static_cast<std::uint8_t>(1U << static_cast<unsigned>(mouse.button));
  if (mouse.kind == WorkspaceMouseKind::Press)
    buttons_ |= bit;
  if (mouse.kind == WorkspaceMouseKind::Release)
    buttons_ &= static_cast<std::uint8_t>(~bit);
  if (mouse.kind == WorkspaceMouseKind::Cancel)
    buttons_ = 0U;
  latest_ = std::move(mouse);
}

bool WorkspaceInput::pressed(WorkspaceMouseButton button) const noexcept {
  return (buttons_ & (1U << static_cast<unsigned>(button))) != 0U;
}
}  // namespace mmltk::controller
