#include "live_measurement.h"
#include "src/common/io/scoped_fd.h"
#include <cstdio>
#include "src/common/system/time_utils.h"
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
namespace mmltk::backend::media::live::performance {
LiveMeasurement::Window* LiveMeasurement::active() noexcept {
 auto* probe = configured();
 if (!probe) return nullptr;
 const auto index = probe->selected.load(std::memory_order_acquire);
 if (!index) return nullptr;
 auto& w = probe->windows[index - 1];
 const auto now = common::system::steady_clock_now_ns();
 return now >= w.begin_ns && now < w.end_ns ? &w : nullptr;
}
LiveMeasurement* LiveMeasurement::configured() noexcept {
 struct Mapping {
  LiveMeasurement* samples{};
  ~Mapping() { if (samples) ::munmap(samples, sizeof(LiveMeasurement)); }
 };
 static const Mapping mapping{[]() noexcept -> LiveMeasurement* {
  const char* path = std::getenv("MMLTK_LIVE_MEASUREMENT");
  if (!path || !*path) return nullptr;
  common::io::ScopedFd file{::open(path, O_RDWR | O_CLOEXEC | O_NOFOLLOW)};
  struct stat status{};
  if (file.get() >= 0 && !::fstat(file.get(), &status) && S_ISREG(status.st_mode) && status.st_size == sizeof(LiveMeasurement)) {
   auto* data = ::mmap(nullptr, sizeof(LiveMeasurement), PROT_READ | PROT_WRITE, MAP_SHARED, file.get(), 0);
   if (data != MAP_FAILED) {
    auto* samples = static_cast<LiveMeasurement*>(data);
    if (samples->version == signature) {
     samples->attached.store(true, std::memory_order_release);
     return samples;
    }
    ::munmap(data, sizeof(LiveMeasurement));
   }
  }
  std::fputs("Live measurement mapping unavailable\n", stderr);
  return nullptr;
 }()};
 return mapping.samples;
}
} // namespace mmltk::backend::media::live::performance
