module;
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <pthread.h>
#include <signal.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
export module mmltk.tools.capture_run;
import std;
import mmltk.tools.cpp_support;
export namespace mmltk::tools::capture_rt {
// Only the calling thread changes its mask, for the duration of the write.
// Preserve pre-existing pending signals and the caller's original mask.
template <class Write>
int capture_output_write(Write write) noexcept {
 sigset_t blocked{}, previous{}, pending{};
 ::sigemptyset(&blocked);
 ::sigaddset(&blocked, SIGXFSZ);
 ::sigaddset(&blocked, SIGPIPE);
 if (const int error = ::pthread_sigmask(SIG_BLOCK, &blocked, &previous)) return error;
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
   while (::sigtimedwait(&only, nullptr, &immediate) < 0 && errno == EINTR) {}
  }
 }
 const int restored = ::pthread_sigmask(SIG_SETMASK, &previous, nullptr);
 return error ? error : restored;
}
// The wrapper and supervisor share this single bind-mounted inode. Only the
// supervisor holds the lifetime lock. A cancellation before startup seals the
// inode too, so a late docker exec cannot start changing the host.
class CaptureRun final {
public:
 static constexpr const char* mounted_path = "/run/mmltk-capture-custody";
 static void create(const std::filesystem::path& path) {
  FileDescriptor file(::open(path.c_str(), O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600));
  check(file.get() >= 0, "create capture run custody");
 }
 explicit CaptureRun(const std::filesystem::path& path = mounted_path) : file_(::open(path.c_str(), O_RDWR | O_NOFOLLOW | O_CLOEXEC)), event_(::inotify_init1(IN_NONBLOCK | IN_CLOEXEC)) {
  check(file_.get() >= 0 && event_.get() >= 0, "open capture run custody");
  check(::flock(file_.get(), LOCK_EX | LOCK_NB) == 0, "capture run is already supervised");
  const auto pinned = "/proc/self/fd/" + std::to_string(file_.get());
  check(::inotify_add_watch(event_.get(), pinned.c_str(), IN_MODIFY) >= 0, "watch capture cancellation");
  if (cancelled() || read_byte(file_.get(), 0) != 0) throw ToolError("capture launch was cancelled before admission");
  mark(file_.get(), 0, 'A');
 }
 [[nodiscard]] int events() const { return event_.get(); }
 [[nodiscard]] bool cancelled() const { return read_byte(file_.get(), 1) == 'C'; }
 void video_binding(std::string_view record) {
  const auto error = capture_output_write([&]() noexcept {
   std::size_t offset{};
   while (offset < record.size()) {
    const auto n = ::pwrite(file_.get(), record.data() + offset, record.size() - offset, static_cast<off_t>(2 + offset));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return n < 0 ? errno : EIO;
    offset += static_cast<std::size_t>(n);
   }
   if (::ftruncate(file_.get(), static_cast<off_t>(2 + record.size())) < 0 || ::fdatasync(file_.get()) < 0) return errno;
   return 0;
  });
  if (error) throw std::system_error(error, std::generic_category(), "persist selected UVC recovery record");
 }
 void complete(bool restored) { mark(file_.get(), 0, restored ? 'R' : 'F'); }
 static bool settle(const std::filesystem::path& path) {
  FileDescriptor file(::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
  if (file.get() < 0 && errno == ENOENT) return false;
  check(file.get() >= 0, "open capture cancellation custody");
  mark(file.get(), 1, 'C');
  int result;
  do { result = ::flock(file.get(), LOCK_EX); } while (result < 0 && errno == EINTR);
  check(result == 0, "wait for capture host restoration");
  const char status = read_byte(file.get(), 0);
  if (status != 'R' && status != '\0') {
   std::array<char, 1024> record{};
   const auto n = ::pread(file.get(), record.data(), record.size(), 2);
   throw ToolError("capture supervisor exited without successful host restoration" + (n > 0 ? ": " + std::string(record.data(), n) : std::string{}));
  }
  auto pinned = std::filesystem::path("/proc/self/fd") / std::to_string(file.get());
  std::error_code ignored;
  if (std::filesystem::equivalent(path, pinned, ignored)) std::filesystem::remove(path);
  return true;
 }

private:
 static void check(bool ok, const char* what) {
  if (!ok) throw std::system_error(errno, std::generic_category(), what);
 }
 static void mark(int fd, off_t offset, char value) { check(::pwrite(fd, &value, 1, offset) == 1, "write capture custody state"); }
 static char read_byte(int fd, off_t offset) {
  char ch{};
  check(::pread(fd, &ch, 1, offset) >= 0, "read capture custody state");
  return ch;
 }
 FileDescriptor file_, event_;
};
}  // namespace mmltk::tools::capture_rt
