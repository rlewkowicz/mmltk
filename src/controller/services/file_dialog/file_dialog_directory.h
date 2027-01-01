#pragma once
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include "common/io/scoped_fd.h"
#include "file_dialog_types.h"

namespace mmltk::controller::services {
/// Worker-owned launch-directory view displaying host spellings and returning validated runtime
/// paths.
class FileDialogDirectory final {
public:
  /// Canonicalize and open the launch root for scoped access, throwing on invalid or unavailable
  /// directories.
  explicit FileDialogDirectory(const std::filesystem::path& launch);
  /// Check byte capacity and absence of embedded nulls without filesystem access.
  [[nodiscard]] static bool PathFits(std::string_view path) noexcept;
  /// Translate a runtime directory for display while preserving ambiguous mounted spellings.
  [[nodiscard]] static std::filesystem::path DisplayLocation(
      const std::filesystem::path& root, const std::filesystem::path& directory);
  /// Map display or relative text to runtime spelling without accessing the filesystem.
  [[nodiscard]] static std::filesystem::path RuntimePath(const std::filesystem::path& root,
                                                         const std::filesystem::path& location,
                                                         const std::filesystem::path& spelling);
  /// Return the launch root using its display spelling.
  [[nodiscard]] std::string root() const;
  /// Use the readable, searchable runtime checkout when in scope and fall back to the launch root
  /// otherwise.
  [[nodiscard]] std::string InitialLocation(const std::filesystem::path& checkout) const;
  /// Populate a bounded sorted page respecting filters, navigation direction and cancellation.
  void List(FileDialogPage&, std::string_view location, std::string_view patterns,
            FileDialogAction direction, std::stop_token) const;
  /// Create one named child folder in the current directory, throwing on invalid names or
  /// filesystem failure.
  void Create(const FileDialogPage&, std::string_view name) const;
  /// Validate type and access, preserve verified tensor split aliases and flag existing save files
  /// for confirmation.
  [[nodiscard]] std::filesystem::path Select(const FileDialogPage&, std::string_view path,
                                             bool allow_missing_folder,
                                             bool& needs_confirmation) const;

private:
  /// Canonical runtime boundary for every selection.
  std::filesystem::path root_;
  /// Owned handle anchoring scoped opens below the launch root.
  common::io::ScopedFd root_descriptor_;
  /// Open beneath the retained root without following links, rejecting path changes and allowing
  /// missing objects only when requested.
  [[nodiscard]] common::io::ScopedFd OpenScoped(const std::filesystem::path& path, int flags,
                                                bool permit_absent = false) const;
  /// Resolve a directory and return its path with an owned descriptor.
  [[nodiscard]] std::pair<std::filesystem::path, common::io::ScopedFd> OpenDirectory(
      std::string_view location, std::string_view spelling, std::string_view child = {}) const;
  /// Canonicalize an input spelling and reject paths outside the launch directory.
  [[nodiscard]] std::filesystem::path Resolve(std::string_view location,
                                              std::string_view spelling) const;
};
}  // namespace mmltk::controller::services
