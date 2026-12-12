#include "live_measurement.h"
#include "src/common/io/scoped_fd.h"
#include <cstdio>
#include <string>
#include "src/common/system/time_utils.h"
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
namespace mmltk::backend::media::live::performance {
namespace {
template<class M> struct Mapping {
 M* samples{};
 Mapping(const std::string& path) {
  common::io::ScopedFd file{::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW)};
  struct stat status{};
  if (file.get() < 0 || ::fstat(file.get(), &status) || !S_ISREG(status.st_mode) || status.st_size != sizeof(M)) return;
  auto* data = ::mmap(nullptr, sizeof(M), PROT_READ | PROT_WRITE, MAP_SHARED, file.get(), 0);
  if (data == MAP_FAILED) return;
  auto* mapped = static_cast<M*>(data);
  if (mapped->version == M::signature) samples = mapped;
  else ::munmap(mapped, sizeof(M));
 }
 ~Mapping() { if (samples) ::munmap(samples, sizeof(M)); }
};
}
CaptureNotificationMeasurement* CaptureNotificationMeasurement::configured() noexcept {
 static auto* const instance=[]()->CaptureNotificationMeasurement* {
  const auto* path=std::getenv("MMLTK_LIVE_MEASUREMENT");
  if (!path || !*path || !LiveMeasurement::configured()) return nullptr;
  static const Mapping<CaptureNotificationMeasurement> mapping(std::string(path)+".capture");
  return mapping.samples;
 }();
 return instance;
}
void CaptureNotificationMeasurement::observe(std::uint64_t dequeue_ns) noexcept {
 auto* measurement = LiveMeasurement::configured();
 if (!measurement || !measurement->selected_window()) return;
 const auto now = common::system::steady_clock_now_ns();
 auto* window = measurement->at(now);
 if (!window || dequeue_ns < window->begin_ns || dequeue_ns > now) return;
 windows[window-measurement->windows.data()].add(now-dequeue_ns);
}
LiveMeasurement::Window* LiveMeasurement::active() noexcept {
 auto* probe = configured();
 if (!probe) return nullptr;
 auto* window = probe->selected_window();
 if (!window) return nullptr;
 const auto now = common::system::steady_clock_now_ns();
 return now >= window->begin_ns && now < window->end_ns ? window : nullptr;
}
LiveMeasurement* LiveMeasurement::configured() noexcept {
 static auto* const samples = []() noexcept -> LiveMeasurement* {
  const char* path = std::getenv("MMLTK_LIVE_MEASUREMENT");
  if (!path || !*path) return nullptr;
  static const Mapping<LiveMeasurement> mapping(path);
  if (mapping.samples) mapping.samples->attached.store(true, std::memory_order_release);
  else std::fputs("Live measurement mapping unavailable\n", stderr);
  return mapping.samples;
 }();
 return samples;
}
} // namespace mmltk::backend::media::live::performance
