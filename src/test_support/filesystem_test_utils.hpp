#pragma once
#include "common/io/file_memory.h"
#include <chrono>
#include <filesystem>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <istream>
#include <nlohmann/json.hpp>
#include <ostream>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
#include <sys/stat.h>

namespace mmltk::testsupport {
[[nodiscard]] std::uint64_t thread_rchar();

// Linked directory-publication suites can refuse one named lstat after the
// requested number of successful inspections. Other paths retain libc behavior.
class ScopedLstatRefusal final {
public:
  ScopedLstatRefusal(std::filesystem::path, std::size_t successful_inspections);
  ~ScopedLstatRefusal();
  ScopedLstatRefusal(const ScopedLstatRefusal&) = delete;
  ScopedLstatRefusal& operator=(const ScopedLstatRefusal&) = delete;

private:
  std::filesystem::path path_;
};

// Observe the next open of a named file without releasing the competing lease.
class FileOpenWatch final {
  static constexpr int kDefaultTimeoutMs = 30000;

public:
  explicit FileOpenWatch(const std::filesystem::path&);

  void Await(int timeout_ms = kDefaultTimeoutMs) const { static_cast<void>(Await({}, timeout_ms)); }

  // False means the worker settled first. Collect its result before asserting the open.
  [[nodiscard]] bool Await(std::stop_token settled, int timeout_ms = kDefaultTimeoutMs) const;

private:
  common::io::ScopedFd descriptor_;
};

struct FileLockProbe {
  mmltk::common::io::FileHandle descriptor;
  bool available;
};

// Retain the opened inode and any acquired lock until the caller retires the probe.
[[nodiscard]] mmltk::common::io::FileHandle open_test_directory(const std::filesystem::path& path);
[[nodiscard]] FileLockProbe probe_file_lock(const std::filesystem::path& path);
enum class LockRelease {
  AtStop,
  AfterSettlement
};
void cancel_at_file_lock(const std::filesystem::path&, std::function_ref<void(std::stop_token)>,
                         LockRelease, std::string_view, std::chrono::seconds);
// Root must already be canonical. Existing paths resolve through symlinks before containment is checked.
[[nodiscard]] std::optional<std::filesystem::path> canonical_fixture_path(
    const std::filesystem::path& root, const std::filesystem::path& path);
[[nodiscard]] std::filesystem::path make_temp_root(const char* name_prefix);
void write_text_file(const std::filesystem::path& path, std::string_view contents);
void write_text_file(const std::filesystem::path& path, std::string_view contents,
                     std::filesystem::perms permissions);
void write_private_text_file(const std::filesystem::path& path, std::string_view contents);
void write_text_file(const std::filesystem::path& path,
                     std::function_ref<void(std::ostream&)> write_contents);
void replace_with_identical_copy(const std::filesystem::path& path,
                                 const std::filesystem::path& replacement);
void write_binary_file(const std::filesystem::path& path, std::span<const std::uint8_t> contents);
[[nodiscard]] std::vector<std::uint8_t> read_binary_file(const std::filesystem::path& path);
[[nodiscard]] std::string read_text_file(const std::filesystem::path& path);
[[nodiscard]] nlohmann::json read_json_line(std::istream& input);
[[nodiscard]] struct stat file_status(const std::filesystem::path& path);

// Process-wide fixture state; only use in tests that own the working directory.
class ScopedWorkingDirectory final {
public:
  explicit ScopedWorkingDirectory(const std::filesystem::path& path);
  ~ScopedWorkingDirectory();
  ScopedWorkingDirectory(const ScopedWorkingDirectory&) = delete;
  ScopedWorkingDirectory& operator=(const ScopedWorkingDirectory&) = delete;

private:
  std::filesystem::path previous_;
};

void make_executable(const std::filesystem::path& path,
                     std::filesystem::perms permissions = std::filesystem::perms::owner_exec,
                     std::filesystem::perm_options options = std::filesystem::perm_options::add);
void write_executable_file(const std::filesystem::path& path, std::string_view contents);
void write_executable_file(const std::filesystem::path& path,
                           std::function_ref<void(std::ostream&)> write_contents);

class ScopedTempDir {
public:
  explicit ScopedTempDir(const char* name_prefix);
  ~ScopedTempDir();
  [[nodiscard]] const std::filesystem::path& path() const noexcept;

  [[nodiscard]] std::filesystem::path operator/(const std::filesystem::path& child) const& {
    return path_ / child;
  }

  std::filesystem::path operator/(const std::filesystem::path&) const&& = delete;

private:
  std::filesystem::path path_;
};
}  // namespace mmltk::testsupport
