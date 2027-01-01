#include "staging_directory.h"
#include <cstdlib>
#include <sys/stat.h>
#include <fcntl.h>
#include <string>
#include <vector>
#include "file_memory.h"

namespace mmltk::common::io {
namespace {
/// Require inode number, mount identity and file type for staging ownership checks.
constexpr unsigned node_mask = STATX_INO | STATX_MNT_ID | STATX_TYPE;
}  // namespace

StagedNode StagedNode::capture(int descriptor) noexcept {
  struct statx owned{};
  if (descriptor < 0 || ::statx(descriptor, "", AT_EMPTY_PATH, node_mask, &owned) ||
      (owned.stx_mask & node_mask) != node_mask)
    return {};
  return {owned.stx_mnt_id, owned.stx_ino, static_cast<unsigned>(owned.stx_mode & S_IFMT)};
}

bool StagedNode::matches(int parent, const char* name) const noexcept {
  struct statx named{};
  return type && !::statx(parent, name, AT_SYMLINK_NOFOLLOW, node_mask, &named) &&
         (named.stx_mask & node_mask) == node_mask && inode == named.stx_ino &&
         mount == named.stx_mnt_id && type == static_cast<unsigned>(named.stx_mode & S_IFMT);
}

bool same_staged_node(int descriptor, int parent, const char* name) noexcept {
  return StagedNode::capture(descriptor).matches(parent, name);
}

bool StagingDirectory::unchanged() const noexcept {
  return same_staged_node(node_.get(), AT_FDCWD, path_.c_str());
}

StagingDirectory::StagingDirectory(const std::filesystem::path& destination,
                                   const std::string_view prefix, const std::string_view suffix,
                                   const char* const failure_action) {
  const std::filesystem::path parent = mmltk::common::io::ensure_parent_directory(destination);
  const std::string pattern =
      (parent / (std::string(prefix) + destination.filename().string() + std::string(suffix)))
          .string();
  std::vector<char> writable(pattern.begin(), pattern.end());
  writable.push_back('\0');
  if (::mkdtemp(writable.data()) == nullptr)
    throw errno_error(failure_action, pattern);
  path_ = writable.data();
  node_.reset(::open(path_.c_str(), O_DIRECTORY | O_PATH | O_NOFOLLOW | O_CLOEXEC));
  if (node_.get() < 0)
    throw errno_error("pin staging directory", pattern);
}

StagingDirectory::~StagingDirectory() {
  if (!published_ && unchanged()) {
    std::error_code ignored;
    static_cast<void>(remove_tree_no_follow(path_, ignored));
  }
}

const std::filesystem::path& StagingDirectory::path() const noexcept {
  return path_;
}

void StagingDirectory::published() noexcept {
  published_ = true;
}
}  // namespace mmltk::common::io
