#pragma once
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include "src/backend/models/catalog/artifacts.h"
#include "src/controller/contracts/settings_commands.h"
#include "src/controller/contracts/workflows.h"
#include "src/controller/services/file_dialog/file_dialog_types.h"
namespace mmltk::controller::services {
inline constexpr std::size_t kFileDialogCatalogCapacity = 64U;
template <std::size_t Capacity>
struct BoundedText final {
 std::array<char, Capacity> bytes{};
 std::uint16_t size = 0U;
 [[nodiscard]] static constexpr BoundedText From(const std::string_view value) noexcept {
  BoundedText result{};
  if (value.empty() || value.size() >= result.bytes.size()) return result;
  std::copy_n(value.data(), value.size(), result.bytes.data());
  result.size = static_cast<std::uint16_t>(value.size());
  return result;
 }
 [[nodiscard]] constexpr bool valid() const noexcept {
  return size != 0U && size < bytes.size() && bytes[size] == '\0' && std::all_of(bytes.begin(), bytes.begin() + size, [](const char value) { return value != '\0'; }) &&
         std::all_of(bytes.begin() + size, bytes.end(), [](const char value) { return value == '\0'; });
 }
 [[nodiscard]] constexpr std::string_view view() const noexcept { return valid() ? std::string_view{bytes.data(), size} : std::string_view{}; }
 constexpr bool operator==(const BoundedText&) const noexcept = default;
};
struct FileDialogFilter final {
 BoundedText<kFileDialogTextCapacity> name{};
 BoundedText<kFileDialogTextCapacity> pattern{};
 constexpr bool operator==(const FileDialogFilter&) const noexcept = default;
};
// The service retains each declaration-derived entry once. Browser requests
// carry only the declaration's stable reflected field identity.
struct FileDialogDescriptor final {
 std::uint64_t stable_id = 0U;
 BoundedText<kFileDialogTextCapacity> field_path{};
 mmltk::controller::contracts::reflection::ReflectedWorkflowPolicy workflows{};
 mmltk::controller::contracts::FileDialogMode mode = mmltk::controller::contracts::FileDialogMode::OpenFile;
 mmltk::controller::services::FileDialogFilter filter{};
 BoundedText<kFileDialogTextCapacity> title{};
 bool allow_missing_folder = false;
 std::optional<mmltk::backend::models::catalog::ModelArtifactInputKind> model_input{};
 BoundedText<kFileDialogTextCapacity> calibration_source_path{};
 [[nodiscard]] constexpr bool defer_apply() const noexcept { return model_input.has_value(); }
 constexpr bool operator==(const FileDialogDescriptor&) const noexcept = default;
};
struct ResolvedFileDialog final {
 FileDialogDescriptor descriptor{};
 FileDialogTarget target{};
 constexpr bool operator==(const ResolvedFileDialog&) const noexcept = default;

private:
 explicit constexpr ResolvedFileDialog(FileDialogDescriptor value, FileDialogTarget requested) noexcept : descriptor(value), target(requested) {}
 friend class FileDialogCatalog;
};
class FileDialogCatalog final {
public:
 [[nodiscard]] std::optional<ResolvedFileDialog> resolve(mmltk::controller::services::FileDialogOpen request) const noexcept;
 [[nodiscard]] std::span<const FileDialogDescriptor> entries() const noexcept { return {entries_.data(), size_}; }

private:
 FileDialogCatalog() = default;
 std::array<FileDialogDescriptor, kFileDialogCatalogCapacity> entries_{};
 std::uint16_t size_ = 0U;
 [[nodiscard]] static FileDialogCatalog Build();
 [[nodiscard]] static FileDialogCatalog Create(std::span<const FileDialogDescriptor> entries);
 friend const FileDialogCatalog& file_dialog_catalog();
};
[[nodiscard]] const FileDialogCatalog& file_dialog_catalog();
[[nodiscard]] std::optional<mmltk::controller::contracts::SettingsValueUpdate> resolve_file_dialog_path(std::uint64_t stable_field_id, std::string_view path);
}  // namespace mmltk::controller::services
