#include "integration_control.h"
#include <cstdlib>
#include <string_view>

namespace mmltk::controller::contracts {
bool workspace_integration_requested() noexcept {
  const char* const requested = std::getenv("MMLTK_RUN_WORKSPACE_WAYLAND_INTEGRATION");
  return requested != nullptr && std::string_view{requested} == "1";
}
}  // namespace mmltk::controller::contracts
