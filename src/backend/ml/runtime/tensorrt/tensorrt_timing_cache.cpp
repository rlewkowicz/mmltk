#include "tensorrt_runtime.h"
#include "common/io/file_memory.h"
#include "frameworks/process/subprocess_utils.h"
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <mutex>
#include <utility>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mmltk::backend::ml::runtime {
/// Provides canonical filesystem paths for the cache selection and permanent lock.
namespace fs = std::filesystem;
/// Supplies anchored file publication locking and contextual system errors.
namespace io = common::io;

namespace {
/// Return false for absence and reject anything except a singly linked regular file.
bool regular_file(const fs::path& path) {
  struct stat info{};
  if (::lstat(path.c_str(), &info) < 0) {
    if (errno == ENOENT)
      return {};
    throw io::errno_error("inspect TensorRT timing-cache file", path.string());
  }
  if (!S_ISREG(info.st_mode) || info.st_nlink != 1)
    throw std::invalid_argument(
        "TensorRT timing cache and lock require singly-linked regular files: " + path.string());
  return true;
}
}  // namespace

/// Shares one admitted cache selection, lock identity and observation history across accesses.
struct TensorRtTimingCache::State {
  /// Preserves the absolute requested spelling for later resolution checks.
  fs::path request;
  /// Stores the canonical cache path followed by its permanent lock path.
  std::array<fs::path, 2> names;
  /// Anchors publication to the admitted lock and directory identities.
  io::FilePublicationLock lock;
  /// Remembers a previous generation so unexpected disappearance becomes an error.
  bool cache_observed = false;
  /// Protects path validation and observation state across copies of the cache selection.
  mutable std::mutex mutex;

  /// Resolve the request, establish its single-entry lock and validate the initial selection.
  explicit State(const fs::path& selected)
      : request(fs::absolute(selected)),
        names{fs::weakly_canonical(request), {}},
        lock(names[0].string() + ".lock", io::FilePublicationLock::Links::SingleEntry) {
    names[1] = lock.path();
    Check();
  }

  /// Reject changed resolution, altered lock identity or disappearance of a previously observed
  /// cache.
  void Check() {
    std::lock_guard guard(mutex);
    if ((fs::is_symlink(request) && !fs::exists(request)) ||
        fs::weakly_canonical(request) != names[0])
      throw std::invalid_argument("TensorRT timing-cache selection changed: " + request.string());
    lock.RequireUnchanged();
    if (regular_file(lock.anchored_directory() / names[0].filename()))
      cache_observed = true;
    else if (cache_observed)
      throw std::runtime_error("TensorRT timing-cache generation disappeared: " +
                               names[0].string());
  }
};

TensorRtTimingCache::TensorRtTimingCache(const fs::path& request) {
  if (!request.empty())
    state_ = std::make_shared<State>(request);
}

std::span<const fs::path> TensorRtTimingCache::paths() const noexcept {
  if (!state_)
    return {};
  return state_->names;
}

void TensorRtTimingCache::RequireUnchanged() const {
  if (!state_)
    return;
  state_->Check();
}

void TensorRtTimingCache::WithLock(std::stop_token stop,
                                   std::function_ref<void(const fs::path&)> operation) const {
  if (!state_) {
    operation({});
    return;
  }
  RequireUnchanged();
  const auto fd = state_->lock.Open(true);
  try {
    frameworks::process::acquire_file_lock(fd.get(), LOCK_EX, stop, state_->names[1].string());
  } catch (const frameworks::process::CapturedChildAborted&) {
    RequireUnchanged();
    throw;
  }
  RequireUnchanged();
  if (stop.stop_requested())
    throw frameworks::process::CapturedChildAborted(
        "TensorRT timing-cache wait cancelled",
        frameworks::process::CapturedChildAbortReason::Cancelled);
  // Resolve storage through the pinned directory even if a parent is renamed.
  const auto path = state_->lock.anchored_directory() / state_->names[0].filename();
  operation(path);
  RequireUnchanged();
}
}  // namespace mmltk::backend::ml::runtime
