#pragma once
#include <cstdint>
#include <memory>
#include "src/common/io/scoped_fd.h"
#include <string>
#include "src/common/system/capture_worker_role.h"
namespace mmltk::common::system {
[[nodiscard]] bool capture_partition_requested() noexcept;
// One actual worker owns its cgroup, scheduler, stack and affinity through
// physical settlement. Admission and restoration run on that same thread.
class CaptureWorkerPlacement final {
public:
 CaptureWorkerPlacement(CaptureWorkerRole, int node, int camera_fd, const std::string& gpu_pci, CaptureUsbFunction = {});
 ~CaptureWorkerPlacement();
 CaptureWorkerPlacement(const CaptureWorkerPlacement&) = delete;
 CaptureWorkerPlacement& operator=(const CaptureWorkerPlacement&) = delete;
 [[nodiscard]] int cpu() const noexcept { return cpu_; }
 io::ScopedFd ready(std::uint64_t locked_bytes);
 // Seal device admission and release every supervisor reference before last close.
 void retire_stream();
 void leave();

private:
 struct State;
 std::unique_ptr<State> state_;
 int cpu_ = -1;
};
}  // namespace mmltk::common::system
