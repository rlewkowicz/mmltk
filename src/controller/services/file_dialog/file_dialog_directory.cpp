#include "file_dialog_directory.h"
#include "pch_std.h"
#include "backend/data/compiled/compiled_object_manifest.h"
#include "backend/data/compiled/compiled_file_utils.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "pch_linux.h"
#include <fnmatch.h>
#include <linux/openat2.h>
#include "common/io/scoped_fd.h"
#include "common/types/utf8.h"

namespace mmltk::controller::services {
/// Filesystem paths used for runtime and host display conversion.
namespace fs = std::filesystem;

bool FileDialogDirectory::PathFits(std::string_view path) noexcept {
  return path.size() < kFileDialogPathStorageCapacity && !path.contains('\0');
}

namespace {
/// Test lexical containment by path components including the root itself.
bool within(const fs::path& root, const fs::path& path) {
  const auto relative = path.lexically_relative(root);
  return !relative.empty() && !relative.is_absolute() && *relative.begin() != "..";
}

/// Require nonempty bounded UTF-8 path text without embedded nulls.
void check_path(const std::string_view path) {
  if (path.empty() || !FileDialogDirectory::PathFits(path) || !common::types::valid_utf8(path))
    throw std::runtime_error("Enter a valid path within the file picker limit.");
}

/// Check effective access on an open descriptor and throw on denial.
void require_access(const int descriptor, const int mode) {
  if (::faccessat(descriptor, "", mode, AT_EMPTY_PATH | AT_EACCESS) != 0)
    throw std::system_error(errno, std::generic_category(), "Cannot access this location");
}

/// Sort directories before files and compare names within each group.
bool precedes(const FileDialogEntry& left, const FileDialogEntry& right) {
  return left.directory != right.directory ? left.directory : left.name < right.name;
}

/// Return the process-local descriptor link used to verify the opened path.
fs::path descriptor_path(const common::io::ScopedFd& descriptor) {
  return fs::path{"/proc/self/fd"} / std::to_string(descriptor.get());
}
}  // namespace

common::io::ScopedFd FileDialogDirectory::OpenScoped(const fs::path& path, const int flags,
                                                     const bool permit_absent) const {
  const open_how how{.flags = static_cast<decltype(open_how::flags)>(flags | O_CLOEXEC),
                     .mode = 0,
                     .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS};
  common::io::ScopedFd fd{
    static_cast<int>(::syscall(SYS_openat2, root_descriptor_.get(),
                               path.lexically_relative(root_).c_str(), &how, sizeof(how)))};
  if (fd.get() < 0) {
    if (permit_absent && errno == ENOENT)
      return fd;
    throw std::system_error(errno, std::generic_category(), "Cannot open this location");
  }
  // Settings and downstream workflows use ordinary paths. A renamed or unlinked object can no longer supply that path.
  if (fs::read_symlink(descriptor_path(fd)) != path)
    throw std::runtime_error("The location changed. Choose it again.");
  return fd;
}

FileDialogDirectory::FileDialogDirectory(const fs::path& launch)
    : root_(fs::canonical(launch)),
      root_descriptor_(::open(root_.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) {
  check_path(root_.native());
  if (root_descriptor_.get() < 0)
    throw std::runtime_error("The file picker's launch directory is unavailable.");
}

fs::path FileDialogDirectory::DisplayLocation(const fs::path& root, const fs::path& directory) {
  if (!within("/host", root))
    return directory;
  const auto host = (fs::path{"/"} / directory.lexically_relative("/host")).lexically_normal();
  // Explicit runtime locations take precedence on input. Keep that spelling in the colliding host subtree.
  return within(root, host) ? directory : host;
}

fs::path FileDialogDirectory::RuntimePath(const fs::path& root, const fs::path& location,
                                          const fs::path& spelling) {
  const auto& absolute = spelling.is_absolute() ? spelling : location;
  fs::path result = absolute;
  if (within("/host", root) && !within(root, absolute)) {
    result = "/host";
    if (absolute.has_relative_path())
      result /= absolute.relative_path();
  }
  return spelling.is_absolute() ? result : result / spelling;
}

std::string FileDialogDirectory::root() const {
  return DisplayLocation(root_, root_).string();
}

std::string FileDialogDirectory::InitialLocation(const fs::path& checkout) const {
  // The wrapper supplies a runtime path. Never reinterpret an out-of-scope start as host input.
  if (!within(root_, checkout))
    return root();
  try {
    const auto directory = Resolve({}, checkout.native());
    const auto descriptor = OpenScoped(directory, O_PATH | O_DIRECTORY);
    require_access(descriptor.get(), R_OK | X_OK);
    return DisplayLocation(root_, directory).string();
  } catch (const std::runtime_error&) {
    return root();
  }
}

fs::path FileDialogDirectory::Resolve(const std::string_view location,
                                      const std::string_view spelling) const {
  check_path(spelling);
  auto path = fs::weakly_canonical(RuntimePath(root_, location, spelling));
  if (path != path.root_path() && path.filename().empty())
    path = path.parent_path();
  if (!within(root_, path))
    throw std::runtime_error("Choose a path inside the launch directory.");
  check_path(path.native());
  return path;
}

std::pair<fs::path, common::io::ScopedFd> FileDialogDirectory::OpenDirectory(
    std::string_view location, std::string_view spelling, std::string_view child) const {
  auto directory = Resolve(location, spelling);
  if (!child.empty())
    check_path((directory / child).native());
  auto descriptor = OpenScoped(directory, O_RDONLY | O_DIRECTORY);
  return {std::move(directory), std::move(descriptor)};
}

void FileDialogDirectory::List(FileDialogPage& page, const std::string_view location,
                               const std::string_view patterns, const FileDialogAction direction,
                               const std::stop_token stop) const {
  const auto [directory, descriptor] = OpenDirectory(page.location, location);
  const bool forward = direction == FileDialogAction::Next;
  const bool backward = direction == FileDialogAction::Previous;
  const bool refresh_page =
      direction == FileDialogAction::Refresh && page.previous && !page.entries.empty();
  bool earlier = false;
  const auto ordered = [backward](const auto& left, const auto& right) {
    return backward ? precedes(right, left) : precedes(left, right);
  };
  std::vector<FileDialogEntry> window;
  window.reserve(kFileDialogPageCapacity);
  bool more = false;
  std::vector<std::string> filters;
  for (auto part : patterns | std::views::split(' '))
    filters.emplace_back(part.begin(), part.end());
  for (const auto& item : fs::directory_iterator(descriptor_path(descriptor))) {
    if (stop.stop_requested())
      return;
    std::string name = item.path().filename().string();
    if (name.size() > kFileDialogNameCapacity || (!page.show_hidden && name.starts_with('.')) ||
        !common::types::valid_utf8(name))
      continue;
    std::error_code error;
    if (item.is_symlink(error)) {
      const auto target = fs::canonical(item.path(), error);
      if (error || !within(root_, target))
        continue;
    }
    const bool folder = item.is_directory(error);
    if (error)
      continue;
    if (!folder) {
      if (page.mode == contracts::FileDialogMode::OpenFolder || !item.is_regular_file(error))
        continue;
      if (!page.all_files && std::ranges::none_of(filters, [&](const auto& pattern) {
            return ::fnmatch(pattern.c_str(), name.c_str(), 0) == 0;
          }))
        continue;
    }
    FileDialogEntry entry{std::move(name), folder};
    if ((forward && !page.entries.empty() && !precedes(page.entries.back(), entry)) ||
        (refresh_page && precedes(entry, page.entries.front()))) {
      earlier = true;
      continue;
    }
    if (backward && !page.entries.empty() && !precedes(entry, page.entries.front()))
      continue;
    if (window.size() == kFileDialogPageCapacity) {
      more = true;
      if (!ordered(entry, window.front()))
        continue;
      std::ranges::pop_heap(window, ordered);
      window.pop_back();
    }
    window.push_back(std::move(entry));
    std::ranges::push_heap(window, ordered);
  }
  if (window.empty() && (forward || backward)) {
    if (forward)
      page.next = false;
    else
      page.previous = false;
    return;
  }
  if (window.empty() && refresh_page && earlier) {
    page.entries.clear();
    page.previous = false;
    List(page, location, patterns, FileDialogAction::Refresh, stop);
    return;
  }
  std::ranges::sort(window, precedes);
  page.previous = backward ? more : earlier;
  page.next = backward || more;
  page.entries = std::move(window);
  page.location = DisplayLocation(root_, directory).string();
}

void FileDialogDirectory::Create(const FileDialogPage& page, const std::string_view name) const {
  check_path(name);
  if (name == "." || name == ".." || name.contains('/') || name.size() > kFileDialogNameCapacity)
    throw std::runtime_error("Enter one folder name.");
  const auto [directory, descriptor] = OpenDirectory(page.location, ".", name);
  if (::mkdirat(descriptor.get(), std::string(name).c_str(), 0777) != 0)
    throw std::system_error(errno, std::generic_category(), "Cannot create the folder");
}

fs::path FileDialogDirectory::Select(const FileDialogPage& page, std::string_view path,
                                     const bool allow_missing_folder,
                                     bool& needs_confirmation) const {
  const auto selected = Resolve(page.location, path);
  needs_confirmation = false;
  const bool folder = page.mode == contracts::FileDialogMode::OpenFolder;
  const bool save = page.mode == contracts::FileDialogMode::SaveFile;
  const bool missing_tree = folder && allow_missing_folder;
  auto object = OpenScoped(selected, O_PATH, save || missing_tree);
  if (object.get() < 0) {
    auto missing = selected;
    while (missing != root_) {
      auto parent = missing.parent_path();
      object = OpenScoped(parent, O_PATH | O_DIRECTORY, missing_tree);
      if (object.get() >= 0) {
        require_access(object.get(), W_OK | X_OK);
        struct stat entry{};
        if (::fstatat(object.get(), missing.filename().c_str(), &entry, AT_SYMLINK_NOFOLLOW) == 0 ||
            errno != ENOENT)
          throw std::runtime_error("The destination is unavailable.");
        return selected;
      }
      missing = std::move(parent);
    }
    throw std::runtime_error("Choose an existing parent folder.");
  }
  struct stat status{};
  if (::fstat(object.get(), &status) != 0)
    throw std::system_error(errno, std::generic_category(), "Cannot inspect this location");
  if (folder ? !S_ISDIR(status.st_mode) : !S_ISREG(status.st_mode))
    throw std::runtime_error(folder ? "Choose an available folder." : "Choose an available file.");
  require_access(object.get(), folder ? R_OK | X_OK : save ? W_OK : R_OK);
  if (!folder && !save && selected.filename() == backend::data::tensor::coordinator_name) {
    const auto requested = RuntimePath(root_, page.location, path);
    const auto name = requested.filename();
    const auto named = fs::canonical(requested.parent_path()) / name;
    if (named.parent_path() == selected.parent_path() && named.extension() == ".bin" &&
        fs::is_symlink(named) && fs::read_symlink(named) == selected.filename()) {
      auto scoped = OpenScoped(selected, O_RDONLY | O_NONBLOCK);
      common::io::FileSnapshot::Read(object.get()).RequireUnchanged(scoped.get(), selected);
      if (backend::data::CompiledFile::is_tensor_split(named,
                                                       common::io::FileHandle(scoped.release()))) {
        check_path(named.native());
        return named;
      }
    }
  }
  needs_confirmation = save;
  return selected;
}
}  // namespace mmltk::controller::services
