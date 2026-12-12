#pragma once
#include <array>
#include <span>
#include <optional>
#include <string_view>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <utility>
#include <filesystem>
#include <memory>
#include <string>
#include <stdexcept>
#include <vector>
#include "src/common/system/numa_topology.h"
#include "src/common/io/scoped_fd.h"

namespace mmltk::common::system {
// A local, same-build SOCK_SEQPACKET protocol. Credentials come from the kernel.
// Enter names the opened file in the authenticated peer. Its reply transfers the
// two migration descriptors for this thread within its resource domain.
inline constexpr int capture_admission_unavailable_exit = 77;
inline constexpr char capture_endpoint_variable[] = "MMLTK_CAPTURE_RT_SOCKET";
inline constexpr char capture_evidence_variable[] = "MMLTK_CAPTURE_RT_DIRECTORY";
enum class CapturePlacementOperation : std::uint8_t { Enter, Ready, RetireStream, Leave };
struct CapturePlacementRequest final {
 CapturePlacementOperation operation{};
 CaptureWorkerRole role{};
 int tid{}, node{}, camera_fd = -1;
 std::array<char, 32> gpu_pci{};
 std::uint64_t locked_bytes{};
};
struct CapturePlacementReply final {
 int cpu = -1;
 std::array<char, 224> error{};
};
// Descriptor custody is transferred with the same sequenced packet as the typed message.
struct CapturePacketDescriptors final {
 std::array<io::ScopedFd,2> files;
 std::size_t count{};
};
void send_capture_packet(int socket, std::span<const std::byte> message, std::span<const int> descriptors={});
std::ptrdiff_t receive_capture_packet(int socket, std::span<std::byte> message, CapturePacketDescriptors&);
void migrate_current_capture_thread(int membership);
[[nodiscard]] bool capture_irq_route_matches(std::span<const int> reserved,std::string_view admitted,std::string_view observed);
[[nodiscard]] bool capture_partition_requested() noexcept;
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
 std::optional<std::string> set(const std::filesystem::path&, std::string desired,const std::function<void()>& verify_identity={});
 void restore();
private:
 friend class CpuPartition;
 struct Entry { std::filesystem::path path; io::ScopedFd identity; std::string previous, desired; };
 std::vector<Entry> entries_;
};

class CaptureRestorationError final : public std::runtime_error { public: using std::runtime_error::runtime_error; };

class CpuPartition final {
public:
 CpuPartition(const std::filesystem::path& domain, const CaptureCorePlacement&);
 ~CpuPartition();
 CpuPartition(const CpuPartition&) = delete;
 CpuPartition& operator=(const CpuPartition&) = delete;
 void inspect() const;
 [[nodiscard]] std::filesystem::path membership(const std::filesystem::path& task) const;
 static void inspect(const std::filesystem::path& leaf, const CaptureCorePlacement&);
 [[nodiscard]] std::array<io::ScopedFd,2> migration_files(const std::filesystem::path& proc_task) const;
 void restore();
 [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
private:
 std::filesystem::path domain_, path_;
 CaptureCorePlacement placement_;
 CaptureHostSettings ancestors_;
 io::ScopedFd leaf_identity_;
 std::vector<std::pair<std::string,std::string>> leaf_settings_;
 bool enabled_controllers_ = false, created_ = false;
};

// One actual worker owns its cgroup, scheduler, stack and affinity through
// physical settlement. Admission and restoration run on that same thread.
class CaptureWorkerPlacement final {
public:
 CaptureWorkerPlacement(CaptureWorkerRole, int node, int camera_fd, const std::string& gpu_pci);
 ~CaptureWorkerPlacement();
 CaptureWorkerPlacement(const CaptureWorkerPlacement&) = delete;
 CaptureWorkerPlacement& operator=(const CaptureWorkerPlacement&) = delete;
 [[nodiscard]] int cpu() const noexcept { return cpu_; }
 void ready(std::uint64_t locked_bytes);
 // Seal device admission and release every supervisor reference before last close.
 void retire_stream();
 void leave();
private:
 struct State;
 std::unique_ptr<State> state_;
 int cpu_ = -1;
};
}  // namespace mmltk::common::system
