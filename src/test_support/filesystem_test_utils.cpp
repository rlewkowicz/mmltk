#include <mutex>
#include "filesystem_test_utils.hpp"
#include "async/async_test_utils.hpp"
#include <future>
#include <optional>
#include <cerrno>
#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <utility>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <unistd.h>
#include "common/concurrency/event_cancellation.h"
#include "common/io/poll.h"
#include "common/io/file_memory.h"

namespace {
std::mutex lstat_mutex;
const std::filesystem::path* lstat_path{};
std::size_t lstat_allowed{};
}  // namespace

extern "C" int __wrap_lstat(const char* path, struct stat* result) {
  {
    const std::lock_guard lock(lstat_mutex);
    if (lstat_path && lstat_path->native() == path) {
      if (lstat_allowed == 0) {
        lstat_path = nullptr;
        errno = EACCES;
        return -1;
      }
      --lstat_allowed;
    }
  }
  return ::fstatat(AT_FDCWD, path, result, AT_SYMLINK_NOFOLLOW);
}

namespace mmltk::testsupport {
std::uint64_t thread_rchar() {
  std::ifstream io("/proc/thread-self/io");
  std::string field;
  std::uint64_t bytes{};
  REQUIRE(static_cast<bool>(io >> field >> bytes));
  REQUIRE(field == "rchar:");
  return bytes;
}

ScopedLstatRefusal::ScopedLstatRefusal(std::filesystem::path path, std::size_t successful)
    : path_(std::move(path)) {
  const std::lock_guard lock(lstat_mutex);
  if (lstat_path)
    throw std::logic_error("another directory verification fault is active");
  lstat_path = &path_;
  lstat_allowed = successful;
}

ScopedLstatRefusal::~ScopedLstatRefusal() {
  const std::lock_guard lock(lstat_mutex);
  if (lstat_path == &path_)
    lstat_path = nullptr;
}

mmltk::common::io::FileHandle open_test_directory(const std::filesystem::path& path) {
  mmltk::common::io::FileHandle directory(::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  REQUIRE(directory.get() >= 0);
  return directory;
}

FileOpenWatch::FileOpenWatch(const std::filesystem::path& path)
    : descriptor_(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK)) {
  REQUIRE(descriptor_.get() >= 0);
  REQUIRE(::inotify_add_watch(descriptor_.get(), path.c_str(), IN_OPEN) >= 0);
}

bool FileOpenWatch::Await(std::stop_token settled, int timeout_ms) const {
  using Cancellation = common::concurrency::EventCancellationSource<FileOpenWatch, false>;
  std::optional<common::concurrency::ScopedEventCancellation<Cancellation>> wake;
  if (settled.stop_possible())
    wake.emplace(settled);
  pollfd events[]{{descriptor_.get(), POLLIN, 0},
                  {wake ? wake->token().descriptor() : -1, POLLIN, 0}};
  REQUIRE(common::io::poll_descriptors(events, timeout_ms) > 0);
  if ((events[1].revents & POLLIN) != 0)
    return false;
  REQUIRE((events[0].revents & POLLIN) != 0);
  inotify_event opened{};
  REQUIRE(::read(descriptor_.get(), &opened, sizeof(opened)) ==
          static_cast<ssize_t>(sizeof(opened)));
  REQUIRE((opened.mask & IN_OPEN) != 0);
  return true;
}

FileLockProbe probe_file_lock(const std::filesystem::path& path) {
  mmltk::common::io::FileHandle descriptor(::open(path.c_str(), O_RDWR | O_CLOEXEC));
  if (descriptor.get() < 0)
    throw mmltk::common::io::errno_error("cannot open file lock probe", path.string());
  const bool available = ::flock(descriptor.get(), LOCK_EX | LOCK_NB) == 0;
  if (!available && errno != EWOULDBLOCK && errno != EAGAIN)
    throw mmltk::common::io::errno_error("cannot probe file lock", path.string());
  return {std::move(descriptor), available};
}

void cancel_at_file_lock(const std::filesystem::path& path,
                         std::function_ref<void(std::stop_token)> operation, LockRelease release,
                         std::string_view context, std::chrono::seconds timeout) {
  auto held = probe_file_lock(path);
  REQUIRE(held.available);
  const FileOpenWatch opened(path);
  std::stop_source stop;
  auto pending = launch_async([&] { operation(stop.get_token()); });
  // On failure the competing lease must be released before the future joins.
  const ScopedTestCleanup settle([&] {
    stop.request_stop();
    held.descriptor = {};
  });
  opened.Await(120000);
  stop.request_stop();
  if (release == LockRelease::AtStop)
    held.descriptor = {};
  await_test_future(pending, context, timeout);
}

std::optional<std::filesystem::path> canonical_fixture_path(const std::filesystem::path& root,
                                                            const std::filesystem::path& path) {
  auto absolute = std::filesystem::canonical(path.is_absolute() ? path : root / path);
  const auto relative = absolute.lexically_relative(root);
  if (relative.empty() || *relative.begin() == "..")
    return std::nullopt;
  return absolute;
}

std::filesystem::path make_temp_root(const char* const name_prefix) {
  std::string pattern =
      (std::filesystem::temp_directory_path() / (std::string{name_prefix} + ".XXXXXX")).string();
  const char* const created = ::mkdtemp(pattern.data());
  if (created == nullptr)
    throw std::runtime_error(std::string{"mkdtemp failed: "} + std::strerror(errno));
  return std::filesystem::path{created};
}

void write_text_file(const std::filesystem::path& path, const std::string_view contents) {
  write_text_file(path, [&](std::ostream& stream) { stream << contents; });
}

void write_text_file(const std::filesystem::path& path, std::string_view contents,
                     std::filesystem::perms permissions) {
  write_text_file(path, contents);
  std::filesystem::permissions(path, permissions);
}

void write_private_text_file(const std::filesystem::path& path, std::string_view contents) {
  auto file = mmltk::common::io::FileHandle::create_output(path.string(), contents.size());
  file.pwrite_all(contents.data(), contents.size(), 0);
}

void write_text_file(const std::filesystem::path& path,
                     const std::function_ref<void(std::ostream&)> write_contents) {
  if (path.has_parent_path())
    std::filesystem::create_directories(path.parent_path());
  std::ofstream stream{path, std::ios::binary | std::ios::trunc};
  if (!stream.is_open())
    throw std::runtime_error("failed to write file: " + path.string());
  write_contents(stream);
  stream.close();
  if (!stream)
    throw std::runtime_error("failed to finish writing file: " + path.string());
}

void replace_with_identical_copy(const std::filesystem::path& path,
                                 const std::filesystem::path& replacement) {
  std::filesystem::copy_file(path, replacement);
  std::filesystem::rename(replacement, path);
}

void write_binary_file(const std::filesystem::path& path,
                       const std::span<const std::uint8_t> contents) {
  write_text_file(path, [&](std::ostream& stream) {
    if (!contents.empty())
      stream.write(reinterpret_cast<const char*>(contents.data()),
                   static_cast<std::streamsize>(contents.size()));
  });
}

namespace {
template <class Storage>
Storage read_file(const std::filesystem::path& path) {
  const auto file = mmltk::common::io::FileHandle::open_readonly(path.string());
  Storage bytes(file.size(), typename Storage::value_type{});
  file.pread_all(bytes.data(), bytes.size(), 0);
  return bytes;
}
}  // namespace

std::vector<std::uint8_t> read_binary_file(const std::filesystem::path& path) {
  return read_file<std::vector<std::uint8_t>>(path);
}

std::string read_text_file(const std::filesystem::path& path) {
  return read_file<std::string>(path);
}

nlohmann::json read_json_line(std::istream& input) {
  std::string line;
  REQUIRE(static_cast<bool>(std::getline(input, line)));
  return nlohmann::json::parse(line);
}

struct stat file_status(const std::filesystem::path& path) {
  struct stat status{};
  REQUIRE(::stat(path.c_str(), &status) == 0);
  return status;
}

ScopedWorkingDirectory::ScopedWorkingDirectory(const std::filesystem::path& path)
    : previous_(std::filesystem::current_path()) {
  std::filesystem::create_directories(path);
  std::filesystem::current_path(path);
}

ScopedWorkingDirectory::~ScopedWorkingDirectory() {
  std::filesystem::current_path(previous_);
}

void make_executable(const std::filesystem::path& path, const std::filesystem::perms permissions,
                     const std::filesystem::perm_options options) {
  std::filesystem::permissions(path, permissions, options);
}

void write_executable_file(const std::filesystem::path& path, const std::string_view contents) {
  write_text_file(path, contents);
  make_executable(path);
}

void write_executable_file(const std::filesystem::path& path,
                           const std::function_ref<void(std::ostream&)> write_contents) {
  write_text_file(path, write_contents);
  make_executable(path);
}

ScopedTempDir::ScopedTempDir(const char* const name_prefix) : path_(make_temp_root(name_prefix)) {
}

ScopedTempDir::~ScopedTempDir() {
  if (!path_.empty())
    mmltk::common::io::remove_path_recursively_best_effort(path_);
}

const std::filesystem::path& ScopedTempDir::path() const noexcept {
  return path_;
}
}  // namespace mmltk::testsupport
