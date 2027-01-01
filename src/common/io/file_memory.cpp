#include "file_memory.h"
#include <fcntl.h>
#include <linux/falloc.h>
#include <sys/uio.h>
#include <array>
#include <algorithm>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <cstdlib>
#include <expected>
#include <mutex>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>
#include "common/math/checked_arithmetic.h"

namespace mmltk::common::io {
std::runtime_error errno_error(const char* action, const std::string& path) {
  const int error = errno;
  std::string message(action);
  if (!path.empty())
    message += ": " + path;
  message += ": ";
  message += std::strerror(error);
  return std::runtime_error(message);
}

std::filesystem::path ensure_parent_directory(const std::filesystem::path& path) {
  const auto parent = path.parent_path().empty() ? std::filesystem::path{"."} : path.parent_path();
  std::filesystem::create_directories(parent);
  return parent;
}

void sync_parent_directory(const std::filesystem::path& path) {
  const auto parent = path.parent_path().empty() ? std::filesystem::path{"."} : path.parent_path();
  const ScopedFd directory(::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (directory.get() < 0)
    throw errno_error("open parent directory failed", parent.string());
  if (::fsync(directory.get()) != 0)
    throw errno_error("fsync parent directory failed", parent.string());
}

std::filesystem::path resolved_file_entry(const std::filesystem::path& path) {
  if (path.empty())
    return {};
  auto absolute = std::filesystem::absolute(path);
  return std::filesystem::weakly_canonical(absolute.parent_path()) / absolute.filename();
}

namespace {
/// Identify one filesystem object by device number and inode, regardless of its name.
using FileIdentity = std::pair<dev_t, ino_t>;

/// Extract the device and inode from an existing stat result.
FileIdentity identity(const struct stat& info) {
  return {info.st_dev, info.st_ino};
}

/// Read the pinned object's identity or throw if descriptor inspection fails.
FileIdentity identity(int fd) {
  struct stat info{};
  if (::fstat(fd, &info) < 0)
    throw errno_error("inspect publication descriptor");
  return identity(info);
}

/// Reject publication if the named directory no longer resolves to the retained descriptor.
void require_directory(const std::filesystem::path& path, int fd) {
  struct stat info{};
  if (::stat(path.c_str(), &info) < 0 || identity(info) != identity(fd))
    throw std::runtime_error("publication directory changed: " + path.string());
}
}  // namespace

/// Share the pinned directory and lock identities across copies of a publication lock.
struct FilePublicationLock::State {
  /// Absolute spelling used to detect changes in how the caller's path resolves.
  std::filesystem::path request;
  /// Resolved parent plus the original lock filename, preserving a final symbolic link.
  std::filesystem::path name;
  /// Nearest existing parent observed before creating any missing directories.
  std::filesystem::path ancestor;
  /// Hold the initial ancestor open while descendants are resolved or created.
  ScopedFd anchor;
  /// Pin the complete parent directory once its creation walk succeeds.
  ScopedFd directory;
  /// Retain the regular lock inode so replacement remains detectable even between opens.
  ScopedFd pinned_lock;
  /// Pin an admitted symbolic link separately from its target.
  ScopedFd pinned_link;
  /// Control whether a preexisting symbolic link or multiple hard links are permitted.
  Links links;
  /// Serialize pin updates, directory creation and validation across shared owners.
  mutable std::mutex mutex;

  /// Resolve the request, retain the nearest existing directory and validate any existing lock
  /// without creating it.
  State(const std::filesystem::path& path, Links mode)
      : request(std::filesystem::absolute(path)),
        name(resolved_file_entry(request)),
        ancestor(name.parent_path()),
        links(mode) {
    while (!std::filesystem::exists(ancestor))
      ancestor = ancestor.parent_path();
    anchor.reset(::open(ancestor.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (anchor.get() < 0)
      throw errno_error("open publication ancestor", ancestor.string());
    Check(true);
  }

  /// Build a descriptor-relative parent path from the pinned directory or its ancestor and missing
  /// suffix.
  std::filesystem::path Directory() const {
    const bool ready = directory.get() >= 0;
    // The final component is a directory entry for O_DIRECTORY | O_NOFOLLOW
    // users, including StagingDirectory retirement. The descriptor pins its parent.
    const auto path = std::filesystem::path("/proc/self/fd") /
                      std::to_string(ready ? directory.get() : anchor.get()) / ".";
    return ready || ancestor == name.parent_path()
               ? path
               : path / name.parent_path().lexically_relative(ancestor);
  }

  /// Verify directory, link and regular file identities. Only initial observation may admit a
  /// symbolic link.
  void Check(bool observing = false) {
    if (resolved_file_entry(request) != name)
      throw std::runtime_error("publication lock selection changed: " + request.string());
    require_directory(ancestor, anchor.get());
    if (directory.get() >= 0)
      require_directory(name.parent_path(), directory.get());
    const auto entry = Directory() / name.filename();
    struct stat info{};
    if (::lstat(entry.c_str(), &info) < 0) {
      if (errno != ENOENT)
        throw errno_error("inspect publication lock", name.string());
      if (pinned_lock.get() >= 0)
        throw std::runtime_error("publication lock disappeared: " + name.string());
      return;
    }
    if (S_ISLNK(info.st_mode)) {
      if (links == Links::SingleEntry || (!observing && pinned_link.get() < 0))
        throw std::invalid_argument("unexpected publication lock symlink: " + name.string());
      if (pinned_link.get() < 0) {
        pinned_link.reset(::open(entry.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
        if (pinned_link.get() < 0)
          throw errno_error("pin publication lock symlink", name.string());
      }
      if (identity(info) != identity(pinned_link.get()) || ::stat(entry.c_str(), &info) < 0)
        throw std::runtime_error("publication lock symlink changed: " + name.string());
    } else if (pinned_link.get() >= 0)
      throw std::runtime_error("publication lock symlink replaced: " + name.string());
    if (!S_ISREG(info.st_mode) || (links == Links::SingleEntry && info.st_nlink != 1))
      throw std::invalid_argument("invalid regular publication lock: " + name.string());
    if (pinned_lock.get() < 0) {
      pinned_lock.reset(
          ::open(entry.c_str(), O_PATH | O_CLOEXEC | (pinned_link.get() < 0 ? O_NOFOLLOW : 0)));
      if (pinned_lock.get() < 0)
        throw errno_error("pin publication lock", name.string());
    }
    if (identity(info) != identity(pinned_lock.get()))
      throw std::runtime_error("publication lock changed: " + name.string());
  }

  /// Create missing parents relative to the anchor, refusing symlink traversal at each step and
  /// verifying the final directory.
  void OpenDirectory() {
    if (directory.get() >= 0)
      return;
    ScopedFd current(::fcntl(anchor.get(), F_DUPFD_CLOEXEC, 0));
    if (current.get() < 0)
      throw errno_error("retain publication ancestor", ancestor.string());
    for (const auto& part : name.parent_path().lexically_relative(ancestor)) {
      if (part == ".")
        continue;
      if (::mkdirat(current.get(), part.c_str(), 0777) < 0 && errno != EEXIST)
        throw errno_error("create publication directory", part.string());
      ScopedFd child(
          ::openat(current.get(), part.c_str(), O_DIRECTORY | O_PATH | O_CLOEXEC | O_NOFOLLOW));
      if (child.get() < 0)
        throw errno_error("open publication directory", part.string());
      current = std::move(child);
    }
    directory = std::move(current);
    require_directory(name.parent_path(), directory.get());
  }
};

FilePublicationLock::FilePublicationLock(const std::filesystem::path& path, Links links)
    : state_(std::make_shared<State>(path, links)) {
}

const std::filesystem::path& FilePublicationLock::path() const noexcept {
  return state_->name;
}

std::filesystem::path FilePublicationLock::anchored_directory() const {
  std::lock_guard guard(state_->mutex);
  return state_->Directory();
}

void FilePublicationLock::RequireUnchanged() const {
  std::lock_guard guard(state_->mutex);
  state_->Check();
}

ScopedFd FilePublicationLock::Open(bool create) const {
  auto& state = *state_;
  std::lock_guard guard(state.mutex);
  state.Check();
  if (create)
    state.OpenDirectory();
  const auto path = state.Directory() / state.name.filename();
  int flags = O_NONBLOCK | O_CLOEXEC | (state.pinned_link.get() < 0 ? O_NOFOLLOW : 0) |
              (create ? O_RDWR : O_RDONLY);
  if (create && state.pinned_lock.get() < 0)
    flags |= O_CREAT;
  ScopedFd file(::open(path.c_str(), flags, 0600));
  if (file.get() < 0) {
    if (!create && errno == ENOENT && state.pinned_lock.get() < 0)
      return {};
    throw errno_error("open publication lock", state.name.string());
  }
  state.Check();
  if (state.pinned_lock.get() < 0 || identity(file.get()) != identity(state.pinned_lock.get()))
    throw std::runtime_error("opened publication lock changed: " + state.name.string());
  return file;
}

FileHandle::FileHandle(const int fd) noexcept : fd_(fd) {
}

FileHandle FileHandle::open_nonblocking(const std::filesystem::path& path) {
  FileHandle file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
  if (file.get() < 0)
    throw std::system_error(errno, std::generic_category(), "opening " + path.string());
  return file;
}

FileHandle FileHandle::open_readonly(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    throw errno_error("open failed", path);
  return FileHandle(fd);
}

FileHandle FileHandle::create_output(const std::string& path, const std::size_t bytes) {
  const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_TRUNC, 0644);
  if (fd < 0)
    throw errno_error("open failed", path);
  FileHandle file(fd);
  file.preallocate(bytes);
  return file;
}

ExclusiveOutput::ExclusiveOutput(std::string path_template) noexcept
    : path_(std::move(path_template)), descriptor_(::mkostemp(path_.data(), O_CLOEXEC)) {
  if (descriptor_.get() < 0)
    error_ = errno;
}

ExclusiveOutput::~ExclusiveOutput() {
  descriptor_.reset();
  if (!error_ && !path_.empty())
    static_cast<void>(::unlink(path_.c_str()));
}

std::FILE* ExclusiveOutput::open_stream(const char* mode) noexcept {
  auto* const stream = ::fdopen(descriptor_.get(), mode);
  if (stream)
    static_cast<void>(release_descriptor());
  return stream;
}

FileHandle FileHandle::create_unique_output(std::string& path_template, const std::size_t bytes,
                                            const mode_t mode) {
  ExclusiveOutput output(path_template);
  if (output.error()) {
    errno = output.error();
    throw errno_error("mkostemp failed", path_template);
  }
  FileHandle file(output.release_descriptor());
  path_template.assign(output.path().c_str());
  if (mode != 0600 && ::fchmod(file.get(), mode) != 0)
    throw errno_error("fchmod failed", path_template);
  if (bytes != 0)
    file.preallocate(bytes);
  output.keep();
  return file;
}

int FileHandle::get() const noexcept {
  return fd_.get();
}

std::size_t FileHandle::size() const {
  struct stat status{};
  if (::fstat(get(), &status) != 0)
    throw errno_error("fstat failed");
  return mmltk::common::math::checked_cast<std::size_t>(status.st_size, "file size overflow");
}

void FileHandle::preallocate(const std::size_t bytes) const {
  const auto length = mmltk::common::math::checked_cast<off_t>(bytes, "file size overflow");
  int result;
  do {
    result = ::fallocate(get(), 0, 0, length);
  } while (result < 0 && errno == EINTR);
  if (result != 0)
    resize_sparse(bytes);
}

std::size_t FileHandle::Range::end() const {
  /// Use checked arithmetic to validate the exclusive end against both unsigned and native file
  /// offsets.
  using namespace mmltk::common::math;
  const auto last = checked_add(offset, bytes, "file extent overflow");
  (void)checked_cast<off_t>(last, "file extent overflow");
  return last;
}

std::vector<FileHandle::Range> FileHandle::normalize_ranges(std::span<const Range> input,
                                                            RangeCoverage coverage) {
  std::vector<Range> ranges;
  ranges.reserve(input.size());
  for (auto range : input) {
    auto end = range.end();
    if (!range.bytes)
      continue;
    if (coverage == RangeCoverage::CoverPages) {
      constexpr std::size_t page = 4096;
      range.offset = range.offset / page * page;
      end = mmltk::common::math::checked_add(end, page - 1, "file page extent overflow") / page *
            page;
      range.bytes = end - range.offset;
      (void)range.end();
    }
    ranges.push_back(range);
  }
  std::sort(ranges.begin(), ranges.end(),
            [](const Range& a, const Range& b) { return a.offset < b.offset; });
  std::size_t used = 0;
  for (const auto range : ranges) {
    if (used && range.offset <= ranges[used - 1].end()) {
      auto& previous = ranges[used - 1];
      previous.bytes = std::max(previous.end(), range.end()) - previous.offset;
    } else
      ranges[used++] = range;
  }
  ranges.resize(used);
  return ranges;
}

void FileHandle::resize_sparse(std::size_t bytes, std::uint64_t* syscalls,
                               concurrency::CancellationObservation cancellation) const {
  const auto length = mmltk::common::math::checked_cast<off_t>(bytes, "sparse file size overflow");
  int result;
  do {
    if (cancellation.requested())
      throw std::runtime_error("file resize cancelled");
    if (syscalls)
      ++*syscalls;
    result = ::ftruncate(get(), length);
  } while (result < 0 && errno == EINTR);
  if (result != 0)
    throw errno_error("sparse file resize failed");
}

void FileHandle::allocate_range(std::size_t offset, std::size_t bytes) const {
  const Range range{offset, bytes};
  allocate_ranges({&range, 1});
}

void FileHandle::allocate_ranges(std::span<const Range> ranges,
                                 concurrency::CancellationObservation cancellation,
                                 std::uint64_t* syscalls) const {
  for (const auto& range : ranges)
    (void)range.end();
  for (const auto& range : ranges) {
    if (!range.bytes)
      continue;
    int result;
    do {
      if (cancellation.requested())
        throw std::runtime_error("file allocation cancelled");
      if (syscalls)
        ++*syscalls;
      result =
          ::fallocate(get(), 0, static_cast<off_t>(range.offset), static_cast<off_t>(range.bytes));
    } while (result < 0 && errno == EINTR);
    if (result != 0)
      throw errno_error("file extent allocation failed");
  }
}

bool FileHandle::punch_holes(std::span<const Range> ranges,
                             concurrency::CancellationObservation cancellation,
                             std::uint64_t* syscalls, std::size_t* completed) const {
  if (completed)
    *completed = 0;
  for (const auto& range : ranges)
    (void)range.end();
  for (const auto& range : ranges) {
    if (!range.bytes) {
      if (completed)
        ++*completed;
      continue;
    }
    int result;
    do {
      if (cancellation.requested())
        throw std::runtime_error("file reclamation cancelled");
      if (syscalls)
        ++*syscalls;
      result = ::fallocate(get(), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                           static_cast<off_t>(range.offset), static_cast<off_t>(range.bytes));
    } while (result < 0 && errno == EINTR);
    if (!result) {
      if (completed)
        ++*completed;
      continue;
    }
    if (errno == EOPNOTSUPP || errno == ENOSYS)
      return false;
    throw errno_error("file extent reclaim failed");
  }
  return true;
}

void FileHandle::pwritev_all(std::span<const WriteSpan> sources, std::size_t offset,
                             std::uint64_t* syscalls,
                             concurrency::CancellationObservation cancellation) const {
  /// Check the combined vector length and file offsets before issuing positional writes.
  using namespace mmltk::common::math;
  std::size_t total = 0;
  for (const auto& source : sources)
    total = checked_add(total, source.bytes, "pwritev extent overflow");
  (void)checked_cast<off_t>(checked_add(offset, total, "pwritev extent overflow"),
                            "pwritev extent overflow");
  std::size_t index = 0, consumed = 0;
  while (index < sources.size()) {
    std::array<iovec, 16> vectors{};
    std::size_t count = 0, bytes = 0;
    for (auto i = index; i < sources.size() && count < vectors.size(); ++i) {
      const auto skip = i == index ? consumed : 0;
      if (skip == sources[i].bytes)
        continue;
      const auto amount = std::min(sources[i].bytes - skip, std::size_t{0x7ffff000} - bytes);
      if (!amount)
        break;
      vectors[count++] = {
        const_cast<std::byte*>(static_cast<const std::byte*>(sources[i].data) + skip), amount};
      bytes += amount;
    }
    if (!count)
      break;
    if (cancellation.requested())
      throw std::runtime_error("file write cancelled");
    if (syscalls)
      ++*syscalls;
    const auto result = ::pwritev(get(), vectors.data(), static_cast<int>(count),
                                  checked_cast<off_t>(offset, "pwritev offset overflow"));
    if (result < 0) {
      if (errno == EINTR)
        continue;
      throw errno_error("pwritev failed");
    }
    if (!result)
      throw std::runtime_error("zero progress during pwritev");
    auto completed = static_cast<std::size_t>(result);
    offset += completed;
    while (index < sources.size() && completed >= sources[index].bytes - consumed) {
      completed -= sources[index].bytes - consumed;
      ++index;
      consumed = 0;
    }
    consumed += completed;
  }
}

void FileHandle::pwrite_all(const void* source, const std::size_t bytes, const std::size_t offset,
                            std::uint64_t* syscalls,
                            concurrency::CancellationObservation cancellation) const {
  const WriteSpan span{source, bytes};
  pwritev_all({&span, 1}, offset, syscalls, cancellation);
}

void FileHandle::pread_all(void* destination, const std::size_t bytes, const std::size_t offset,
                           std::uint64_t* syscalls,
                           concurrency::CancellationObservation cancellation) const {
  /// Validate the complete read extent and each native read offset before conversion.
  using namespace mmltk::common::math;
  (void)checked_cast<off_t>(checked_add(offset, bytes, "pread extent overflow"),
                            "pread extent overflow");
  auto* data = static_cast<std::uint8_t*>(destination);
  for (std::size_t read = 0; read < bytes;) {
    if (cancellation.requested())
      throw std::runtime_error("file read cancelled");
    if (syscalls)
      ++*syscalls;
    const auto result = ::pread(get(), data + read, std::min(bytes - read, std::size_t{0x7ffff000}),
                                checked_cast<off_t>(offset + read, "pread offset overflow"));
    if (result < 0) {
      if (errno == EINTR)
        continue;
      throw errno_error("pread failed");
    }
    if (!result)
      throw std::runtime_error("unexpected EOF during pread");
    read += static_cast<std::size_t>(result);
  }
}

void FileHandle::advise(const std::size_t offset, const std::size_t bytes, const int advice) const {
  const auto begin =
      mmltk::common::math::checked_cast<off_t>(offset, "posix_fadvise offset overflow");
  const auto length =
      mmltk::common::math::checked_cast<off_t>(bytes, "posix_fadvise length overflow");
  const int result = ::posix_fadvise(get(), begin, length, advice);
  if (result != 0) {
    errno = result;
    throw errno_error("posix_fadvise failed");
  }
}

void FileHandle::sync_data() const {
  if (::fdatasync(get()) != 0)
    throw errno_error("fdatasync failed");
}

std::expected<ScopedFd, MemfdFailure> create_sized_memfd(const char* name,
                                                         const std::size_t bytes) noexcept {
  ScopedFd descriptor(::memfd_create(name, MFD_CLOEXEC | MFD_ALLOW_SEALING));
  if (descriptor.get() < 0)
    return std::unexpected{MemfdFailure{MemfdFailure::Stage::Create, errno}};
  if (!std::in_range<off_t>(bytes))
    return std::unexpected{MemfdFailure{MemfdFailure::Stage::Resize, EOVERFLOW}};
  if (::ftruncate(descriptor.get(), static_cast<off_t>(bytes)) != 0)
    return std::unexpected{MemfdFailure{MemfdFailure::Stage::Resize, errno}};
  return descriptor;
}

namespace {
/// Prevent growth, shrinkage and further sealing while retaining write access to existing bytes.
constexpr int kFixedMemfdSeals = F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
}  // namespace

int seal_memfd_size(const int descriptor) noexcept {
  return ::fcntl(descriptor, F_ADD_SEALS, kFixedMemfdSeals) == 0 ? 0 : errno;
}

bool has_fixed_memfd_seals(const int descriptor) noexcept {
  return ::fcntl(descriptor, F_GET_SEALS) == kFixedMemfdSeals;
}

std::expected<MappedByteRegion, int> MappedByteRegion::map_shared(
    const int descriptor, const std::size_t bytes) noexcept {
  void* const mapping = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0);
  if (mapping == MAP_FAILED)
    return std::unexpected{errno};
  MappedByteRegion region;
  region.adopt(mapping, bytes);
  return region;
}

MappedByteRegion::~MappedByteRegion() {
  unmap();
}

MappedByteRegion::MappedByteRegion(MappedByteRegion&& other) noexcept
    : address_(std::exchange(other.address_, nullptr)), bytes_(std::exchange(other.bytes_, 0)) {
}

MappedByteRegion& MappedByteRegion::operator=(MappedByteRegion&& other) noexcept {
  if (this != &other) {
    unmap();
    address_ = std::exchange(other.address_, nullptr);
    bytes_ = std::exchange(other.bytes_, 0);
  }
  return *this;
}

MappedByteRegion MappedByteRegion::allocate_anonymous(const std::size_t bytes) {
  MappedByteRegion region;
  if (bytes == 0)
    return region;
  void* address =
      ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (address == MAP_FAILED)
    throw errno_error("anonymous mmap failed");
  region.adopt(address, bytes);
  return region;
}

void MappedByteRegion::map_private_readonly(int descriptor, std::size_t bytes, const char* action,
                                            const std::string& path) {
  void* const address = ::mmap(nullptr, bytes, PROT_READ, MAP_PRIVATE, descriptor, 0);
  if (address == MAP_FAILED)
    throw errno_error(action, path);
  adopt(address, bytes);
}

void MappedByteRegion::adopt(void* address, const std::size_t bytes) noexcept {
  unmap();
  address_ = address;
  bytes_ = bytes;
}

void MappedByteRegion::unmap() noexcept {
  if (address_) {
    (void)::munmap(address_, bytes_);
    address_ = nullptr;
    bytes_ = 0;
  }
}

void* MappedByteRegion::address() const noexcept {
  return address_;
}

std::size_t MappedByteRegion::mapped_bytes() const noexcept {
  return bytes_;
}

std::expected<MappedFile, std::error_code> MappedFile::try_open_readonly(const std::string& path) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0)
    return std::unexpected{std::error_code{errno, std::generic_category()}};
  return try_map_readonly(FileHandle(fd));
}

std::expected<MappedFile, std::error_code> MappedFile::try_map_readonly(FileHandle file) {
  MappedFile mapped;
  mapped.file_ = std::move(file);
  const auto fd = mapped.file_.get();
  struct stat status{};
  if (::fstat(fd, &status) != 0)
    return std::unexpected{std::error_code{errno, std::generic_category()}};
  const auto bytes =
      mmltk::common::math::checked_cast<std::size_t>(status.st_size, "file size overflow");
  if (bytes == 0)
    return mapped;
  void* address = ::mmap(nullptr, bytes, PROT_READ, MAP_SHARED, fd, 0);
  if (address == MAP_FAILED)
    return std::unexpected{std::error_code{errno, std::generic_category()}};
  mapped.region_.adopt(address, bytes);
  return mapped;
}

MappedFile MappedFile::open_readonly(const std::string& path) {
  auto mapped = try_open_readonly(path);
  if (!mapped)
    throw std::system_error(mapped.error(), "mapped file open failed: " + path);
  return std::move(*mapped);
}

const std::uint8_t* MappedFile::data() const noexcept {
  return static_cast<const std::uint8_t*>(region_.address());
}

bool MappedFile::matches_file(const std::filesystem::path& path) const {
  struct stat mapped{}, named{};
  if (::fstat(file_.get(), &mapped) != 0)
    throw errno_error("inspect mapped file failed");
  if (::stat(path.c_str(), &named) != 0)
    throw std::system_error(errno, std::generic_category(),
                            "inspect selected file: " + path.string());
  return mapped.st_dev == named.st_dev && mapped.st_ino == named.st_ino;
}

std::size_t MappedFile::size() const noexcept {
  return region_.mapped_bytes();
}

void MappedFile::advise_aligned_range(const std::size_t offset, const std::size_t bytes,
                                      const int advice) const {
  if (offset > size() || bytes > size() - offset)
    throw std::out_of_range("aligned madvise range out of bounds");
  if (bytes == 0)
    return;
  static const auto page = [] {
    const auto value = ::sysconf(_SC_PAGESIZE);
    if (value <= 0)
      throw std::runtime_error("cannot determine mapping page size");
    return static_cast<std::size_t>(value);
  }();
  const auto begin = offset - offset % page;
  const auto end = offset + bytes;
  const auto tail = end % page;
  const auto rounded = tail == 0 || page - tail > size() - end ? end : end + page - tail;
  if (::madvise(static_cast<std::uint8_t*>(region_.address()) + begin, rounded - begin, advice) !=
      0)
    throw errno_error("madvise failed");
}
}  // namespace mmltk::common::io
