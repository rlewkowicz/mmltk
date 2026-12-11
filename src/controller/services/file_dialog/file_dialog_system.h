#pragma once
#include "src/frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include "src/controller/contracts/application_boundary.h"
#include "src/controller/services/file_dialog/file_dialog_catalog.h"
#include "src/controller/services/file_dialog/file_dialog_types.h"
#include "src/controller/services/settings/settings_system.h"
#include "src/controller/runtime/local_run.h"
namespace mmltk::controller {
struct FileDialogSnapshot final {
 std::uint64_t generation = 0U;
 bool active = false;
 bool cancellation_requested = false;
 services::FileDialogTarget target{};
 std::optional<services::FileDialogSelection> selection{};
 std::uint64_t revision = 0;
 std::optional<services::FileDialogPage> page{};
 [[nodiscard]] bool valid() const noexcept {
  if (generation == 0U) return revision == 0 && !active && !cancellation_requested && !services::valid_file_dialog_target(target) && !selection && !page;
  if (revision == 0 || !services::valid_file_dialog_target(target) || active != page.has_value()) return false;
  if (cancellation_requested && !active) return false;
  return active ? !selection : !selection || selection->valid_for(target);
 }
 // CLEANUP-IGNORE: FileDialogSnapshot has its own reflected validity boundary despite sharing an event payload
 // shape.
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] FileDialogCompleted final {
 FileDialogSnapshot snapshot{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::Critical}]] FileDialogFailed final {
 FileDialogSnapshot snapshot{};
 MMLTK_MAX_BYTES(services::kFileDialogTextCapacity) std::string detail{};
};
struct[[= contracts::reflection::Event{contracts::reflection::EventDelivery::LatestState}]] FileDialogChanged final {
 FileDialogSnapshot snapshot{};
};
class FileDialogSystem final {
public:
 using event_type = std::variant<FileDialogCompleted, FileDialogFailed, FileDialogChanged>;
 FileDialogSystem(SettingsSystem&, std::filesystem::path launch_directory, SystemEventSink<event_type> = {});
 ~FileDialogSystem();
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] FileDialogSnapshot Open(services::FileDialogOpen);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] FileDialogSnapshot Browse(services::FileDialogBrowse);
 [[= contracts::reflection::direct::IntentEndpoint{}]] [[nodiscard]] FileDialogSnapshot Stop(services::FileDialogStop);
 void RequestStop() noexcept;
 void Shutdown() noexcept;
 [[= contracts::reflection::Snapshot{65536U}]] [[nodiscard]] FileDialogSnapshot snapshot() const;

private:
 SettingsSystem& settings_;
 const std::filesystem::path launch_;
 SystemEventSink<event_type> events_;
 mutable std::mutex mutex_;
 std::condition_variable_any ready_;
 FileDialogSnapshot state_{};
 std::optional<services::FileDialogBrowse> pending_;
 bool settling_ = false;
 direct::LocalRun run_;
 direct::LocalRun::Notification Work(const services::ResolvedFileDialog&, std::stop_token);
 direct::LocalRun::Notification Finish(std::optional<services::FileDialogSelection>, std::string detail = {});
 void StopLocked() noexcept;
};
MMLTK_REFLECT_FIELDS(FileDialogSnapshot)
MMLTK_REFLECT_FIELDS(FileDialogChanged)
MMLTK_REFLECT_FIELDS(FileDialogCompleted)
MMLTK_REFLECT_FIELDS(FileDialogFailed)
}  // namespace mmltk::controller
