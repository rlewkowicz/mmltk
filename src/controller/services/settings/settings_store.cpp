#include "settings_store.h"
#include "pch_std.h"
#include "common/io/json_file.h"
#include "controller/contracts/settings/gui_settings.h"
#include "controller/contracts/settings/gui_settings_mutation.h"
#include "controller/contracts/settings/gui_settings_states.h"

namespace mmltk::controller::services {
/// Atomic JSON persistence and file error reporting.
namespace common_io = mmltk::common::io;
/// Native settings validation, conversion and snapshot operations.
namespace contracts = mmltk::controller::contracts;

namespace {
/// Associates a storage failure with its failing write stage.
class SettingsStoreError final : public std::runtime_error {
public:
  /// Retain the operation stage alongside the exception explanation.
  SettingsStoreError(SettingsStoreWriteStage value, std::string message)
      : std::runtime_error(std::move(message)), stage(value) {}

  /// Storage phase exposed in the translated persistence result.
  const SettingsStoreWriteStage stage;
};

/// Typed settings paired with the durable revision recovered from disk.
struct StoredSettings final {
  /// Recovered application preferences or their defaults.
  contracts::GuiSettingsState settings = contracts::default_gui_settings_state();
  /// Revision that subsequent writes must exceed.
  std::uint64_t revision_frontier = 0U;
};

/// Truncate exception text to at most 256 bytes before returning a persistence failure.
[[nodiscard]] std::string bounded_detail(const std::exception& error) {
  constexpr std::size_t kMaximumDetailBytes = 256U;
  std::string detail = error.what();
  if (detail.size() > kMaximumDetailBytes)
    detail.resize(kMaximumDetailBytes);
  return detail;
}

/// Translate the atomic JSON writer’s failure into the settings stage.
[[nodiscard]] SettingsStoreWriteStage settings_write_stage(
    const common_io::JsonWriteStage stage) noexcept {
  switch (stage) {
    case common_io::JsonWriteStage::kOpen:
      return SettingsStoreWriteStage::Open;
    case common_io::JsonWriteStage::kFlush:
      return SettingsStoreWriteStage::Flush;
    case common_io::JsonWriteStage::kRename:
      return SettingsStoreWriteStage::Rename;
  }
  return SettingsStoreWriteStage::Open;
}

/// JSON metadata key carrying the persisted revision.
constexpr std::string_view kRevisionField{"settings_revision"};

/// Return an absent revision when omitted and reject metadata that is not unsigned.
[[nodiscard]] std::optional<std::uint64_t> read_revision(const nlohmann::json& document) {
  const auto entry = document.find(kRevisionField);
  if (entry == document.end())
    return std::nullopt;
  if (!entry->is_number_unsigned())
    throw SettingsStoreError{SettingsStoreWriteStage::Validation,
                             "settings revision metadata must be an unsigned integer"};
  return entry->get<std::uint64_t>();
}

/// Validate typed settings, create parents and atomically install revisioned JSON, attempting to
/// remove temporary output after failure.
void save_record(const std::filesystem::path& path, const contracts::GuiSettingsState& settings,
                 const std::uint64_t revision_frontier,
                 std::optional<nlohmann::json> canonical = std::nullopt) {
  if (!contracts::gui_settings_valid(settings)) {
    throw SettingsStoreError{SettingsStoreWriteStage::Validation,
                             "refusing to persist invalid typed GUI settings"};
  }
  const std::filesystem::path parent = path.parent_path();
  if (!parent.empty()) {
    std::error_code error;
    std::filesystem::create_directories(parent, error);
    if (error) {
      throw SettingsStoreError{
        SettingsStoreWriteStage::Parent,
        "failed to create settings directory `" + parent.string() + "`: " + error.message()};
    }
  }
  nlohmann::json document =
      canonical ? std::move(*canonical) : contracts::snapshot_gui_settings(settings);
  document[std::string{kRevisionField}] = revision_frontier;
  const auto failure = common_io::write_json_text_file_atomic(path, document.dump(2));
  if (failure.has_value()) {
    std::error_code cleanup_error;
    std::filesystem::remove(path.string() + ".tmp", cleanup_error);
    throw SettingsStoreError{settings_write_stage(*failure),
                             "failed to persist GUI settings `" + path.string() + "` at stage " +
                                 std::string(common_io::to_string(*failure))};
  }
}

/// Recover defaults or normalized settings and repair existing documents while preserving the
/// revision frontier.
StoredSettings load_record(const std::filesystem::path& path) {
  StoredSettings record;
  std::error_code error;
  const bool existed = std::filesystem::exists(path, error) && !error;
  // A directory has no durable revision. Recovery must still reach rename.
  const auto location = path.string();
  const auto raw = existed && std::filesystem::is_directory(path, error)
                       ? std::nullopt
                       : contracts::read_gui_settings_document(location);
  const auto raw_revision = raw ? read_revision(*raw) : std::nullopt;
  auto converted = raw ? contracts::convert_gui_settings_document(location, *raw, record.settings)
                       : std::nullopt;
  const auto normalized_revision = converted ? read_revision(converted->normalized) : std::nullopt;
  record.revision_frontier = normalized_revision.value_or(raw_revision.value_or(0U));
  if (converted) {
    if (converted->repair_required || (raw_revision && !normalized_revision))
      save_record(path, record.settings, record.revision_frontier, std::move(converted->canonical));
  } else if (existed) {
    save_record(path, record.settings, record.revision_frontier);
  }
  return record;
}
}  // namespace

PersistenceLoadResult SettingsStore::load(const std::string_view location) noexcept {
  try {
    const std::filesystem::path path{location};
    auto record = load_record(path);
    return {.terminal = PersistenceTerminal::Succeeded,
            .settings = std::make_unique<contracts::GuiSettingsState>(std::move(record.settings)),
            .revision_frontier = record.revision_frontier};
  } catch (const SettingsStoreError& error) {
    return {.detail = bounded_detail(error), .stage = error.stage};
  } catch (const std::exception& error) {
    return {.detail = bounded_detail(error)};
  } catch (...) {
    return {.detail = "settings load failed"};
  }
}

PersistenceSaveResult SettingsStore::save(const std::string_view location,
                                          const contracts::GuiSettingsState& settings,
                                          const std::uint64_t revision) noexcept {
  try {
    const std::filesystem::path path{location};
    const auto current = load_record(path);
    if (revision <= current.revision_frontier)
      return {.revision = revision,
              .detail = "settings revision is not newer than durable frontier"};
    save_record(path, settings, revision);
    return {.terminal = PersistenceTerminal::Succeeded, .revision = revision};
  } catch (const SettingsStoreError& error) {
    return {.revision = revision, .detail = bounded_detail(error), .stage = error.stage};
  } catch (const std::exception& error) {
    return {.revision = revision, .detail = bounded_detail(error)};
  } catch (...) {
    return {.revision = revision, .detail = "settings save failed"};
  }
}
}  // namespace mmltk::controller::services
