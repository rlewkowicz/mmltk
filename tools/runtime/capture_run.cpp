module;
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <pthread.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
/// Share capture admission, cancellation and verified host restoration across processes.
export module mmltk.tools.capture_run;
import std;
import mmltk.tools.cpp_support;

/// Coordinate host restoration between the capture wrapper and its supervisor.
export namespace mmltk::tools::capture_rt {
/// Run a nonthrowing writer while blocking SIGXFSZ and SIGPIPE on this thread.
/// Consume only a signal newly caused by the write, preserving pending signals and the mask.
/// @return The setup or writer error, otherwise the result of restoring the mask.
template <class Write>
int capture_output_write(Write write) noexcept {
  sigset_t blocked{}, previous{}, pending{};
  ::sigemptyset(&blocked);
  ::sigaddset(&blocked, SIGXFSZ);
  ::sigaddset(&blocked, SIGPIPE);
  if (const int error = ::pthread_sigmask(SIG_BLOCK, &blocked, &previous))
    return error;
  int error = 0;
  if (::sigpending(&pending) < 0)
    error = errno;
  else {
    error = write();
    const int generated = error == EFBIG ? SIGXFSZ : error == EPIPE ? SIGPIPE : 0;
    if (generated && ::sigismember(&pending, generated) == 0) {
      sigset_t only{};
      ::sigemptyset(&only);
      ::sigaddset(&only, generated);
      const timespec immediate{};
      while (::sigtimedwait(&only, nullptr, &immediate) < 0 && errno == EINTR) {
      }
    }
  }
  const int restored = ::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
  return error ? error : restored;
}

/// Share one bind-mounted inode across capture launch, cancellation and recovery.
/// Only the supervisor holds the lifetime lock. Byte zero records admission and restoration,
/// byte one seals cancellation, and the remaining bytes hold the UVC recovery record.
/// Cancellation before admission prevents a late supervisor from changing host settings.
class CaptureRun final {
public:
  /// Location of the wrapper's private custody file inside the capture container.
  static constexpr const char* mounted_path = "/run/mmltk-capture-custody";

  /// Exclusively create an owner-only file with empty status and cancellation bytes.
  /// Keep the returned descriptor open to verify the same inode during settlement.
  static FileDescriptor create(const std::filesystem::path& path) {
    FileDescriptor file(
        ::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
    check(file.get() >= 0, "create capture run custody");
    check(::ftruncate(file.get(), 2) == 0, "initialize capture status and cancellation");
    return file;
  }

  /// Lock the named inode without waiting, watch for cancellation and mark it active (A).
  /// Reject any prior status, cancellation or concurrent supervisor before touching the host.
  explicit CaptureRun(const std::filesystem::path& path = mounted_path)
      : file_(::open(path.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC)),
        event_(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC)) {
    check(file_.get() >= 0 && event_.get() >= 0, "open capture run custody");
    check(::flock(file_.get(), LOCK_EX | LOCK_NB) == 0, "capture run is already supervised");
    const auto pinned = "/proc/self/fd/" + std::to_string(file_.get());
    check(::inotify_add_watch(event_.get(), pinned.c_str(), IN_MODIFY) >= 0,
          "watch capture cancellation");
    if (cancelled() || read_byte(file_.get(), 0) != 0)
      throw ToolError("capture launch was cancelled before admission");
    mark(file_.get(), 0, 'A');
  }

  /// Borrow the inotify descriptor for polling until this supervisor is destroyed.
  [[nodiscard]] int events() const { return event_.get(); }

  /// Recheck the cancellation byte after a wakeup. Other status writes can wake the watch.
  [[nodiscard]] bool cancelled() const { return read_byte(file_.get(), 1) != 0; }

  /// Replace and sync the selected UVC recovery record without disturbing the two state bytes.
  /// Propagate a failed write, truncation error or sync failure to the supervisor.
  void video_binding(std::string_view record) {
    const auto error = capture_output_write([&]() noexcept {
      std::size_t offset{};
      while (offset < record.size()) {
        const auto n = ::pwrite(file_.get(), record.data() + offset, record.size() - offset,
                                static_cast<off_t>(2 + offset));
        if (n < 0 && errno == EINTR)
          continue;
        if (n <= 0)
          return n < 0 ? errno : EIO;
        offset += static_cast<std::size_t>(n);
      }
      if (::ftruncate(file_.get(), static_cast<off_t>(2 + record.size())) < 0 ||
          ::fdatasync(file_.get()) < 0)
        return errno;
      return 0;
    });
    if (error)
      throw std::system_error(error, std::generic_category(),
                              "persist selected UVC recovery record");
  }

  /// Record a refusal only at a supervisor admission check. Restoration still has to finish.
  void admission_refused() noexcept { refused_ = true; }

  /// Publish restoration failure (F), a restored uncancelled refusal (N), or restoration (R).
  /// Call after restoration while still holding the lifetime lock.
  void complete(bool restored) {
    mark(file_.get(), 0, !restored ? 'F' : refused_ && !cancelled() ? 'N' : 'R');
  }

  /// Cancel through an external token and wait for restoration. Return false if the token
  /// is missing or no longer names the pinned inode. This call cannot grant admission.
  static bool settle(const std::filesystem::path& path) {
    FileDescriptor file(::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    if (file.get() < 0 && errno == ENOENT)
      return false;
    check(file.get() >= 0, "open capture cancellation custody");
    return settle(path, file, nullptr);
  }

  /// Seal cancellation (C) before waiting unless inspecting an already recorded refusal.
  /// Throw on failed or incomplete restoration. Unlink only the original file.
  /// @param clean_refusal Optional output set only for an uncancelled refusal with no links left.
  /// @return Whether the original token was removed.
  static bool settle(const std::filesystem::path& path, const FileDescriptor& original,
                     bool* clean_refusal) {
    if (clean_refusal)
      *clean_refusal = false;
    const int fd = original.get();
    // A terminal refusal is already sealed against a late supervisor.
    // For anything else cancel before waiting, including pre-admission.
    const bool refusal = clean_refusal && read_byte(fd, 0) == 'N';
    if (!refusal)
      mark(fd, 1, 'C');
    int result;
    do {
      result = ::flock(fd, LOCK_EX);
    } while (result < 0 && errno == EINTR);
    check(result == 0, "wait for capture host restoration");

    /// Release the settlement lock even when recovery or identity checks fail.
    struct Unlock {
      /// Borrow the wrapper's pinned descriptor for the duration of settlement.
      int descriptor;

      /// Leave descriptor lifetime with the caller after unlocking.
      ~Unlock() { static_cast<void>(::flock(descriptor, LOCK_UN)); }
    } unlock{fd};

    const auto status = read_byte(fd, 0);
    if (status != 'R' && status != 'N' && status != '\0') {
      std::array<char, 1024> record{};
      const auto n = ::pread(fd, record.data(), record.size(), 2);
      throw ToolError("capture supervisor exited without successful host restoration" +
                      (n > 0 ? ": " + std::string(record.data(), n) : std::string{}));
    }
    struct stat pinned{}, named{};
    check(!::fstat(fd, &pinned), "inspect original capture custody");
    if (::lstat(path.c_str(), &named) || !S_ISREG(named.st_mode) || pinned.st_dev != named.st_dev ||
        pinned.st_ino != named.st_ino)
      return false;
    if (!std::filesystem::remove(path))
      return false;
    if (refusal && status == 'N') {
      char cancellation{};
      *clean_refusal = pinned.st_nlink == 1 && !::fstat(fd, &pinned) && pinned.st_nlink == 0 &&
                       ::pread(fd, &cancellation, 1, 1) == 1 && cancellation == 0;
    }
    return true;
  }

private:
  /// Raise a system error with the failed operation and current errno.
  static void check(bool ok, const char* what) {
    if (!ok)
      throw std::system_error(errno, std::generic_category(), what);
  }

  /// Replace a single custody byte at its fixed offset without moving the shared file cursor.
  static void mark(int fd, off_t offset, char value) {
    check(::pwrite(fd, &value, 1, offset) == 1, "write capture custody state");
  }

  /// Read the pinned inode at a fixed offset. An absent byte reads as zero.
  static char read_byte(int fd, off_t offset) {
    char ch{};
    check(::pread(fd, &ch, 1, offset) >= 0, "read capture custody state");
    return ch;
  }

  /// Admission was refused before a capture could start.
  bool refused_{};
  /// Hold the custody file lock for the supervisor's lifetime.
  FileDescriptor file_;
  /// Receive inotify events while the custody file is locked.
  FileDescriptor event_;
};
}  // namespace mmltk::tools::capture_rt
