#pragma once
#include <cstdint>
#include <string_view>
#include "controller/services/persistence_types.h"

namespace mmltk::controller::services {
/// Owns settings parsing, repair, revision admission and atomic publication with translated
/// failures.
class SettingsStore final {
public:
  /// Recover settings and durable revision or return bounded failure information without throwing.
  [[nodiscard]] static PersistenceLoadResult load(std::string_view) noexcept;
  /// Publish only a revision newer than the durable frontier and report the failing stage when
  /// known.
  [[nodiscard]] static PersistenceSaveResult save(
      std::string_view, const mmltk::controller::contracts::GuiSettingsState&,
      std::uint64_t revision) noexcept;
};
}  // namespace mmltk::controller::services
