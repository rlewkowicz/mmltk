#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <cstdint>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <variant>
#include "mmltk/frameworks/reflection/materializer.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "controller/contracts/application_boundary.h"
#include "controller/contracts/workflow/live_slot_target.h"
#include "controller/contracts/workflow/workflows.h"
#include "file_dialog_types.h"
#include "controller/runtime/local_run.h"

namespace mmltk::controller {
class SettingsSystem;

namespace services {
struct ResolvedFileDialog;
}

/// Coherent view of a picker request, current page and eventual result.
struct FileDialogSnapshot final {
  /// Dialog lifetime used to reject commands for an earlier opening.
  std::uint64_t generation = 0U;
  /// A page exists and the request has yet to settle.
  bool active = false;
  /// Stop was requested while the dialog remains active.
  bool cancellation_requested = false;
  /// Field or model destination chosen at open.
  services::FileDialogTarget target{};
  /// Optional terminal path or cancellation associated with the target.
  std::optional<services::FileDialogSelection> selection{};
  /// Version required by commands operating on the visible page.
  std::uint64_t revision = 0;
  /// Current directory view, present only during active browsing.
  std::optional<services::FileDialogPage> page{};
  /// Exact live slot and membership version required for live model requests.
  std::optional<contracts::LiveSlotTarget> live_target{};

  /// Check initial or active state, page consistency, target identity and terminal selection.
  [[nodiscard]] bool valid() const noexcept {
    if (generation == 0U)
      return revision == 0 && !active && !cancellation_requested &&
             !services::valid_file_dialog_target(target) && !selection && !page && !live_target;
    if (revision == 0 || !services::valid_file_dialog_target(target) || active != page.has_value())
      return false;
    const auto* model = std::get_if<services::ModelArtifactTarget>(&target.value);
    if (live_target.has_value() != (model && model->workflow == contracts::FeatureId::Live))
      return false;
    if (live_target && frameworks::reflection::validate_reflected_fields(*live_target))
      return false;
    if (cancellation_requested && !active)
      return false;
    return active ? !selection : !selection || selection->valid_for(target);
  }

  // CLEANUP-IGNORE: FileDialogSnapshot has its own reflected validity boundary despite sharing an event payload
  // shape.
};

/// Critical notification that picker interaction has ended.
struct MMLTK_EVENT(Critical) FileDialogCompleted final {
  /// Final state carrying the selected path or cancellation.
  FileDialogSnapshot snapshot{};
};

/// Critical notification of a terminal picker error.
struct MMLTK_EVENT(Critical) FileDialogFailed final {
  /// Settled state associated with the failed request.
  FileDialogSnapshot snapshot{};
  /// Bounded explanation suitable for display.
  MMLTK_MAX_BYTES(services::kFileDialogTextCapacity) std::string detail {};
};

/// Replaceable notification of the latest directory view.
struct MMLTK_EVENT(LatestState) FileDialogChanged final {
  /// Updated browsing state including revision and available actions.
  FileDialogSnapshot snapshot{};
};

/// Owns asynchronous file browsing and conditional application of settings updates.
class FileDialogSystem final {
public:
  /// Completion, failure and latest-state events delivered to application listeners.
  using event_type = std::variant<FileDialogCompleted, FileDialogFailed, FileDialogChanged>;
  /// Borrow settings through shutdown and validate launch path length and UTF-8.
  FileDialogSystem(SettingsSystem&, std::filesystem::path launch_directory,
                   SystemEventSink<event_type> = {});
  /// Cancel and join any remaining local picker work.
  ~FileDialogSystem();
  /// Resolve the field and start browsing, rejecting unknown targets, exhausted identities or a
  /// busy picker.
  MMLTK_INTENT [[nodiscard]] FileDialogSnapshot Open(services::FileDialogOpen);
  /// Queue an available action and return its loading state, rejecting a stale generation or
  /// revision, a loading page or an invalid request.
  MMLTK_INTENT [[nodiscard]] FileDialogSnapshot Browse(services::FileDialogBrowse);
  /// Cancel eligible browsing for the matching generation, throwing on an expired generation and
  /// preserving any settlement already claimed.
  MMLTK_INTENT [[nodiscard]] FileDialogSnapshot Stop(services::FileDialogStop);
  /// Cancel active browsing unless final settlement has already begun.
  void RequestStop() noexcept;
  /// Request cancellation and join the local worker.
  void Shutdown() noexcept;
  /// Copy the latest picker state under synchronization.
  MMLTK_SNAPSHOT(65536U) [[nodiscard]] FileDialogSnapshot snapshot() const;

private:
  /// Borrowed owner of settings and guarded path updates.
  SettingsSystem& settings_;
  /// Immutable launch directory bounding filesystem access.
  const std::filesystem::path launch_;
  /// Application receiver for page and terminal notifications.
  SystemEventSink<event_type> events_;
  /// Protects current state, pending commands and the settlement claim.
  mutable std::mutex mutex_;
  /// Wakes the worker for new browsing demand.
  std::condition_variable_any ready_;
  /// Latest published generation, page and terminal result.
  FileDialogSnapshot state_{};
  /// Single admitted command awaiting worker processing.
  std::optional<services::FileDialogBrowse> pending_;
  /// Final selection has claimed settlement before settings callbacks run.
  bool settling_ = false;
  /// Owns cancellable execution for the current dialog.
  direct::LocalRun run_;
  /// Browse within the launch root and apply direct settings only after claiming settlement.
  direct::LocalRun::Notification Work(const services::ResolvedFileDialog&,
                                      std::optional<contracts::LiveSlotTarget>,
                                      std::optional<backend::models::rfdetr::CalibrationSource>,
                                      std::stop_token);
  /// Install terminal state and return the corresponding notification for later delivery.
  direct::LocalRun::Notification Finish(std::optional<services::FileDialogSelection>,
                                        std::optional<std::string> detail = {});
  /// Mark eligible browsing cancelled and stop the worker under the state lock.
  void StopLocked() noexcept;
};
MMLTK_REFLECT_FIELDS(FileDialogSnapshot)
MMLTK_REFLECT_FIELDS(FileDialogChanged)
MMLTK_REFLECT_FIELDS(FileDialogCompleted)
MMLTK_REFLECT_FIELDS(FileDialogFailed)
}  // namespace mmltk::controller
