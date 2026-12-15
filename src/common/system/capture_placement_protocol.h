#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include "src/common/io/scoped_fd.h"
#include "src/common/system/capture_worker_role.h"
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
 CaptureUsbFunction usb{};
};
[[nodiscard]] constexpr std::size_t capture_reply_descriptors(const CapturePlacementRequest& request) noexcept {
 if (request.operation == CapturePlacementOperation::Enter) return 2;
 return request.operation == CapturePlacementOperation::Ready && request.role == CaptureWorkerRole::Readiness &&
        request.usb.direct() && request.usb.kernel_session ? 1 : 0;
}
struct CapturePlacementReply final {
 int cpu = -1;
 std::array<char, 224> error{};
};
// Descriptor custody is transferred with the same sequenced packet as the typed message.
struct CapturePacketDescriptors final {
 std::array<io::ScopedFd, 2> files;
 std::size_t count{};
};
void send_capture_packet(int socket, std::span<const std::byte> message, std::span<const int> descriptors = {});
std::ptrdiff_t receive_capture_packet(int socket, std::span<std::byte> message, CapturePacketDescriptors&, int* sender_pid = nullptr);
void migrate_current_capture_thread(int membership);
// Before readiness Enter, the supervisor grants a private sequenced socket to
// the enrolled process. A fresh reply identifies the responder to exclude
// from the supervisor's independent workload observation.
struct CaptureProcessWatchRequest final {
 int tid;
};
struct CaptureProcessWatchReply final {
 std::uint64_t challenge;
 int responder_tid;
};
// Linux can delay a group leader's thread-pidfd event until its last sibling
// exits. Its POSIX thread teardown wakes the same registration's loss path.
class CaptureLeaderExitWatch final {
public:
 explicit CaptureLeaderExitWatch(int registration);
 ~CaptureLeaderExitWatch();
 CaptureLeaderExitWatch(const CaptureLeaderExitWatch&) = delete;
 CaptureLeaderExitWatch& operator=(const CaptureLeaderExitWatch&) = delete;
 void disarm() noexcept;

private:
 struct State;
 std::shared_ptr<State> state_;
 friend struct CaptureProcessResponder;
};
[[nodiscard]] io::ScopedFd grant_capture_process_watch(int registration, int readiness_cpu);
[[nodiscard]] io::ScopedFd request_capture_process_watch(int registration);
void start_capture_process_watch(io::ScopedFd endpoint);
[[nodiscard]] io::ScopedFd capture_thread_exit_event(int tid);
}  // namespace mmltk::common::system
