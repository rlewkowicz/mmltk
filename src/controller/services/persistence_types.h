#pragma once
#include <cstdint>
#include <string>
#include <memory>
#include <optional>
#include "controller/contracts/settings/gui_settings_states.h"

namespace mmltk::controller::services {
/// Final outcome of loading or saving settings.
enum class PersistenceTerminal : std::uint8_t {
  /// The requested persistence operation completed successfully.
  Succeeded,
  /// Validation or storage prevented successful completion.
  Failed,
  /// The operation stopped before successful completion.
  Cancelled,
};
/// Identifies where a settings publication encountered trouble.
enum class SettingsStoreWriteStage : unsigned char {
  /// Preparing the destination’s parent directory.
  Parent,
  /// Opening private output for the settings write.
  Open,
  /// Writing or flushing pending settings bytes.
  Flush,
  /// Installing the staged file at its final destination.
  Rename,
  /// Checking the settings representation before publication.
  Validation
};

/// Recovered settings and revision information or a terminal explanation.
struct PersistenceLoadResult final {
  /// Outcome of the load attempt.
  PersistenceTerminal terminal = PersistenceTerminal::Failed;
  /// Exclusively owned state returned by successful recovery.
  std::unique_ptr<mmltk::controller::contracts::GuiSettingsState> settings{};
  /// Highest recovered revision used to advance future persistence.
  std::uint64_t revision_frontier = 0U;
  /// Explanation supplied when recovery cannot complete normally.
  std::string detail{};
  /// Associated storage failure location when available.
  std::optional<SettingsStoreWriteStage> stage{};

  /// Require successful completion and a nonnull settings payload.
  [[nodiscard]] bool succeeded() const noexcept {
    return terminal == PersistenceTerminal::Succeeded && settings != nullptr;
  }
};

/// Result of attempting to persist a specific settings revision.
struct PersistenceSaveResult final {
  /// Outcome of the attempted publication.
  PersistenceTerminal terminal = PersistenceTerminal::Failed;
  /// Settings revision associated with this write.
  std::uint64_t revision = 0U;
  /// Failure explanation supplied by the storage implementation.
  std::string detail{};
  /// Operation responsible for a write failure when known.
  std::optional<SettingsStoreWriteStage> stage{};

  /// Check whether settings publication completed successfully.
  [[nodiscard]] bool succeeded() const noexcept {
    return terminal == PersistenceTerminal::Succeeded;
  }
};
}  // namespace mmltk::controller::services
