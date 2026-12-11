#pragma once
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include "src/common/io/scoped_fd.h"
#include "src/controller/services/file_dialog/file_dialog_types.h"
namespace mmltk::controller::services {
// A worker-owned view of the launch directory. Display paths use the mounted
// host's spelling; selected products always use the canonical runtime path.
class FileDialogDirectory final {
public:
 explicit FileDialogDirectory(const std::filesystem::path& launch);
 // Convert between published locations and runtime spellings without touching the filesystem.
 [[nodiscard]] static std::filesystem::path DisplayLocation(const std::filesystem::path& root, const std::filesystem::path& directory);
 [[nodiscard]] static std::filesystem::path RuntimePath(const std::filesystem::path& root, const std::filesystem::path& location, const std::filesystem::path& spelling);
 [[nodiscard]] std::string root() const;
 void List(FileDialogPage&, std::string_view location, std::string_view patterns, FileDialogAction direction, std::stop_token) const;
 void Create(const FileDialogPage&, std::string_view name) const;
 [[nodiscard]] std::filesystem::path Select(const FileDialogPage&, std::string_view path, bool allow_missing_folder, bool& needs_confirmation) const;

private:
 std::filesystem::path root_;
 common::io::ScopedFd root_descriptor_;
 [[nodiscard]] common::io::ScopedFd OpenScoped(const std::filesystem::path& path, int flags, bool permit_absent = false) const;
 [[nodiscard]] std::filesystem::path Resolve(std::string_view location, std::string_view spelling) const;
};
}  // namespace mmltk::controller::services
