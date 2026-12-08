#include "src/backend/ml/runtime/tensorrt_runtime.h"
#include "src/common/concurrency/event_cancellation.h"
#include "src/common/io/file_memory.h"
#include "src/frameworks/process/subprocess_utils.h"
#include <array>
#include <cerrno>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <utility>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace mmltk::backend::ml::runtime {
namespace fs=std::filesystem;
namespace io=common::io;
namespace {
bool regular_file(const fs::path& path) {
 struct stat info{};
 if (::lstat(path.c_str(),&info)<0) {
  if (errno==ENOENT) return {};
  throw io::errno_error("inspect TensorRT timing-cache file",path.string());
 }
 if (!S_ISREG(info.st_mode) || info.st_nlink!=1)
  throw std::invalid_argument("TensorRT timing cache and lock require singly-linked regular files: "+path.string());
 return true;
}
struct TimingLockTag;
using TimingCancellation=common::concurrency::EventCancellationSource<TimingLockTag,false>;
}
struct TensorRtTimingCache::State {
 fs::path request;
 std::array<fs::path,2> names;
 io::FilePublicationLock lock;
 bool cache_observed=false;
 mutable std::mutex mutex;
 explicit State(const fs::path& selected):request(fs::absolute(selected)),names{fs::weakly_canonical(request),{}},lock(names[0].string()+".lock",io::FilePublicationLock::Links::SingleEntry) {
  names[1]=lock.path();
  Check();
 }
 void Check() {
  std::lock_guard guard(mutex);
  if ((fs::is_symlink(request) && !fs::exists(request)) || fs::weakly_canonical(request)!=names[0])
   throw std::invalid_argument("TensorRT timing-cache selection changed: "+request.string());
  lock.RequireUnchanged();
  if (regular_file(lock.anchored_directory()/names[0].filename())) cache_observed=true;
  else if (cache_observed) throw std::runtime_error("TensorRT timing-cache generation disappeared: "+names[0].string());
 }

};
TensorRtTimingCache::TensorRtTimingCache(const fs::path& request) {
 if (!request.empty()) state_=std::make_shared<State>(request);
}
std::span<const fs::path> TensorRtTimingCache::paths() const noexcept {
 if (!state_) return {};
 return state_->names;
}
void TensorRtTimingCache::RequireUnchanged() const {
 if (!state_) return;
 state_->Check();
}
void TensorRtTimingCache::WithLock(std::stop_token stop,std::function_ref<void(const fs::path&)> operation) const {
 if (!state_) { operation({}); return; }
 RequireUnchanged();
 const auto fd=state_->lock.Open(true);
 std::optional<common::concurrency::ScopedEventCancellation<TimingCancellation>> cancellation;
 if (stop.stop_possible()) cancellation.emplace(stop);
 try {
  frameworks::process::acquire_file_lock(fd.get(),LOCK_EX,cancellation ? cancellation->token().descriptor() : -1,state_->names[1].string());
 } catch (const frameworks::process::CapturedChildAborted&) {
  RequireUnchanged();
  throw;
 }
 RequireUnchanged();
 if (stop.stop_requested()) throw frameworks::process::CapturedChildAborted("TensorRT timing-cache wait cancelled",frameworks::process::CapturedChildAbortReason::Cancelled);
 // Resolve storage through the pinned directory even if a parent is renamed.
 const auto path=state_->lock.anchored_directory()/state_->names[0].filename();
 operation(path);
 RequireUnchanged();
}
} // namespace mmltk::backend::ml::runtime
