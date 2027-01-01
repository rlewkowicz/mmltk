#pragma once
#include <filesystem>

/// Locate the checkout and installed support assets using process-local paths.
namespace mmltk::common::system::runtime_paths {
/// Use a nonempty MMLTK_REPO_ROOT or fall back to the current working directory.
[[nodiscard]] std::filesystem::path repository_root();
/// Read the running program's path through /proc/self/exe, growing storage as needed and throwing
/// on read failure.
[[nodiscard]] std::filesystem::path current_executable_path();
/// Treat the parent of the executable's containing directory as the installation prefix.
[[nodiscard]] std::filesystem::path install_prefix();
/// Return the share/mmltk directory below the inferred installation prefix.
[[nodiscard]] std::filesystem::path share_root();
/// Resolve a relative asset name under the installed Python directory without checking existence.
[[nodiscard]] std::filesystem::path python_asset_path(const char* filename);
}  // namespace mmltk::common::system::runtime_paths
