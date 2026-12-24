#pragma once
#include <filesystem>
#include <cstdint>
#include "src/common/io/scoped_fd.h"
#include <utility>
#include <string_view>
namespace mmltk::common::io {
struct StagedNode {
 std::uint64_t mount{}, inode{};
 unsigned type{};
 [[nodiscard]] static StagedNode capture(int descriptor) noexcept;
 [[nodiscard]] bool matches(int parent, const char* name) const noexcept;
};
[[nodiscard]] bool same_staged_node(int descriptor, int parent, const char* name) noexcept;
// Owns a uniquely named staging directory created beside `destination`, and removes the tree again on
// destruction unless the caller marked it published(). `name_prefix` and `name_suffix` wrap the
// destination file name to build the mkdtemp template, so the suffix must end in "XXXXXX".
class StagingDirectory {
public:
 StagingDirectory(const std::filesystem::path& destination, const std::string_view name_prefix, const std::string_view name_suffix, const char* failure_action);
 ~StagingDirectory();
 StagingDirectory(const StagingDirectory&) = delete;
 StagingDirectory& operator=(const StagingDirectory&) = delete;
 StagingDirectory(StagingDirectory&&) = delete;
 StagingDirectory& operator=(StagingDirectory&&) = delete;
 [[nodiscard]] const std::filesystem::path& path() const noexcept;
 [[nodiscard]] bool unchanged() const noexcept;
 void retire_exchange(ScopedFd prior) noexcept { node_ = std::move(prior); }
 void published() noexcept;

private:
 std::filesystem::path path_;
 ScopedFd node_;
 bool published_ = false;
};
}  // namespace mmltk::common::io
