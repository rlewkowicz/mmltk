#include "path_publication.h"
#include <fcntl.h>
#include <linux/fs.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <cerrno>
#include <exception>
#include <stdexcept>
#include "file_memory.h"

namespace mmltk::common::io {
bool commit_staged_path_atomically(const std::filesystem::path& staging,
                                   const std::filesystem::path& destination, const bool overwrite,
                                   int directory) {
  if (directory != AT_FDCWD) {
    for (const auto* name : {&staging, &destination})
      if (name->empty() || name->has_parent_path() || *name == "." || *name == ".." ||
          name->native().contains('\0'))
        throw std::invalid_argument("directory-bound publication requires leaf names");
  }
  // Inspect and commit absence in one syscall, including when replacement is
  // allowed: a racing occupant must participate in exchange and rollback.
  const bool moved = ::syscall(SYS_renameat2, directory, staging.c_str(), directory,
                               destination.c_str(), RENAME_NOREPLACE) == 0;
  if (!moved) {
    if (errno != EEXIST)
      throw errno_error("atomic no-replace publication failed", destination.string());
    if (!overwrite)
      throw std::runtime_error("publication destination already exists: " + destination.string());
    if (::syscall(SYS_renameat2, directory, staging.c_str(), directory, destination.c_str(),
                  RENAME_EXCHANGE) != 0)
      throw errno_error("atomic path exchange failed", destination.string());
  }
  try {
    if (directory == AT_FDCWD)
      sync_parent_directory(destination);
    else if (::fsync(directory))
      throw errno_error("fsync parent directory failed", destination.string());
  } catch (...) {
    const auto flags = moved ? RENAME_NOREPLACE : RENAME_EXCHANGE;
    if (::syscall(SYS_renameat2, directory, destination.c_str(), directory, staging.c_str(),
                  flags) != 0)
      std::terminate();
    throw;
  }
  return !moved;
}

PathPublicationResult publish_staged_path_atomically(const std::filesystem::path& staging,
                                                     const std::filesystem::path& destination,
                                                     const bool overwrite) {
  PathPublicationResult result{.replaced =
                                   commit_staged_path_atomically(staging, destination, overwrite)};
  if (result.replaced)
    (void)remove_tree_no_follow(staging, result.cleanup_error);
  return result;
}
}  // namespace mmltk::common::io
