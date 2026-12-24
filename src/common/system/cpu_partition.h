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
#include "src/common/io/scoped_fd.h"
#include "src/common/system/capture_worker_role.h"
#include "src/common/system/numa_topology.h"
namespace mmltk::common::system {
inline constexpr char capture_irq_mount[] = "/run/mmltk-capture-irq";
[[nodiscard]] std::filesystem::path capture_irq_directory();
[[nodiscard]] std::vector<int> active_pci_irqs(const std::filesystem::path& device, const std::filesystem::path& descriptors = "/sys/kernel/irq");
struct CaptureCorePlacement final {
 int node = -1;
 std::array<int, capture_worker_roles.size()> workers{};
 std::vector<int> reserved;
};
// Each selected core contributes one worker and every online SMT sibling. The
// remaining node-local CPUs service CUDA, kernel completions and housekeeping.
[[nodiscard]] CaptureCorePlacement select_capture_cores(const NumaTopology&, const ExecutionPlacement&);
void verify_online_capture_siblings(const CaptureCorePlacement&);
[[nodiscard]] bool capture_irq_route_matches(std::span<const int> reserved, std::string_view admitted, std::string_view observed);
[[nodiscard]] std::filesystem::path unified_cgroup(int tid);
[[nodiscard]] std::filesystem::path unified_cgroup(const std::filesystem::path& proc_task);
[[nodiscard]] std::string read_kernel_value(const std::filesystem::path&);
void write_kernel_value(const std::filesystem::path&, const std::string&);
// Owns only the host controls changed by this invocation. Each restoration
// compares its observed value before writing, including during partial setup.
class CaptureHostSettings final {
public:
 CaptureHostSettings() = default;
 ~CaptureHostSettings();
 CaptureHostSettings(const CaptureHostSettings&) = delete;
 CaptureHostSettings& operator=(const CaptureHostSettings&) = delete;
 // A change returns its journaled prior value, borrowed until the next set or restore.
 const std::string* set(const std::filesystem::path&, std::string desired, const std::function<void()>& verify_identity = {});
 void restore();

private:
 friend class CpuPartition;
 struct Entry {
  std::filesystem::path path;
  io::ScopedFd identity;
  std::string previous, desired;
 };
 std::vector<Entry> entries_;
};
class CaptureRestorationError final : public std::runtime_error {
public:
 using std::runtime_error::runtime_error;
};
class CpuPartition final {
public:
 CpuPartition(const std::filesystem::path& domain, const CaptureCorePlacement&);
 ~CpuPartition();
 CpuPartition(const CpuPartition&) = delete;
 CpuPartition& operator=(const CpuPartition&) = delete;
 void inspect() const;
 [[nodiscard]] std::filesystem::path membership(const std::filesystem::path& task) const;
 static void inspect(const std::filesystem::path& leaf, const CaptureCorePlacement&);
 [[nodiscard]] std::array<io::ScopedFd, 2> migration_files(const std::filesystem::path& proc_task) const;
 void restore();
 [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
 std::filesystem::path domain_, path_;
 CaptureCorePlacement placement_;
 CaptureHostSettings ancestors_;
 io::ScopedFd leaf_identity_;
 std::vector<std::pair<std::string, std::string>> leaf_settings_;
 bool enabled_controllers_ = false, created_ = false;
};
}  // namespace mmltk::common::system
