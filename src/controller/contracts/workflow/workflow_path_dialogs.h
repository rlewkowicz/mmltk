#pragma once
#include <concepts>
#include <meta>
#include <optional>
#include <string_view>
#include <type_traits>
#include "mmltk/frameworks/reflection/member_path.h"
#include "backend/media/live/live_sample_settings.h"
#include "backend/models/rfdetr/contract/deployment.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "view_state.h"
#include "workflows.h"

namespace mmltk::controller::contracts {
/// Controller-provided file picker metadata for paths owned by backend request types.
struct WorkflowPathDialog final {
  /// Borrowed prompt identifying what the user should select.
  std::string_view title;
  /// Display label for the file or directory filter.
  std::string_view filter;
  /// Borrowed filename matching patterns for the dialog.
  std::string_view pattern;
  /// Choose the picker operation, defaulting to opening a file.
  FileDialogMode mode = FileDialogMode::OpenFile;
  /// Compare prompt, filtering and picker behavior.
  constexpr bool operator==(const WorkflowPathDialog&) const noexcept = default;
};

/// Match a complete typed path beneath the GUI workflows member.
template <auto Path, auto... Members>
concept WorkflowMemberPath =
    std::same_as<std::remove_cv_t<decltype(Path)>, frameworks::reflection::MemberPathAccessor<
                                                       &GuiSettingsState::workflows, Members...>>;
/// Recognize a path ending at a deployment calibration data field.
template <auto Path>
concept CalibrationDataPath =
    std::meta::reflect_constant(Path.terminal_member) ==
    std::meta::reflect_constant(&backend::models::rfdetr::DeploymentCalibration::path);

/// Select a controller-defined picker for the typed path or return no override.
template <auto Path>
[[nodiscard]] consteval std::optional<WorkflowPathDialog> workflow_path_dialog() {
  /// Identify model request members that receive workflow-specific pickers.
  namespace rf = backend::models::rfdetr;
  if constexpr (CalibrationDataPath<Path>)
    return WorkflowPathDialog{"Select calibration data", "Calibration data", "*",
                              FileDialogMode::OpenFile};
  /// Root of the workflow paths matched against dialog policies.
  using Workflows = WorkflowSettingsState;
  constexpr auto compiled_dataset = [](std::string_view title) {
    return WorkflowPathDialog{title, "Compiled datasets", "*.mmltk *.bin",
                              FileDialogMode::OpenFile};
  };
  if constexpr (WorkflowMemberPath<Path, &Workflows::live, &LiveViewState::samples,
                                   &backend::media::live::LiveSampleSettings::bin_override>)
    return compiled_dataset("Select Live reference dataset");
  if constexpr (WorkflowMemberPath<Path, &Workflows::live, &LiveViewState::samples,
                                   &backend::media::live::LiveSampleSettings::destination>)
    return WorkflowPathDialog{"Select Live sample directory", "Directories", "*",
                              FileDialogMode::OpenFolder};
  if constexpr (WorkflowMemberPath<Path, &Workflows::validate, &ValidateViewState::request,
                                   &rf::ValidateRequest::compiled_path> ||
                WorkflowMemberPath<Path, &Workflows::train, &TrainViewState::request,
                                   &rf::TrainRequest::val_compiled_path>)
    return compiled_dataset("Select validation dataset");
  if constexpr (WorkflowMemberPath<Path, &Workflows::train, &TrainViewState::request,
                                   &rf::TrainRequest::resume_path>)
    return WorkflowPathDialog{"Select training session", "Session manifests", "*.json",
                              FileDialogMode::OpenFile};
  if constexpr (WorkflowMemberPath<Path, &Workflows::train, &TrainViewState::request,
                                   &rf::TrainRequest::train_compiled_path>)
    return compiled_dataset("Select training dataset");
  if constexpr (WorkflowMemberPath<Path, &Workflows::train, &TrainViewState::request,
                                   &rf::TrainRequest::test_compiled_path>)
    return compiled_dataset("Select test dataset");
  if constexpr (WorkflowMemberPath<Path, &Workflows::train, &TrainViewState::request,
                                   &rf::TrainRequest::class_layout_path> ||
                WorkflowMemberPath<Path, &Workflows::validate, &ValidateViewState::request,
                                   &rf::ValidateRequest::class_layout_path> ||
                WorkflowMemberPath<Path, &Workflows::predict, &PredictViewState::request,
                                   &rf::PredictRequest::class_layout_path>)
    return WorkflowPathDialog{"Select class layout", "Class descriptors", "*.classes.json *.json",
                              FileDialogMode::OpenFile};
  return std::nullopt;
}
}  // namespace mmltk::controller::contracts
