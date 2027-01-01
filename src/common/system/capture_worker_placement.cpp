#include "capture_worker_placement.h"
#include "capture_placement_protocol.h"
#include "cpu_affinity.h"
#include "execution_policy.h"
#include <sys/socket.h>
#include <sys/stat.h>
#include <span>
#include <vector>
#include <sys/un.h>
#include <unistd.h>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <system_error>
#include <utility>
#include <limits>

namespace mmltk::common::system {
namespace {
// ExecutionPolicyRequest derives the kernel scheduler from a positive priority.
static_assert(ExecutionPolicyRequest::scheduler_for_priority(capture_worker_scheduling.priority) ==
              capture_worker_scheduling.policy);

/// Exchange one placement request and validate the reply and descriptor count, translating entry or
/// readiness refusal to ENOTSUP.
int exchange(int fd, const CapturePlacementRequest& request, CapturePacketDescriptors& received) {
  send_capture_packet(fd, std::as_bytes(std::span(&request, 1)));
  CapturePlacementReply reply{};
  const auto count =
      receive_capture_packet(fd, std::as_writable_bytes(std::span(&reply, 1)), received);
  if (count != sizeof(reply))
    throw std::runtime_error("capture supervisor disconnected or returned incompatible placement");
  if (reply.cpu < 0) {
    std::string reason(reply.error.data(), strnlen(reply.error.data(), reply.error.size()));
    if (request.operation == CapturePlacementOperation::Enter ||
        request.operation == CapturePlacementOperation::Ready)
      throw std::system_error(ENOTSUP, std::generic_category(), reason);
    throw std::runtime_error(reason);
  }
  if (received.count != capture_reply_descriptors(request))
    throw std::runtime_error("capture migration descriptors unavailable");
  return reply.cpu;
}
}  // namespace

bool capture_partition_requested() noexcept {
  return std::getenv(capture_endpoint_variable) != nullptr;
}

/// Retain the resources needed to restore one capture worker on its original thread.
struct CaptureWorkerPlacement::State {
  /// Reuse the authenticated thread and device identity across placement transitions.
  CapturePlacementRequest request{};
  /// Effective CPU set saved before migration and reapplied on return to the original domain.
  std::vector<int> prior_affinity = allowed_cpu_set();
  /// Registration socket kept open until placement release.
  io::ScopedFd socket;
  /// Writable thread membership descriptor for returning to the application's original cgroup.
  io::ScopedFd origin;
  /// Monitor process leader exit until the registration is released normally.
  std::optional<CaptureLeaderExitWatch> leader_exit;
  /// Track whether returning to the original cgroup is still necessary.
  bool migrated = false;
  /// Retain the scheduling, affinity and NUMA changes until the worker leaves.
  std::optional<ScopedExecutionPolicy> policy;
  /// Keep the worker's stack locked on the selected node throughout admission.
  std::optional<LockedWorkerStack> stack;
};

CaptureWorkerPlacement::CaptureWorkerPlacement(CaptureWorkerRole role, int node, int camera,
                                               const std::string& pci, CaptureUsbFunction usb)
    : state_(std::make_unique<State>()) {
  auto& state = *state_;
  auto& request_ = state.request;
  const char* endpoint = std::getenv(capture_endpoint_variable);
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (!endpoint || !*endpoint || std::strlen(endpoint) >= sizeof(address.sun_path) - 1)
    throw std::runtime_error("capture requires its run supervisor");
  const auto length = std::strlen(endpoint);
  std::memcpy(address.sun_path + 1, endpoint, length);
  io::ScopedFd socket(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  if (socket.get() < 0 ||
      ::connect(socket.get(), reinterpret_cast<sockaddr*>(&address),
                static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + length)) != 0)
    throw std::system_error(errno, std::generic_category(), "connect capture supervisor");
  struct stat device{};
  if (::fstat(camera, &device) != 0)
    throw std::system_error(errno, std::generic_category(), "identify capture device");
  if (!S_ISCHR(device.st_mode) || pci.empty() || pci.size() >= request_.gpu_pci.size())
    throw std::invalid_argument("capture requires an opened camera and selected PCI GPU");
  request_.usb = usb;
  if (role != CaptureWorkerRole::Readiness)
    request_.usb.selected_video_fd = -1;
  request_.role = role;
  request_.tid = ::gettid();
  request_.node = node;
  request_.camera_fd = camera;
  pci.copy(request_.gpu_pci.data(), pci.size());
  state.leader_exit.emplace(socket.get());
  // Start on housekeeping before migration. The responder owns only its fd
  // and exits on last registration release or supervisor death.
  if (role == CaptureWorkerRole::Readiness)
    start_capture_process_watch(request_capture_process_watch(socket.get()));
  CapturePacketDescriptors received;
  cpu_ = exchange(socket.get(), request_, received);
  state.origin = std::move(received.files[1]);
  state.socket = std::move(socket);
  try {
    migrate_current_capture_thread(received.files[0].get());
    state.migrated = true;
    state.policy.emplace(
        ExecutionPolicyRequest{{cpu_},
                               role == CaptureWorkerRole::Readiness ? "capture" : "capture-writer",
                               0,
                               node,
                               -10,
                               false,
                               capture_worker_scheduling.priority});
    state.stack.emplace(node);
  } catch (...) {
    leave();
    throw;
  }
}

io::ScopedFd CaptureWorkerPlacement::ready(std::uint64_t locked_bytes) {
  auto& request_ = state_->request;
  if (!locked_bytes || !state_->stack || request_.tid != ::gettid())
    throw std::logic_error("capture worker must admit its own locked working storage");
  request_.operation = CapturePlacementOperation::Ready;
  request_.usb.selected_video_fd = -1;
  if (locked_bytes > std::numeric_limits<std::uint64_t>::max() - state_->stack->bytes())
    throw std::overflow_error("capture working set size overflow");
  request_.locked_bytes = locked_bytes + state_->stack->bytes();
  CapturePacketDescriptors received;
  if (exchange(state_->socket.get(), request_, received) != cpu_)
    throw std::runtime_error("capture worker changed assigned CPU");
  return std::move(received.files[0]);
}

void CaptureWorkerPlacement::retire_stream() {
  auto& request = state_->request;
  if (request.role != CaptureWorkerRole::Readiness || request.tid != ::gettid())
    throw std::logic_error("stream release requires the owning readiness worker");
  request.operation = CapturePlacementOperation::RetireStream;
  CapturePacketDescriptors received;
  exchange(state_->socket.get(), request, received);
}

void CaptureWorkerPlacement::leave() {
  if (!state_ || state_->socket.get() < 0)
    return;
  auto& request_ = state_->request;
  if (request_.tid != ::gettid())
    throw std::logic_error("capture placement released by another worker");
  state_->stack.reset();
  if (state_->policy)
    state_->policy->Restore();
  if (state_->migrated) {
    migrate_current_capture_thread(state_->origin.get());
    state_->migrated = false;
    set_thread_affinity(state_->prior_affinity);
  }
  auto socket = std::move(state_->socket);
  state_->leader_exit.reset();
  request_.operation = CapturePlacementOperation::Leave;
  CapturePacketDescriptors received;
  exchange(socket.get(), request_, received);
}

CaptureWorkerPlacement::~CaptureWorkerPlacement() {
  try {
    leave();
  } catch (const std::exception& error) {
    std::fprintf(stderr, "capture worker restoration: %s\n", error.what());
  }
}
}  // namespace mmltk::common::system
