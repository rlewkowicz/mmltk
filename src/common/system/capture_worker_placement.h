#pragma once
#include <cstdint>
#include <memory>
#include "common/io/scoped_fd.h"
#include <string>
#include "capture_worker_role.h"

namespace mmltk::common::system {
/// Test whether the capture supervisor environment variable is present, even if its value is empty.
[[nodiscard]] bool capture_partition_requested() noexcept;

/// Own one capture thread's isolated placement until its physical work settles. Admission and
/// release must run on that thread.
class CaptureWorkerPlacement final {
public:
  /// Register the open camera and GPU, migrate the caller and apply scheduling and stack placement,
  /// attempting restoration on failure.
  CaptureWorkerPlacement(CaptureWorkerRole, int node, int camera_fd, const std::string& gpu_pci,
                         CaptureUsbFunction = {});
  /// Attempt to leave the partition and report restoration errors on standard error.
  ~CaptureWorkerPlacement();
  /// Restrict the admitted registration to its original worker.
  CaptureWorkerPlacement(const CaptureWorkerPlacement&) = delete;
  /// Prevent assignment from replacing a worker's active placement.
  CaptureWorkerPlacement& operator=(const CaptureWorkerPlacement&) = delete;

  /// Return the logical CPU granted by the run supervisor.
  [[nodiscard]] int cpu() const noexcept { return cpu_; }

  /// Report nonzero locked working bytes plus the stack on the owning thread and return the
  /// optional kernel session descriptor.
  io::ScopedFd ready(std::uint64_t locked_bytes);
  /// Require the readiness thread to retire its stream before leaving and before the final device
  /// close. Seal admission and release the supervisor references before the last close.
  void retire_stream();
  /// On the owning thread, unlock the stack and restore execution policy, cgroup and affinity
  /// before leaving. Stack unlock errors go to stderr. Other restoration failures propagate.
  void leave();

private:
  struct State;
  /// Exclusively retain the original thread's resources and supervisor connection.
  std::unique_ptr<State> state_;
  /// CPU selected at entry and checked against the supervisor's readiness response.
  int cpu_ = -1;
};
}  // namespace mmltk::common::system
