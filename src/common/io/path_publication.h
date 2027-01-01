#pragma once
#include <filesystem>
#include <fcntl.h>
#include <system_error>

namespace mmltk::common::io {
/// Describe a committed publication separately from any failure to retire the previous generation.
struct PathPublicationResult final {
  /// True when the destination was occupied and exchanged with staging.
  bool replaced = false;
  /// Failure removing the old generation after commit, with the new destination still valid.
  std::error_code cleanup_error{};
};

/// Publish on one filesystem, refusing an occupied destination unless overwrite is enabled. Return
/// true for an exchange that leaves the old destination at staging. A borrowed directory requires
/// leaf names. Failed parent sync triggers rollback or termination if restoration fails.
[[nodiscard]] bool commit_staged_path_atomically(const std::filesystem::path& staging,
                                                 const std::filesystem::path& destination,
                                                 bool overwrite, int directory = AT_FDCWD);
/// Publish with replacement enabled by default, then attempt to remove an exchanged generation
/// without following links and report cleanup failure separately.
PathPublicationResult publish_staged_path_atomically(const std::filesystem::path& staging,
                                                     const std::filesystem::path& destination,
                                                     bool overwrite = true);
}  // namespace mmltk::common::io
