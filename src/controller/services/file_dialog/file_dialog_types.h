#pragma once
#include "frameworks/reflection/reflected_declarations.h"
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "controller/contracts/application_boundary.h"
#include "backend/models/catalog/artifacts.h"
#include "controller/contracts/workflow/workflows.h"

namespace mmltk::controller::services {
/// Reserve 512 bytes for picker text, including the terminator for fixed-size labels and filters.
inline constexpr std::size_t kFileDialogTextCapacity = 512U;
/// Path storage includes one byte beyond the reflected path limit for termination.
inline constexpr std::size_t kFileDialogPathStorageCapacity =
    mmltk::frameworks::reflection::kMaximumPathBytes + 1U;

/// Successful file or directory selection.
struct FileDialogSelected final {
  /// Nonempty runtime spelling within the shared path byte limit.
  MMLTK_MIN_BYTES(1U) MMLTK_MAX_PATH_BYTES std::string path {};
  /// Compare selected path text exactly.
  constexpr bool operator==(const FileDialogSelected&) const noexcept = default;
};

/// Terminal result when the picker closes without choosing a path.
struct FileDialogCancelled final {
  /// Treat all empty cancellation results as equivalent.
  constexpr bool operator==(const FileDialogCancelled&) const noexcept = default;
};

/// Route a chosen path directly into a reflected settings field.
struct SettingsFieldTarget final {
  /// Stable declaration identity resolved by the service catalog.
  [[= mmltk::controller::contracts::reflection::direct::FileDialogFieldIdentity{}]] std::uint64_t
      stable_id = 0U;
  /// Compare the destination field identity.
  constexpr bool operator==(const SettingsFieldTarget&) const noexcept = default;
};

/// Route a chosen file through workflow-specific model selection.
struct ModelArtifactTarget final {
  /// Reflected field identity associated with the model input.
  [[= mmltk::controller::contracts::reflection::direct::FileDialogFieldIdentity{}]] std::uint64_t
      stable_id = 0U;
  /// Feature whose compatibility rules govern the choice.
  mmltk::controller::contracts::FeatureId workflow = mmltk::controller::contracts::FeatureId::Train;
  /// Required model artifact category for this target.
  mmltk::backend::models::catalog::ModelArtifactInputKind input =
      mmltk::backend::models::catalog::ModelArtifactInputKind::None;
  /// Match the declaration, workflow and input kind.
  constexpr bool operator==(const ModelArtifactTarget&) const noexcept = default;
};

/// Typed destination for a native picker request and its eventual response.
struct FileDialogTarget final {
  /// Supported alternatives for direct updates and deferred model selection.
  using variant_type = std::variant<SettingsFieldTarget, ModelArtifactTarget>;
  /// Destination selected by the requesting workflow.
  variant_type value{};
  /// Require identical target kind and destination facts.
  constexpr bool operator==(const FileDialogTarget&) const noexcept = default;
};

/// Read the declaration key from either target alternative.
[[nodiscard]] constexpr std::uint64_t file_dialog_stable_id(
    const FileDialogTarget& target) noexcept {
  return std::visit([](const auto& value) { return value.stable_id; }, target.value);
}

/// Require a nonzero field identity and, for models, a valid feature and specified input.
[[nodiscard]] constexpr bool valid_file_dialog_target(const FileDialogTarget& target) noexcept {
  return std::visit(
      [](const auto& value) {
        if (value.stable_id == 0U)
          return false;
        if constexpr (std::same_as<std::remove_cvref_t<decltype(value)>, ModelArtifactTarget>) {
          return mmltk::controller::contracts::valid_feature(value.workflow) &&
                 value.input != mmltk::backend::models::catalog::ModelArtifactInputKind::None;
        }
        return true;
      },
      target.value);
}

/// Terminal picker result paired with its original destination.
struct FileDialogSelection final {
  /// Destination against which the receiver checks the response.
  FileDialogTarget target{};
  /// Cancellation or an accepted runtime path.
  std::variant<FileDialogCancelled, FileDialogSelected> result{};

  /// Check whether the result carries a chosen path.
  [[nodiscard]] bool selected() const noexcept {
    return std::holds_alternative<FileDialogSelected>(result);
  }

  /// Validate the destination and any selected path against reflected limits.
  [[nodiscard]] bool valid() const noexcept {
    if (!valid_file_dialog_target(target))
      return false;
    const auto* selected_value = std::get_if<FileDialogSelected>(&result);
    return selected_value == nullptr ||
           !mmltk::frameworks::reflection::validate_reflected_fields(*selected_value);
  }

  /// Require a valid result for the exact expected target.
  [[nodiscard]] bool valid_for(const FileDialogTarget& expected_target) const noexcept {
    return target == expected_target && valid();
  }
};

/// Identify a declared application field whose installed policy controls the requested picker.
struct[[= mmltk::controller::contracts::reflection::all_feature_scope()]] FileDialogOpen final {
  /// Destination from which the service resolves browsing policy.
  FileDialogTarget target{};
  /// Compare requests by destination identity.
  constexpr bool operator==(const FileDialogOpen&) const noexcept = default;
};

/// Publish at most 48 directory entries in a single response.
inline constexpr std::size_t kFileDialogPageCapacity = 48U;
/// Limit each entry basename to 255 encoded bytes.
inline constexpr std::size_t kFileDialogNameCapacity = 255U;

/// Single selectable item relative to the current directory.
struct FileDialogEntry final {
  /// Basename bounded to the picker’s entry limit.
  MMLTK_MAX_BYTES(kFileDialogNameCapacity) std::string name {};
  /// Indicates an item eligible for directory navigation.
  bool directory = false;
  /// Match the item spelling and directory flag.
  bool operator==(const FileDialogEntry&) const = default;
};

/// Bounded browsing state published for one directory and filter selection.
struct FileDialogPage final {
  /// Displayed launch boundary for navigation.
  MMLTK_MAX_PATH_BYTES std::string root{};
  /// Displayed directory against which relative input resolves.
  MMLTK_MAX_PATH_BYTES std::string location{};
  /// Operation governing eligible selections and save confirmation.
  contracts::FileDialogMode mode = contracts::FileDialogMode::OpenFile;
  /// Dialog caption supplied by the resolved field.
  MMLTK_MAX_BYTES(kFileDialogTextCapacity) std::string title {};
  /// User-facing description of the active matching rule.
  MMLTK_MAX_BYTES(kFileDialogTextCapacity) std::string filter {};
  /// Bypass the default file pattern when listing entries.
  bool all_files = false;
  /// Include otherwise hidden names in the directory view.
  bool show_hidden = false;
  /// An earlier page is available in the current ordering.
  bool previous = false;
  /// A later page is available in the current ordering.
  bool next = false;
  /// The worker is preparing a response to an admitted command.
  bool loading = false;
  /// Existing save destination awaiting explicit replacement confirmation.
  MMLTK_MAX_PATH_BYTES std::string overwrite{};
  /// Bounded recoverable problem shown while browsing continues.
  MMLTK_MAX_BYTES(kFileDialogTextCapacity) std::string error {};
  /// Sorted directory contents limited to one page.
  MMLTK_MAX_ITEMS(kFileDialogPageCapacity) std::vector<FileDialogEntry> entries {};
};
/// Operations available against a specific picker revision.
enum class FileDialogAction : std::uint8_t {
  /// Open the requested directory within the launch boundary.
  Navigate,
  /// Reload the current location and its listing.
  Refresh,
  /// Request entries preceding the current page.
  Previous,
  /// Request entries following the current page.
  Next,
  /// Switch between matching files and all files.
  ToggleFilter,
  /// Switch visibility of hidden names.
  ToggleHidden,
  /// Create one child directory at the current location.
  CreateFolder,
  /// Validate a chosen path under the current mode.
  Select,
  /// Accept the existing save destination awaiting confirmation.
  ConfirmOverwrite
};
MMLTK_REFLECT_ENUM(FileDialogAction)

/// Revision-checked command for the active directory view.
struct[[= contracts::reflection::all_feature_scope()]] FileDialogBrowse final {
  /// Opening identity that must still be active.
  std::uint64_t generation = 0;
  /// Exact page version from which the command originated.
  std::uint64_t revision = 0;
  /// Determines how the worker interprets the optional path.
  FileDialogAction action = FileDialogAction::Refresh;
  /// Location, selection or folder name needed by the chosen action.
  MMLTK_MAX_PATH_BYTES std::string path{};
};

/// Cancel browsing for a particular dialog lifetime.
struct[[= contracts::reflection::all_feature_scope()]] FileDialogStop final {
  /// Opening identity to cancel, independent of page revision.
  std::uint64_t generation = 0;
};
MMLTK_REFLECT_FIELDS(FileDialogEntry)
MMLTK_REFLECT_FIELDS(FileDialogPage)
MMLTK_REFLECT_FIELDS(FileDialogBrowse)
MMLTK_REFLECT_FIELDS(FileDialogStop)
MMLTK_REFLECT_FIELDS(SettingsFieldTarget)
MMLTK_REFLECT_FIELDS(ModelArtifactTarget)
MMLTK_REFLECT_FIELDS(FileDialogTarget)
MMLTK_REFLECT_FIELDS(FileDialogOpen)
MMLTK_REFLECT_FIELDS(FileDialogSelected)
MMLTK_REFLECT_FIELDS(FileDialogCancelled)
MMLTK_REFLECT_FIELDS(FileDialogSelection)
}  // namespace mmltk::controller::services
