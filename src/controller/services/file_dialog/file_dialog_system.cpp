#include "src/controller/services/file_dialog/file_dialog_system.h"
#include <exception>
#include <limits>
#include <stdexcept>
#include <string_view>
#include <utility>
#include "src/common/types/utf8.h"
#include "src/controller/services/file_dialog/file_dialog_catalog.h"
#include "src/controller/services/file_dialog/file_dialog_directory.h"
#include "src/controller/services/settings/settings_system.h"
#include "src/controller/contracts/settings_commands.h"
#include "src/backend/models/rfdetr/contract/deployment.h"
#include "src/pch_std.h"
#include "src/controller/contracts/compute.h"
#include "src/controller/contracts/settings_vocabulary.h"
namespace mmltk::controller {
using services::FileDialogAction;
namespace {
std::uint64_t next_admission_revision(const std::uint64_t current) {
 // A pending command can still publish its admission, ready page, Stop and terminal state.
 if (current > std::numeric_limits<std::uint64_t>::max() - 4U) throw contracts::FailedError("File picker revision exhausted.");
 return current + 1U;
}
std::string bounded_detail(std::string_view error) {
 // Filesystem exception text may contain raw non-UTF-8 file names.
 if (!common::types::valid_utf8(error)) return "Cannot access this path.";
 auto result = error.substr(0, services::kFileDialogTextCapacity);
 while (!common::types::valid_utf8(result)) result.remove_suffix(1);
 return std::string{result};
}
}  // namespace
FileDialogSystem::FileDialogSystem(SettingsSystem& settings, std::filesystem::path launch_directory, SystemEventSink<event_type> events)
    : settings_(settings), launch_(std::move(launch_directory)), events_(std::move(events)) {
 if (!services::BoundedText<services::kFileDialogPathStorageCapacity>::From(launch_.native()).valid() || !common::types::valid_utf8(launch_.native()))
  throw std::invalid_argument("Invalid file picker launch directory.");
}
FileDialogSystem::~FileDialogSystem() { Shutdown(); }
FileDialogSnapshot FileDialogSystem::Open(const services::FileDialogOpen request) {
 const auto resolved = services::file_dialog_catalog().resolve(request);
 if (!resolved) throw contracts::InvalidIntentError("file dialog selector is invalid");
 FileDialogSnapshot admission;
 run_.Start({
  .prepare =
   [this, &resolved, &admission] {
  std::scoped_lock lock(mutex_);
  const auto next = contracts::next_compute_generation(state_.generation);
  if (!next) throw contracts::FailedError("file dialog generation exhausted");
  FileDialogSnapshot prepared{
   .generation = *next,
   .active = true,
   .target = resolved->target,
   .revision = next_admission_revision(state_.revision),
   .page = services::FileDialogPage{
    .mode = resolved->descriptor.mode, .title = std::string(resolved->descriptor.title.view()), .filter = std::string(resolved->descriptor.filter.name.view()), .loading = true
   }
  };
  admission = prepared;
  state_ = std::move(prepared);
  pending_.reset();
  settling_ = false;
 },
  .work = [this, resolved = *resolved](std::stop_token stop) { return Work(resolved, stop); },
  .failure = [this](std::exception_ptr failure) {
  try {
   std::rethrow_exception(failure);
  } catch (const std::exception& error) { return Finish(std::nullopt, bounded_detail(error.what())); } catch (...) {
   return Finish(std::nullopt, "File picker worker failed.");
  }
 },
 });
 return admission;
}
FileDialogSnapshot FileDialogSystem::Browse(services::FileDialogBrowse request) {
 std::scoped_lock lock(mutex_);
 if (!state_.active || state_.cancellation_requested || settling_ || request.generation != state_.generation || request.revision != state_.revision || state_.page->loading)
  throw contracts::BusyError("The file picker has changed.");
 if (!frameworks::reflection::enum_contains(request.action) || request.path.size() >= services::kFileDialogPathStorageCapacity || request.path.contains('\0'))
  throw contracts::InvalidIntentError("Invalid file picker request.");
 if ((request.action == FileDialogAction::Next && !state_.page->next) || (request.action == FileDialogAction::Previous && !state_.page->previous) ||
     (request.action == FileDialogAction::ConfirmOverwrite && state_.page->overwrite.empty()))
  throw contracts::InvalidIntentError("The file picker action is unavailable.");
 const auto revision = next_admission_revision(state_.revision);
 pending_ = std::move(request);
 state_.revision = revision;
 state_.page->loading = true;
 ready_.notify_one();
 return state_;
}
direct::LocalRun::Notification FileDialogSystem::Work(const services::ResolvedFileDialog& resolved, const std::stop_token stop) {
 const auto cancelled = [&] { return Finish(services::FileDialogSelection{.target = resolved.target}); };
 if (stop.stop_requested()) return cancelled();
 services::FileDialogDirectory directory{launch_};
 auto page = *snapshot().page;
 page.root = directory.root();
 page.location = page.root;
 std::string patterns{resolved.descriptor.filter.pattern.view()};
 using Source = backend::models::rfdetr::CalibrationSource;
 std::optional<SettingsSystem::CalibrationSourcePrecondition> calibration;
 if (const auto path = resolved.descriptor.calibration_source_path.view(); !path.empty()) {
  const auto source = contracts::settings_vocabulary::read_enum<Source>(settings_.snapshot().settings_state, path);
  if (!source) throw contracts::InvalidIntentError("Calibration source is unavailable.");
  calibration.emplace(path, *source);
  switch (*source) {
   case Source::ImageDirectory:
    page.mode = contracts::FileDialogMode::OpenFolder;
    page.filter = "Directories";
    patterns = "*";
    break;
   case Source::NormalizedArray:
    page.filter = "Normalized arrays";
    patterns = "*.npy";
    break;
   case Source::CompiledDataset:
    page.filter = "Compiled datasets";
    patterns = "*.mmltk *.bin";
    break;
   case Source::TrainingSplit: throw contracts::InvalidIntentError("The training split already supplies calibration.");
  }
 }
 services::FileDialogBrowse command;
 for (;;) {
  if (stop.stop_requested()) return cancelled();
  auto candidate = page;
  candidate.error.clear();
  candidate.overwrite.clear();
  std::optional<std::string> selected;
  try {
   std::string location{"."};
   switch (command.action) {
    case FileDialogAction::Select:
    case FileDialogAction::ConfirmOverwrite: {
     const auto confirm = command.action == FileDialogAction::ConfirmOverwrite;
     bool needs_confirmation = false;
     auto path = directory.Select(page, confirm ? page.overwrite : command.path, resolved.descriptor.allow_missing_folder, needs_confirmation).string();
     if (needs_confirmation && (!confirm || path != page.overwrite))
      candidate.overwrite = std::move(path);
     else
      selected = std::move(path);
     break;
    }
    case FileDialogAction::Navigate: location = command.path; break;
    case FileDialogAction::CreateFolder:
     directory.Create(page, command.path);
     location = command.path;
     break;
    case FileDialogAction::ToggleFilter: candidate.all_files = !page.all_files; break;
    case FileDialogAction::ToggleHidden: candidate.show_hidden = !page.show_hidden; break;
    case FileDialogAction::Next:
    case FileDialogAction::Previous:
    case FileDialogAction::Refresh: break;
   }
   if (command.action != FileDialogAction::Select && command.action != FileDialogAction::ConfirmOverwrite) directory.List(candidate, location, patterns, command.action, stop);
  } catch (const std::exception& error) {
   candidate = page;
   candidate.error = bounded_detail(error.what());
   candidate.overwrite.clear();
  }
  if (stop.stop_requested()) return cancelled();
  if (selected) {
   // Claim settlement before calling Settings. Stop can win before this point
   // or observe settlement afterwards; listeners can read either system.
   {
    std::scoped_lock lock(mutex_);
    if (!state_.cancellation_requested) settling_ = true;
   }
   if (stop.stop_requested()) return cancelled();
   if (!resolved.descriptor.defer_apply()) {
    auto update = services::resolve_file_dialog_path(services::file_dialog_stable_id(resolved.target), *selected);
    if (!update) throw contracts::FailedError("Selected file path cannot be applied.");
    contracts::SettingsUpdateRequest request;
    request.updates.emplace_back(std::move(*update));
    static_cast<void>(settings_.Update(std::move(request), calibration));
   }
   return Finish(services::FileDialogSelection{.target = resolved.target, .result = services::FileDialogSelected{std::move(*selected)}});
  }
  page = std::move(candidate);
  page.loading = false;
  FileDialogSnapshot observation;
  {
   std::scoped_lock lock(mutex_);
   state_.page = page;
   ++state_.revision;
   observation = state_;
  }
  direct::PublishLazyNoexcept(events_, [&] { return event_type{FileDialogChanged{std::move(observation)}}; });
  std::unique_lock lock(mutex_);
  if (!ready_.wait(lock, stop, [&] { return pending_.has_value(); })) break;
  command = std::move(*pending_);
  pending_.reset();
 }
 return cancelled();
}
direct::LocalRun::Notification FileDialogSystem::Finish(std::optional<services::FileDialogSelection> selection, std::string detail) {
 FileDialogSnapshot settled;
 {
  std::scoped_lock lock(mutex_);
  if (state_.cancellation_requested && !settling_) {
   selection = services::FileDialogSelection{.target = state_.target};
   detail.clear();
  }
  state_.active = false;
  state_.cancellation_requested = false;
  state_.selection = std::move(selection);
  state_.page.reset();
  ++state_.revision;
  settled = state_;
 }
 return [this, settled = std::move(settled), detail = std::move(detail)]() mutable {
  direct::PublishLazyNoexcept(events_, [&] {
   if (!settled.selection) return event_type{FileDialogFailed{std::move(settled), std::move(detail)}};
   return event_type{FileDialogCompleted{std::move(settled)}};
  });
 };
}
void FileDialogSystem::StopLocked() noexcept {
 if (!state_.active || state_.cancellation_requested || settling_) return;
 state_.cancellation_requested = true;
 ++state_.revision;
 static_cast<void>(run_.Stop());
}
FileDialogSnapshot FileDialogSystem::Stop(services::FileDialogStop request) {
 std::scoped_lock lock(mutex_);
 if (request.generation != state_.generation) throw contracts::InvalidIntentError("File picker generation expired.");
 StopLocked();
 return state_;
}
void FileDialogSystem::RequestStop() noexcept {
 std::scoped_lock lock(mutex_);
 StopLocked();
}
void FileDialogSystem::Shutdown() noexcept {
 RequestStop();
 run_.StopAndJoin();
}
FileDialogSnapshot FileDialogSystem::snapshot() const {
 std::scoped_lock lock(mutex_);
 return state_;
}
}  // namespace mmltk::controller
