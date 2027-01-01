#include "file_dialog_catalog.h"
#include "pch_std.h"
#include "controller/contracts/settings/settings_projection.h"
#include "controller/contracts/settings/gui_settings_states.h"
#include "controller/contracts/model/model_selection.h"
#include "controller/contracts/workflow/workflow_output.h"
#include "frameworks/reflection/reflection_metadata.h"
#include "frameworks/serialization/serialization.h"

namespace mmltk::controller::services {
FileDialogCatalog FileDialogCatalog::Build() {
  /// Model artifact categories used when deriving picker metadata from reflected declarations.
  using Input = backend::models::catalog::ModelArtifactInputKind;
  std::inplace_vector<FileDialogDescriptor, kFileDialogCatalogCapacity> dialogs;
  const auto append = [&](std::uint64_t stable_id, std::string_view path,
                          contracts::reflection::ReflectedWorkflowPolicy workflows,
                          const contracts::WorkflowPathDialog& dialog, bool allow_missing_folder,
                          std::optional<Input> input, std::string_view calibration_source) {
    if (dialogs.size() == dialogs.capacity())
      throw std::logic_error("file-dialog declarations exceed fixed catalog capacity");
    FileDialogDescriptor descriptor{};
    descriptor.stable_id = stable_id;
    descriptor.field_path = decltype(descriptor.field_path)::From(path);
    descriptor.workflows = workflows;
    descriptor.title = decltype(descriptor.title)::From(dialog.title);
    descriptor.filter.name = decltype(descriptor.filter.name)::From(dialog.filter);
    descriptor.filter.pattern = decltype(descriptor.filter.pattern)::From(dialog.pattern);
    descriptor.mode = dialog.mode;
    descriptor.allow_missing_folder = allow_missing_folder;
    descriptor.model_input = input;
    if (!calibration_source.empty()) {
      descriptor.calibration_source_path =
          decltype(descriptor.calibration_source_path)::From(calibration_source);
      if (!descriptor.calibration_source_path.valid())
        throw std::logic_error("file-dialog catalog has invalid calibration source");
    }
    dialogs.push_back(std::move(descriptor));
  };
  contracts::visit_settings_leaves<contracts::GuiSettingsState>(
      [&]<class Owner, class, class>(const contracts::SettingsLeafFact& field) {
        if (field.file_dialog)
          append(field.stable_id, field.path, field.workflows, *field.file_dialog,
                 std::same_as<Owner, contracts::WorkflowOutputSelection>, std::nullopt,
                 field.calibration_source_path);
      });
  std::array<std::string, contracts::kFeatureCount> patterns{};
  for (const auto& row : contracts::kModelSelectionCompatibility) {
    if (!row.custom_allowed)
      continue;
    auto& pattern = patterns[static_cast<std::size_t>(row.workflow)];
    if (!pattern.empty())
      pattern += ' ';
    pattern += row.dialog_pattern;
  }
  for (const auto& row : contracts::kModelSelectionCompatibility) {
    if (!row.custom_allowed)
      continue;
    const contracts::WorkflowPathDialog dialog{"Select custom model", "Compatible model artifacts",
                                               patterns[static_cast<std::size_t>(row.workflow)]};
    append(contracts::settings_field_stable_id(row.artifact_field_path), row.artifact_field_path,
           {{row.workflow}, 1U}, dialog, false, row.input, {});
  }
  return Create(dialogs);
}

FileDialogCatalog FileDialogCatalog::Create(const std::span<const FileDialogDescriptor> entries) {
  if (entries.empty() || entries.size() > kFileDialogCatalogCapacity)
    throw std::logic_error("file-dialog catalog has invalid capacity");
  FileDialogCatalog result{};
  result.size_ = static_cast<std::uint16_t>(entries.size());
  std::copy(entries.begin(), entries.end(), result.entries_.begin());
  for (std::size_t left = 0U; left < entries.size(); ++left) {
    const auto& entry = entries[left];
    if (entry.stable_id == 0U ||
        entry.stable_id !=
            mmltk::controller::contracts::settings_field_stable_id(entry.field_path.view()) ||
        !entry.field_path.valid() || !entry.workflows.valid() || !entry.title.valid() ||
        !entry.filter.name.valid() || !entry.filter.pattern.valid() ||
        !mmltk::frameworks::reflection::enum_contains(entry.mode) ||
        (entry.model_input && !mmltk::frameworks::reflection::enum_contains(*entry.model_input))) {
      throw std::logic_error("file-dialog catalog has invalid declaration metadata");
    }
    for (std::size_t right = left + 1U; right < entries.size(); ++right) {
      if (entry.stable_id == entries[right].stable_id ||
          entry.field_path.view() == entries[right].field_path.view()) {
        throw std::logic_error("file-dialog catalog has a duplicate declaration");
      }
    }
  }
  return result;
}

std::optional<ResolvedFileDialog> FileDialogCatalog::resolve(
    const FileDialogOpen request) const noexcept {
  if (!valid_file_dialog_target(request.target))
    return std::nullopt;
  const auto stable_id = file_dialog_stable_id(request.target);
  const auto found = std::ranges::find(entries(), stable_id, &FileDialogDescriptor::stable_id);
  if (found == entries().end())
    return std::nullopt;
  if (const auto* target = std::get_if<ModelArtifactTarget>(&request.target.value)) {
    if (!found->model_input)
      return std::nullopt;
    const auto* compatibility = mmltk::controller::contracts::find_model_selection_compatibility(
        target->workflow, target->input);
    if (compatibility == nullptr ||
        !contracts::model_selection_source_allowed(*compatibility,
                                                   contracts::ModelSelectionSource::Custom) ||
        found->field_path.view() != compatibility->artifact_field_path ||
        !found->workflows.allows(target->workflow) || found->model_input != target->input)
      return std::nullopt;
  } else if (found->model_input) {
    return std::nullopt;
  }
  return ResolvedFileDialog{*found, request.target};
}

const FileDialogCatalog& file_dialog_catalog() {
  static const FileDialogCatalog catalog = FileDialogCatalog::Build();
  return catalog;
}

std::optional<mmltk::controller::contracts::SettingsValueUpdate> resolve_file_dialog_path(
    const ResolvedFileDialog& resolved, const std::string_view path) {
  if (resolved.descriptor.defer_apply() || path.empty() ||
      path.size() > mmltk::frameworks::reflection::kMaximumPathBytes)
    return std::nullopt;
  auto value = mmltk::frameworks::serialization::wire::FlatValue::text(
      path, mmltk::frameworks::reflection::kMaximumPathBytes);
  if (!value)
    return std::nullopt;
  return mmltk::controller::contracts::SettingsValueUpdate{
    .path = std::string(resolved.descriptor.field_path.view()), .value = std::move(*value)};
}
}  // namespace mmltk::controller::services
