#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include "backend/models/catalog/artifacts.h"
#include "controller/contracts/settings/settings_commands.h"
#include "controller/contracts/workflow/workflows.h"
#include "file_dialog_types.h"

namespace mmltk::controller::services {
/// Limit the installed picker catalog to 64 declaration-derived entries.
inline constexpr std::size_t kFileDialogCatalogCapacity = 64U;

/// Fixed-size zero-padded text reserving one byte for termination.
template <std::size_t Capacity>
struct BoundedText final {
  /// Inline storage including the terminating null.
  std::array<char, Capacity> bytes{};
  /// Content length in bytes excluding the terminator.
  std::uint16_t size = 0U;

  /// Copy nonempty text that leaves terminator space, otherwise return an empty value.
  [[nodiscard]] static constexpr BoundedText From(const std::string_view value) noexcept {
    BoundedText result{};
    if (value.empty() || value.size() >= result.bytes.size())
      return result;
    std::copy_n(value.data(), value.size(), result.bytes.data());
    result.size = static_cast<std::uint16_t>(value.size());
    return result;
  }

  /// Require nonempty content without embedded nulls and zero-filled trailing storage.
  [[nodiscard]] constexpr bool valid() const noexcept {
    return size != 0U && size < bytes.size() && bytes[size] == '\0' &&
           std::all_of(
               bytes.begin(), bytes.begin() + size,
               [](const char value) { return value != '\0'; }) &&
           std::all_of(
               bytes.begin() + size, bytes.end(), [](const char value) { return value == '\0'; });
  }

  /// Borrow validated text or return empty for an invalid representation.
  [[nodiscard]] constexpr std::string_view view() const noexcept {
    return valid() ? std::string_view{bytes.data(), size} : std::string_view{};
  }

  /// Compare recorded length and all storage bytes.
  constexpr bool operator==(const BoundedText&) const noexcept = default;
};

/// Display label paired with the file matching expression.
struct FileDialogFilter final {
  /// User-facing description shown in the picker.
  BoundedText<kFileDialogTextCapacity> name{};
  /// Space-separated filename patterns matched against each entry basename.
  BoundedText<kFileDialogTextCapacity> pattern{};
  /// Compare both label and matching rules.
  constexpr bool operator==(const FileDialogFilter&) const noexcept = default;
};

/// Single service-owned declaration of picker policy referenced by stable field identity.
struct FileDialogDescriptor final {
  /// Reflected identifier supplied by browser requests.
  std::uint64_t stable_id = 0U;
  /// Settings path resolved internally for this field.
  BoundedText<kFileDialogTextCapacity> field_path{};
  /// Workflow scope permitted to use the declaration.
  mmltk::controller::contracts::reflection::ReflectedWorkflowPolicy workflows{};
  /// Select file opening, folder selection or save behavior.
  mmltk::controller::contracts::FileDialogMode mode =
      mmltk::controller::contracts::FileDialogMode::OpenFile;
  /// Default filename matching and label.
  mmltk::controller::services::FileDialogFilter filter{};
  /// Caption displayed while browsing this field.
  BoundedText<kFileDialogTextCapacity> title{};
  /// Permit a missing folder tree below a writable ancestor.
  bool allow_missing_folder = false;
  /// Artifact category requiring model selection after the picker returns.
  std::optional<mmltk::backend::models::catalog::ModelArtifactInputKind> model_input{};
  /// Settings path defining the active calibration input type.
  BoundedText<kFileDialogTextCapacity> calibration_source_path{};

  /// Return true when model selection owns applying the chosen path.
  [[nodiscard]] constexpr bool defer_apply() const noexcept { return model_input.has_value(); }

  /// Compare identity and all picker policy fields.
  constexpr bool operator==(const FileDialogDescriptor&) const noexcept = default;
};

/// Validated pairing of a request with its native picker policy.
struct ResolvedFileDialog final {
  /// Catalog entry selected by stable field identity.
  FileDialogDescriptor descriptor{};
  /// Original application target checked against that entry.
  FileDialogTarget target{};
  /// Compare resolved policy and destination together.
  constexpr bool operator==(const ResolvedFileDialog&) const noexcept = default;

private:
  /// Restrict creation to successful catalog resolution.
  explicit constexpr ResolvedFileDialog(FileDialogDescriptor value,
                                        FileDialogTarget requested) noexcept
      : descriptor(value), target(requested) {}
  friend class FileDialogCatalog;
};

/// Bounded lookup of file picker policies projected from settings declarations.
class FileDialogCatalog final {
public:
  /// Resolve a known field or return empty on mismatched target type, workflow or custom model
  /// compatibility.
  [[nodiscard]] std::optional<ResolvedFileDialog> resolve(
      mmltk::controller::services::FileDialogOpen request) const noexcept;

  /// Borrow the populated descriptor prefix for the catalog lifetime.
  [[nodiscard]] std::span<const FileDialogDescriptor> entries() const noexcept {
    return {entries_.data(), size_};
  }

private:
  /// Begin with empty storage before validated population.
  FileDialogCatalog() = default;
  /// Fixed storage retaining one policy per registered field.
  std::array<FileDialogDescriptor, kFileDialogCatalogCapacity> entries_{};
  /// Number of initialized entries available to callers.
  std::uint16_t size_ = 0U;
  /// Derive picker descriptions from reflected fields and model compatibility metadata.
  [[nodiscard]] static FileDialogCatalog Build();
  /// Reject an empty or oversized catalog, malformed metadata, duplicate stable IDs or repeated
  /// field paths.
  [[nodiscard]] static FileDialogCatalog Create(std::span<const FileDialogDescriptor> entries);
  friend const FileDialogCatalog& file_dialog_catalog();
};

/// Borrow the process-lifetime catalog built on first use.
[[nodiscard]] const FileDialogCatalog& file_dialog_catalog();
/// Construct a text update for direct settings fields or return empty for deferred or invalid
/// paths.
[[nodiscard]] std::optional<mmltk::controller::contracts::SettingsValueUpdate>
resolve_file_dialog_path(const ResolvedFileDialog& resolved, std::string_view path);
}  // namespace mmltk::controller::services
