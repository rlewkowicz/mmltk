#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include "common/io/scoped_fd.h"
#include "capture_worker_role.h"

namespace mmltk::common::system {
// A local, same-build SOCK_SEQPACKET protocol. Credentials come from the kernel.
// Enter names the opened file in the authenticated peer. Its reply transfers the
// two migration descriptors for this thread within its resource domain.
/// Supervisor exit status for unavailable admission, distinguished from a failure after capture
/// began.
inline constexpr int capture_admission_unavailable_exit = 77;
/// Environment key containing the abstract Unix socket name for this run's capture supervisor.
inline constexpr char capture_endpoint_variable[] = "MMLTK_CAPTURE_RT_SOCKET";
/// Environment key naming the directory containing the supervisor's placement evidence.
inline constexpr char capture_evidence_variable[] = "MMLTK_CAPTURE_RT_DIRECTORY";
/// Lifecycle step requested by a worker on its local registration channel.
enum class CapturePlacementOperation : std::uint8_t {
  /// Register the worker and obtain migration descriptors for the isolated leaf and original
  /// domain.
  Enter,
  /// Submit locked storage and request verification of affinity, scheduling and placement.
  Ready,
  /// Have the readiness owner stop new admissions and release supervisor device references.
  RetireStream,
  /// Release the worker registration after returning to the original domain.
  Leave
};

/// Same-build packet identifying an opened camera, its worker thread and the requested placement
/// transition.
struct CapturePlacementRequest final {
  /// Current transition, initially the request to enter the partition.
  CapturePlacementOperation operation{};
  /// Role whose reserved logical CPU the supervisor must assign.
  CaptureWorkerRole role{};
  /// Linux thread ID in the registering application process.
  int tid{};
  /// Requested NUMA node shared by the worker's CPU and memory placement.
  int node{};
  /// Open camera descriptor number in the authenticated peer, initially invalid.
  int camera_fd = -1;
  /// Null-terminated PCI address of the selected GPU in a 32-byte field.
  std::array<char, 32> gpu_pci{};
  /// Combined locked working storage and stack size in bytes reported at readiness.
  std::uint64_t locked_bytes{};
  /// USB control and stream identities supplied with the selected camera.
  CaptureUsbFunction usb{};
};

/// Expect two descriptors on entry and one for direct kernel-session readiness by the readiness
/// owner, otherwise none.
[[nodiscard]] constexpr std::size_t capture_reply_descriptors(
    const CapturePlacementRequest& request) noexcept {
  if (request.operation == CapturePlacementOperation::Enter)
    return 2;
  return request.operation == CapturePlacementOperation::Ready &&
                 request.role == CaptureWorkerRole::Readiness && request.usb.direct() &&
                 request.usb.kernel_session
             ? 1
             : 0;
}

/// Supervisor response carrying the assigned CPU or a bounded refusal reason.
struct CapturePlacementReply final {
  /// Assigned logical CPU, with negative values indicating rejection.
  int cpu = -1;
  /// Diagnostic bytes for a refused request, limited to the reply's fixed buffer.
  std::array<char, 224> error{};
};

/// Own the descriptors received with one placement packet.
struct CapturePacketDescriptors final {
  /// Up to two close-on-exec descriptors in transfer order.
  std::array<io::ScopedFd, 2> files;
  /// Number of occupied descriptor slots, initially zero.
  std::size_t count{};
};

/// Send the entire sequenced packet with at most two borrowed descriptors, retrying interruption
/// and throwing on incomplete delivery.
void send_capture_packet(int socket, std::span<const std::byte> message,
                         std::span<const int> descriptors = {});
/// Receive one packet and its descriptors, optionally reporting peer credentials. Return the byte
/// count or negative syscall result and throw on truncation.
std::ptrdiff_t receive_capture_packet(int socket, std::span<std::byte> message,
                                      CapturePacketDescriptors&, int* sender_pid = nullptr);
/// Move only the calling thread through the supplied cgroup membership descriptor or throw on an
/// incomplete command.
void migrate_current_capture_thread(int membership);

/// Ask the supervisor for a private process-liveness channel before the readiness worker enters.
/// The reply identifies the responder to exclude from workload observations.
struct CaptureProcessWatchRequest final {
  /// Thread ID requesting the process watch on its registration connection.
  int tid;
};

/// Identify the responding helper independently of other application work using a fresh supervisor
/// challenge.
struct CaptureProcessWatchReply final {
  /// Echo the supervisor's 64-bit challenge so it can match this reply to the current probe.
  std::uint64_t challenge;
  /// Thread ID the supervisor must exclude from independent workload observations.
  int responder_tid;
};

/// Notify the supervisor during group leader teardown even when other live threads delay the
/// leader's pidfd event.
class CaptureLeaderExitWatch final {
public:
  /// Arm thread-specific teardown on the process leader using a duplicate registration, doing
  /// nothing on other threads.
  explicit CaptureLeaderExitWatch(int registration);
  /// Disarm ordinary teardown without signaling an unexpected registration loss.
  ~CaptureLeaderExitWatch();
  /// Keep the thread-specific callback attached to a single watch object.
  CaptureLeaderExitWatch(const CaptureLeaderExitWatch&) = delete;
  /// Prevent replacement of a watch already associated with its registering thread.
  CaptureLeaderExitWatch& operator=(const CaptureLeaderExitWatch&) = delete;
  /// Remove the teardown key and release this owner's registration reference, tolerating repeated
  /// calls.
  void disarm() noexcept;

private:
  struct State;
  /// Retain the leader witness across handoff to a responder, or remain empty on nonleader threads.
  std::shared_ptr<State> state_;
  friend struct CaptureProcessResponder;
};

/// Send the responder socket with the readiness CPU grant and return the nonblocking supervisor
/// endpoint configured to receive credentials.
[[nodiscard]] io::ScopedFd grant_capture_process_watch(int registration, int readiness_cpu);
/// Request and take ownership of exactly one responder endpoint or throw on a refused or malformed
/// grant.
[[nodiscard]] io::ScopedFd request_capture_process_watch(int registration);
/// Consume the endpoint and wait for any local predecessor to exit. Start a responder and detach it
/// only after confirming its thread identity.
void start_capture_process_watch(io::ScopedFd endpoint);
/// Open an owned thread-specific pidfd for exit observation or throw when the kernel cannot provide
/// one.
[[nodiscard]] io::ScopedFd capture_thread_exit_event(int tid);
}  // namespace mmltk::common::system
