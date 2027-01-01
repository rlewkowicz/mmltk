#pragma once
#include <filesystem>
#include <cstdint>
#include "scoped_fd.h"
#include <utility>
#include <string_view>

namespace mmltk::common::io {
/// Filesystem identity used to distinguish the staged object from a replacement at the same name.
struct StagedNode {
  /// Mount identifier used to distinguish the same inode reached through different mounts.
  std::uint64_t mount{};
  /// Inode number observed on the captured mount.
  std::uint64_t inode{};
  /// File type bits with zero denoting an unavailable identity.
  unsigned type{};
  /// Inspect a borrowed descriptor, returning an empty identity if any required stat field is
  /// unavailable.
  [[nodiscard]] static StagedNode capture(int descriptor) noexcept;
  /// Compare the named child without following its final link, returning false for missing metadata
  /// or mismatched identity.
  [[nodiscard]] bool matches(int parent, const char* name) const noexcept;
};

/// Require the open descriptor and named entry to identify the same mount, inode and type.
[[nodiscard]] bool same_staged_node(int descriptor, int parent, const char* name) noexcept;

/// Own an adjacent temporary directory and retire it only while its pathname identifies the
/// retained object.
class StagingDirectory {
public:
  /// Create and pin a temporary sibling using the supplied prefix, destination filename and suffix
  /// ending in six X characters.
  StagingDirectory(const std::filesystem::path& destination, const std::string_view name_prefix,
                   const std::string_view name_suffix, const char* failure_action);
  /// Attempt to remove only an unpublished, unchanged staging tree and suppress cleanup errors.
  ~StagingDirectory();
  /// Keep cleanup responsibility unique to the creating directory owner.
  StagingDirectory(const StagingDirectory&) = delete;
  /// Prevent assignment from orphaning a pending staging tree.
  StagingDirectory& operator=(const StagingDirectory&) = delete;
  /// Require the directory owner to remain in place until publication or rollback.
  StagingDirectory(StagingDirectory&&) = delete;
  /// Disallow replacing an active cleanup obligation by move assignment.
  StagingDirectory& operator=(StagingDirectory&&) = delete;
  /// Borrow the generated sibling path for the lifetime of this owner.
  [[nodiscard]] const std::filesystem::path& path() const noexcept;
  /// Check whether the staging name still identifies the pinned directory without following a
  /// replacement link.
  [[nodiscard]] bool unchanged() const noexcept;

  /// After atomic exchange, take the old destination's descriptor so destruction can safely retire
  /// it at the staging path.
  void retire_exchange(ScopedFd prior) noexcept { node_ = std::move(prior); }

  /// Disable automatic cleanup once the caller has committed the staged tree.
  void published() noexcept;

private:
  /// Generated entry used for writes and identity-checked removal.
  std::filesystem::path path_;
  /// Pin the original directory or the prior generation selected for retirement.
  ScopedFd node_;
  /// Suppress destructor cleanup after a successful publication handoff.
  bool published_ = false;
};
}  // namespace mmltk::common::io
