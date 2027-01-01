#include "device_dma_session.h"
#include "pch_std.h"
#include <cuda_runtime_api.h>
#include "pch_linux.h"
#include <sys/random.h>
#include <sys/time.h>
#include <sys/uio.h>
#include "common/io/event_fd.h"
#include "common/io/socket_message.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/cuda/device_inventory.h"
#include "frameworks/gpu/image/device_context.h"
#include "device_dma_pool.h"
#include "dma_backing.h"

namespace mmltk::frameworks::gpu {
namespace {
/// Owns control sockets and transferred descriptors while validating session messages.
using common::io::ScopedFd;
/// Distinguishes the descriptor exchange, borrower receipts and cooperative cancellation.
enum class Stage : std::uint32_t {
  /// Starts an invitation or identifies the descriptor set being offered.
  Offer = 0,
  /// Confirms that the child imported every offered pool.
  Imported = 1,
  /// Begins the bounded shutdown exchange after ordinary grant use ends.
  Retiring = 2,
  /// Confirms physical retirement of the borrowed mappings.
  Settled = 3,
  /// Requests cooperative shutdown without revoking live grants.
  Stop = 4
};

/// Binds each control message to its invitation and expected resource set.
struct Header final {
  /// Nonzero challenge identifying this child exchange.
  std::uint64_t incarnation{};
  /// Protocol revision required by both endpoints.
  std::uint32_t version = 3;
  /// Number of device backing and control descriptor pairs offered.
  std::uint32_t count{};
  /// Indicates that a local worker channel accompanies the invitation.
  std::uint32_t adjacent{};
  /// Indicates that the child will receive a result channel.
  std::uint32_t result{};
  /// Specifies the transition expected by the receiving endpoint.
  Stage stage = Stage::Offer;
  /// Checks all invitation fields and the exact receipt stage.
  bool operator==(const Header&) const = default;
};

/// Builds the cancellation packet for one specific invitation.
Header stop_command(std::uint64_t incarnation) noexcept {
  return {.incarnation = incarnation, .stage = Stage::Stop};
}

/// Raises the supplied protocol diagnostic when validation fails.
void require(bool value, const char* reason) {
  if (!value)
    throw std::runtime_error(reason);
}

/// Applies thirty-second send and receive deadlines to the control socket.
bool limit(int fd) noexcept {
  const timeval deadline{30, 0};
  return !::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &deadline, sizeof(deadline)) &&
         !::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline));
}

/// Parses an entire decimal invitation field or rejects malformed input.
template <class T>
T number(std::string_view value) {
  T result{};
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
  require(parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size(),
          "malformed DMA child invitation");
  return result;
}

/// Converts a send result to zero, the original system error or a packet length error.
int packet_status(ssize_t bytes, std::size_t expected) noexcept {
  if (bytes < 0)
    return errno;
  return static_cast<std::size_t>(bytes) == expected ? 0 : EPROTO;
}

/// Sends a fixed control header without raising a broken-pipe signal.
int send_packet(int fd, const Header& header) noexcept {
  return packet_status(::send(fd, &header, sizeof(header), MSG_NOSIGNAL), sizeof(header));
}

/// Transfers a backing record and its associated descriptors in one socket message.
template <class Record, std::size_t N>
int offer(int socket, Record backing, std::array<int, N> descriptors) noexcept {
  common::io::SocketMessage<CMSG_SPACE(sizeof(descriptors))> message(backing);
  common::io::write_socket_descriptors(*CMSG_FIRSTHDR(&message.header), descriptors);
  return packet_status(::sendmsg(socket, &message.header, MSG_NOSIGNAL), sizeof(backing));
}

/// Takes ownership of exactly the expected descriptors and rejects malformed or truncated offers.
template <std::size_t N, class Record>
std::array<ScopedFd, N> receive(int socket, Record& backing) {
  std::array<ScopedFd, N> result;
  common::io::SocketMessage<CMSG_SPACE(N * sizeof(int))> message(backing);
  const auto received = message.Receive(socket);
  std::size_t size = 0;
  if (received >= 0) {
    for (auto* header = CMSG_FIRSTHDR(&message.header); header;
         header = CMSG_NXTHDR(&message.header, header)) {
      if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS)
        continue;
      const auto count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      for (std::size_t i = 0; i < count; ++i) {
        int descriptor = -1;
        std::memcpy(&descriptor, CMSG_DATA(header) + i * sizeof(int), sizeof(int));
        ScopedFd owned(descriptor);
        if (size < result.size())
          result[size] = std::move(owned);
        ++size;
      }
    }
  }
  require(received == sizeof(backing) && !(message.header.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) &&
              size == result.size(),
          "DMA child descriptor count mismatch");
  return result;
}

/// Checks the invitation and child process credentials before releasing any descriptors.
std::optional<DeviceDmaRetirement> authentication_failure(int socket, int pid,
                                                          std::uint64_t incarnation) noexcept {
  Header request{};
  common::io::SocketMessage<CMSG_SPACE(sizeof(ucred))> message(request);
  const auto count = message.Receive(socket);
  auto* header = CMSG_FIRSTHDR(&message.header);
  if (count != sizeof(request) || (message.header.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) ||
      !header || header->cmsg_type != SCM_CREDENTIALS || header->cmsg_level != SOL_SOCKET ||
      header->cmsg_len != CMSG_LEN(sizeof(ucred)) || request != Header{incarnation})
    return DeviceDmaRetirement{false, "child challenge", count < 0 ? errno : 0};
  ucred peer{};
  std::memcpy(&peer, CMSG_DATA(header), sizeof(peer));
  if (peer.pid != pid || peer.uid != ::geteuid() || peer.gid != ::getegid())
    return DeviceDmaRetirement{false, "child credentials"};
  return {};
}
}  // namespace

std::string DeviceDmaRetirement::DescribeFailure() const {
  if (released)
    return {};
  std::string description = "DMA ";
  description += failed_operation;
  if (error_number)
    description += ", control error " + std::to_string(error_number);
  if (shared_error)
    description += ", shared device error " + std::to_string(shared_error);
  return description;
}

/// Keeps the offered resources and supervision thread alive through borrower retirement.
struct DeviceDmaChild::State final {
  /// Parent endpoint for challenges, descriptors and retirement receipts.
  ScopedFd owner;
  /// Endpoint inherited by the launched child and closed locally on attachment.
  ScopedFd child;
  /// Optional local worker channel retained until its offer succeeds.
  ScopedFd adjacent;
  /// Optional result channel transferred before pool descriptors.
  ScopedFd result;
  /// Event descriptor signaled when supervision detects an unsuccessful exchange.
  ScopedFd failed;
  /// Holds the handshake outcome, defaulting to failure before attachment.
  DeviceDmaRetirement retirement{.failed_operation = "attachment"};
  /// Identifies the launched process's unique invitation.
  std::uint64_t incarnation{};
  /// Pins the exact pool set offered to this child.
  std::vector<std::shared_ptr<DeviceDmaPool>> pools;
  /// Latches cancellation even before import acknowledgment.
  std::stop_source stop;
  /// Runs the receipt exchange independently of application work.
  std::jthread supervision;

  /// Shuts down outbound control traffic and joins active supervision before destroying
  /// descriptors.
  ~State() {
    // A reaped child has queued its final receipt or closed its socket. Wake a
    // broken handshake as well, without relying on a liveness timeout for reuse.
    if (supervision.joinable()) {
      ::shutdown(owner.get(), SHUT_WR);
      supervision.join();
    }
  }

  /// Authenticates the child, transfers descriptors and awaits bounded import and final settlement
  /// receipts.
  DeviceDmaRetirement Exchange(int pid, bool& sent) noexcept {
    const int socket = owner.get();
    if (const auto failure = authentication_failure(socket, pid, incarnation))
      return *failure;
    Header header{incarnation, 3, static_cast<std::uint32_t>(pools.size()), adjacent.get() >= 0,
                  result.get() >= 0};
    if (const int error = send_packet(socket, header))
      return {false, "offer", error};
    if (header.adjacent) {
      if (const int error = offer(socket, header, std::array{adjacent.get()}))
        return {false, "local channel offer", error};
      adjacent.reset();
    }
    if (header.result) {
      if (const int error = offer(socket, header, std::array{result.get()}))
        return {false, "result channel offer", error};
      result.reset();
    }
    for (const auto& pool : pools) {
      const int descriptor = pool->TryShareDescriptor();
      if (descriptor < 0)
        return {false, "backing registration"};
      if (const int error =
              offer(socket, pool->backing(), std::array{descriptor, pool->ControlDescriptor()}))
        return {false, "backing offer", error};
      sent = true;
    }
    const auto expect =
        [&](Stage stage, std::string_view receipt) noexcept -> std::optional<DeviceDmaRetirement> {
      header.stage = stage;
      Header packet{};
      ssize_t bytes;
      do {
        bytes = ::recv(socket, &packet, sizeof(packet), MSG_TRUNC);
      } while (bytes < 0 && errno == EINTR);
      if (bytes != sizeof(packet) || packet != header)
        return DeviceDmaRetirement{false, receipt, bytes < 0 ? errno : 0};
      return {};
    };
    // Import is bounded. No clock runs while the job owns its grants.
    if (const auto failure = expect(Stage::Imported, "import receipt"))
      return *failure;
    // The borrower has drained every offer. An early request now sends the
    // only remaining outbound packet. A retiring borrower may have closed its
    // read side, so only the receipts below determine whether reuse is safe.
    std::stop_callback cancel(stop.get_token(), [this] {
      const auto packet = stop_command(incarnation);
      while (::send(owner.get(), &packet, sizeof(packet), MSG_DONTWAIT | MSG_NOSIGNAL) < 0 &&
             errno == EINTR) {
      }
    });
    const timeval indefinite{};
    if (::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &indefinite, sizeof(indefinite)))
      return {false, "ownership wait", errno};
    if (const auto failure = expect(Stage::Retiring, "shutdown receipt"))
      return *failure;
    if (!limit(socket))
      return {false, "settlement deadline", errno};
    if (const auto failure = expect(Stage::Settled, "final settlement receipt"))
      return *failure;
    return {.released = true};
  }

  /// Signal supervision failure, retaining shared error details. Quarantine offered pools if any
  /// backing was sent without proven settlement.
  void Serve(int pid) noexcept {
    bool sent = false;
    retirement = Exchange(pid, sent);
    if (retirement.released)
      return;
    // Read the owner's live mappings before closing the channel or marking
    // every shared pool. A specific device error can outlive a nested worker.
    for (const auto& pool : pools) {
      const auto error = pool->SharedFailure();
      if (!error)
        continue;
      retirement.shared_error = error;
      if (error != cudaErrorUnknown)
        break;
    }
    result.reset();
    adjacent.reset();
    (void)common::io::signal_event_fd(failed.get());
    ::shutdown(owner.get(), SHUT_RDWR);
    if (sent)
      for (const auto& pool : pools)
        pool->Quarantine();
  }
};

DeviceDmaChild::DeviceDmaChild() noexcept = default;
DeviceDmaChild::DeviceDmaChild(DeviceDmaChild&&) noexcept = default;
DeviceDmaChild& DeviceDmaChild::operator=(DeviceDmaChild&&) noexcept = default;
DeviceDmaChild::~DeviceDmaChild() = default;

// CLEANUP-IGNORE: Independent nullable descriptor accessors; handshake and failure descriptors have distinct ownership.
int DeviceDmaChild::descriptor() const noexcept {
  return state_ ? state_->child.get() : -1;
}

int DeviceDmaChild::failure_fd() const noexcept {
  return state_ ? state_->failed.get() : -1;
}

void DeviceDmaChild::Attach(int pid) {
  if (!state_)
    return;
  require(pid > 0 && descriptor() >= 0, "invalid DMA child attachment");
  state_->child.reset();
  state_->supervision = std::jthread([state = state_.get(), pid] { state->Serve(pid); });
}

void DeviceDmaChild::RequestStop() noexcept {
  if (state_)
    state_->stop.request_stop();
}

DeviceDmaRetirement DeviceDmaChild::Retired() noexcept {
  if (!state_)
    return {.released = true};
  if (state_->supervision.joinable())
    state_->supervision.join();
  return state_->retirement;
}

ScopedFd DeviceDmaSession::TakeLocalChannel() noexcept {
  return std::move(adjacent_);
}

DeviceDmaChild DeviceDmaSession::PrepareChild(std::vector<std::string>& argv, ScopedFd adjacent,
                                              ScopedFd result) const {
  require(!argv.empty(), "empty DMA child command");
  DeviceDmaChild child;
  auto& state = *(child.state_ = std::make_unique<DeviceDmaChild::State>());
  int sockets[2]{};
  require(!::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets),
          "DMA child socketpair failed");
  state.adjacent = std::move(adjacent);
  state.result = std::move(result);
  state.owner.reset(sockets[0]);
  state.child.reset(sockets[1]);
  state.failed.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
  require(state.failed.get() >= 0, "DMA failure notification unavailable");
  require(limit(sockets[0]) && limit(sockets[1]), "DMA control deadline failed");
  const int enabled = 1;
  require(!::setsockopt(sockets[0], SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)),
          "DMA child credentials unavailable");
  require(
      ::getrandom(&state.incarnation, sizeof(state.incarnation), 0) == sizeof(state.incarnation) &&
          state.incarnation,
      "DMA incarnation generation failed");
  for (const auto& pool : pools_) {
    const auto capability = pool->Recheck();
    if (capability.state != DmaState::Revoked && pool->available())
      state.pools.push_back(pool);
    else if (pool == pools_.front())
      throw std::runtime_error("application disk queue owner unavailable: " +
                               pool->capability().reason);
  }
  argv.insert(argv.begin() + 1, std::string(kInheritance) + std::to_string(sockets[1]) + "," +
                                    std::to_string(state.incarnation));
  return child;
}

DeviceDmaSession& DeviceDmaSession::Application(std::string_view inherited) {
  bool installed = false;
  static DeviceDmaSession session((installed = true, inherited));
  if (!inherited.empty() && !installed)
    throw std::logic_error("source inheritance after application startup");
  return session;
}

DeviceDmaSession::DeviceDmaSession(std::string_view inherited) {
  Header header;
  if (!inherited.empty()) {
    const auto comma = inherited.find(',');
    require(comma != std::string_view::npos, "missing DMA child incarnation");
    const auto fd = number<int>(inherited.substr(0, comma));
    incarnation_ = number<std::uint64_t>(inherited.substr(comma + 1));
    require(fd > STDERR_FILENO && incarnation_ && !::fcntl(fd, F_SETFD, FD_CLOEXEC),
            "invalid DMA parent descriptor");
    parent_.reset(fd);
    int type{};
    socklen_t bytes = sizeof(type);
    require(!::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &bytes) && type == SOCK_SEQPACKET &&
                bytes == sizeof(type),
            "invalid DMA control channel");
    require(limit(fd), "DMA control deadline failed");
    ucred peer{};
    bytes = sizeof(peer);
    require(!::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &bytes) && bytes == sizeof(peer) &&
                peer.pid == ::getppid() && peer.uid == ::geteuid() && peer.gid == ::getegid(),
            "DMA parent credentials changed");
    require(!send_packet(fd, Header{incarnation_}), "DMA child packet failed");
    require(::recv(fd, &header, sizeof(header), MSG_TRUNC) == sizeof(header) &&
                header.incarnation == incarnation_ && header.version == 3 &&
                header.count <= kCudaDeviceCapacity && header.adjacent <= 1 && header.result <= 1 &&
                header.stage == Stage::Offer,
            "invalid DMA offer");
    if (header.adjacent) {
      Header packet;
      auto peer_channel = receive<1>(fd, packet);
      require(packet == header, "local worker channel belongs to another invitation");
      adjacent_ = std::move(peer_channel.front());
      has_adjacent_ = true;
    }
    if (header.result) {
      Header packet;
      auto result = receive<1>(fd, packet);
      require(packet == header, "worker result channel belongs to another invitation");
      result_ = std::move(result.front());
    }
  }
  std::vector<CudaDeviceFact> devices;
  try {
    devices = discover_cuda_devices();
  } catch (const std::exception& error) {
    if (header.count)
      throw;
    DmaCapability failed;
    failed.reason = std::string(error.what()).substr(0, 512);
    facts_.push_back(std::move(failed));
  }
  for (const auto& device : devices)
    facts_.push_back(inspect_dma_exporter(device.ordinal));
  std::set<std::string> unique;
  if (inherited.empty()) {
    for (const auto& device : devices) {
      auto& facts = facts_.at(static_cast<std::size_t>(device.ordinal));
      try {
        require(unique.insert(facts.identity.gpu_uuid).second, "duplicate physical DMA device");
        auto pool = std::shared_ptr<DeviceDmaPool>(new DeviceDmaPool(device.ordinal, facts));
        facts = pool->capability();
        pools_.push_back(std::move(pool));
      } catch (const std::exception& error) {
        facts.state = DmaState::Refused;
        facts.reason = std::string(error.what()).substr(0, 512);
      }
    }
  } else {
    for (std::uint32_t i = 0; i < header.count; ++i) {
      DmaBacking backing;
      auto descriptors = receive<2>(parent_.get(), backing);
      const auto ordinal = resolve_device_uuid(backing.uuid);
      auto& facts = facts_.at(static_cast<std::size_t>(ordinal));
      require((backing.kind == SourceBacking::CudaAllocation ||
               facts.state == DmaState::CheckPending) &&
                  unique.insert(facts.identity.gpu_uuid).second,
              "unverified or duplicate DMA offer");
      if (backing.kind == SourceBacking::CudaAllocation && facts.state == DmaState::CheckPending) {
        facts.state = DmaState::Refused;
        facts.reason = "parent selected a legacy CUDA source backing at startup";
      }
      auto pool = std::shared_ptr<DeviceDmaPool>(new DeviceDmaPool(
          ordinal, facts, &backing, std::move(descriptors[0]), std::move(descriptors[1])));
      facts = pool->capability();
      pools_.push_back(std::move(pool));
    }
    for (auto& facts : facts_)
      if (facts.state == DmaState::CheckPending && !facts.resident_bytes) {
        facts.state = DmaState::Refused;
        facts.reason = "parent did not admit this physical device";
      }
    header.stage = Stage::Imported;
    require(!send_packet(parent_.get(), header), "DMA child packet failed");
    // Endpoint loss cannot prove retirement. Revoke every local alias while
    // retaining physical custody, even if this borrower is a nested launcher.
    const timeval indefinite{};
    require(!::setsockopt(parent_.get(), SOL_SOCKET, SO_RCVTIMEO, &indefinite, sizeof(indefinite)),
            "DMA parent monitoring unavailable");
    watch_parent_ = std::jthread([this](std::stop_token stop) {
      while (!stop.stop_requested()) {
        Header packet{};
        ssize_t count;
        do {
          count = ::recv(parent_.get(), &packet, sizeof(packet), MSG_TRUNC);
        } while (count < 0 && errno == EINTR);
        if (stop.stop_requested())
          return;
        if (count == sizeof(packet) && packet == stop_command(incarnation_)) {
          stop_.request_stop();
          continue;
        }
        lost_.request_stop();
        for (const auto& pool : pools_)
          pool->Quarantine();
        return;
      }
    });
  }
  if (!pools_.empty()) {
    auto& root = *pools_.front();
    for (std::size_t i = 0; i < root.disk_devices_.size(); ++i)
      root.disk_devices_[i] = static_cast<unsigned>(pools_[i % pools_.size()]->context().device());
    for (std::size_t i = 1; i < pools_.size(); ++i)
      pools_[i]->disk_owner_ = pools_.front();
  }
}

DeviceDmaSession::~DeviceDmaSession() noexcept {
  Shutdown();
}

void DeviceDmaSession::Shutdown() noexcept {
  if (watch_parent_.joinable()) {
    watch_parent_.request_stop();
    ::shutdown(parent_.get(), SHUT_RD);
    watch_parent_.join();
  }
  Header settled{
    incarnation_,   3, static_cast<std::uint32_t>(pools_.size()), has_adjacent_, result_.get() >= 0,
    Stage::Retiring};
  bool complete = true;
  if (parent_.get() >= 0) {
    complete = !send_packet(parent_.get(), settled);
    // Borrowers on other devices hold the common controller budget. Settle
    // them first and relinquish only these internal references before
    // testing exclusive ownership of the first device.
    for (auto index = pools_.size(); index;) {
      const auto& pool = pools_[--index];
      if (pool.use_count() != 1) {
        pool->Quarantine();
        complete = false;
      } else if (pool->Settle())
        pool->disk_owner_.reset();
      else
        complete = false;
    }
  }
  pools_.clear();
  settled.stage = Stage::Settled;
  if (parent_.get() >= 0 && complete)
    static_cast<void>(send_packet(parent_.get(), settled));
  parent_.reset();
}

std::vector<DmaCapability> DeviceDmaSession::devices() const {
  auto result = facts_;
  for (const auto& pool : pools_)
    result.at(static_cast<std::size_t>(pool->context().device())) = pool->capability();
  return result;
}

DeviceDmaPool* DeviceDmaSession::Find(int device) const noexcept {
  for (const auto& pool : pools_)
    if (pool->context().device() == device)
      return pool.get();
  return nullptr;
}
}  // namespace mmltk::frameworks::gpu
