#pragma once
#include <array>
#include <filesystem>
#include <functional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include "common/io/scoped_fd.h"
#include "capture_worker_role.h"
#include "numa_topology.h"

namespace mmltk::common::system {
/// Dedicated mount point for the host interrupt controls exposed to capture.
inline constexpr char capture_irq_mount[] = "/run/mmltk-capture-irq";
/// Prefer the capture IRQ mount when present, otherwise use the process's procfs IRQ directory.
[[nodiscard]] std::filesystem::path capture_irq_directory();
/// List active positive PCI interrupt numbers in sorted order, excluding unhandled MSI vectors and
/// rejecting an empty result.
[[nodiscard]] std::vector<int> active_pci_irqs(
    const std::filesystem::path& device,
    const std::filesystem::path& descriptors = "/sys/kernel/irq");

/// Reserve complete physical cores for capture workers on a single NUMA node.
struct CaptureCorePlacement final {
  /// Permitted memory node shared by all selected workers, initially unset.
  int node = -1;
  /// One logical CPU per worker role, chosen from separate physical cores.
  std::array<int, capture_worker_roles.size()> workers{};
  /// Sorted CPU identifiers covering selected workers and their eligible SMT siblings.
  std::vector<int> reserved;
};

/// Select complete eligible performance cores on the requested node, retaining housekeeping
/// capacity or throwing if placement is impossible. Each core contributes one worker and reserves
/// all its online siblings.
[[nodiscard]] CaptureCorePlacement select_capture_cores(const NumaTopology&,
                                                        const ExecutionPlacement&);
/// Reread online sibling sets and reject offline workers or any difference from the reservation.
void verify_online_capture_siblings(const CaptureCorePlacement&);
/// Require equal, valid IRQ CPU lists disjoint from the nonempty capture reservation.
[[nodiscard]] bool capture_irq_route_matches(std::span<const int> reserved,
                                             std::string_view admitted, std::string_view observed);
/// Resolve the given Linux thread ID to its visible cgroup v2 directory.
[[nodiscard]] std::filesystem::path unified_cgroup(int tid);
/// Read a proc task's unified membership and reject absent or namespace-escaping paths.
[[nodiscard]] std::filesystem::path unified_cgroup(const std::filesystem::path& proc_task);
/// Read a kernel control as text, stripping trailing newlines, spaces and tabs and throwing on I/O
/// failure.
[[nodiscard]] std::string read_kernel_value(const std::filesystem::path&);
/// Submit a newline-terminated control value, retrying interruption and rejecting a partial write.
void write_kernel_value(const std::filesystem::path&, const std::string&);

/// Journal changes to pinned host controls and restore only settings still owned by this
/// invocation. Compare before restoring even on partial setup.
class CaptureHostSettings final {
public:
  /// Begin with no host resources scheduled for restoration.
  CaptureHostSettings() = default;
  /// Attempt to undo outstanding changes and report failures on standard error.
  ~CaptureHostSettings();
  /// Prevent duplicate ownership of the same restoration journal.
  CaptureHostSettings(const CaptureHostSettings&) = delete;
  /// Disallow replacing one set of pending host changes with another.
  CaptureHostSettings& operator=(const CaptureHostSettings&) = delete;
  /// Pin, update and verify a control. Return null if unchanged or borrow its prior value until the
  /// next set or restore.
  const std::string* set(const std::filesystem::path&, std::string desired,
                         const std::function<void()>& verify_identity = {});
  /// Undo changes in reverse order, skipping already restored values, rejecting external
  /// replacements and reporting accumulated failures after all attempts.
  void restore();

private:
  friend class CpuPartition;

  /// One reversible control change with the identity needed to detect path replacement.
  struct Entry {
    /// Original pathname used to check ownership before restoring the value.
    std::filesystem::path path;
    /// Retained descriptor pinning the control through changes and rollback.
    io::ScopedFd identity;
    /// Control value observed immediately before this invocation's change.
    std::string previous;
    /// Expected value after the write, used to detect a competing owner's edit.
    std::string desired;
  };

  /// Pending control changes in application order, including writes that made partial progress.
  std::vector<Entry> entries_;
};

/// Signal that capture setup failed and its attempted rollback also encountered an error.
class CaptureRestorationError final : public std::runtime_error {
public:
  /// Retain the restoration failure message for the supervisor's error path.
  using std::runtime_error::runtime_error;
};

/// Own a threaded cgroup v2 leaf that isolates reserved capture cores and constrains their memory
/// node.
class CpuPartition final {
public:
  /// Create and verify an isolated leaf below the calling thread's undelegated domain, rolling back
  /// partial configuration on failure.
  CpuPartition(const std::filesystem::path& domain, const CaptureCorePlacement&);
  /// Attempt restoration and report failures while preserving ancestor exclusivity if the leaf
  /// remains live.
  ~CpuPartition();
  /// Give the capture leaf one owner responsible for releasing its CPU reservation.
  CpuPartition(const CpuPartition&) = delete;
  /// Prevent assignment from replacing a live partition and its restoration state.
  CpuPartition& operator=(const CpuPartition&) = delete;
  /// Check the owned leaf against the original CPU and memory reservation.
  void inspect() const;
  /// Return the current cgroup v2 directory of a proc task without migrating it.
  [[nodiscard]] std::filesystem::path membership(const std::filesystem::path& task) const;
  /// Verify isolation, effective exclusive CPUs, NUMA membership, the child creation limit and
  /// separation from housekeeping CPUs.
  static void inspect(const std::filesystem::path& leaf, const CaptureCorePlacement&);
  /// Validate the worker's source domain and return writable thread migration descriptors in
  /// capture-then-return order.
  [[nodiscard]] std::array<io::ScopedFd, 2> migration_files(
      const std::filesystem::path& proc_task) const;
  /// Remove an unchanged empty leaf and release owned controllers and ancestor reservations,
  /// throwing on live workers or ownership conflicts.
  void restore();

  /// Borrow the capture leaf's pathname for the partition owner's lifetime.
  [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
  /// Original threaded resource domain to which workers return before teardown.
  std::filesystem::path domain_;
  /// Dedicated child directory created beneath the owning domain.
  std::filesystem::path path_;
  /// Expected worker CPUs, sibling reservation and memory node retained for inspection.
  CaptureCorePlacement placement_;
  /// Record ancestor exclusive CPU changes for reversal after leaf removal.
  CaptureHostSettings ancestors_;
  /// Pin the created cgroup so teardown can detect replacement at the same path.
  io::ScopedFd leaf_identity_;
  /// Controls applied to the leaf and the expected values checked before removal.
  std::vector<std::pair<std::string, std::string>> leaf_settings_;
  /// Track whether this owner must disable the domain's cpuset and pids controllers.
  bool enabled_controllers_ = false;
  /// Track ownership of an existing capture leaf until its successful removal.
  bool created_ = false;
};
}  // namespace mmltk::common::system
