#include "device_dma_session.h"
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <set>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <stop_token>
#include <utility>
#include <sys/random.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>
#include "src/common/io/event_fd.h"
#include "src/common/io/socket_message.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/frameworks/gpu/cuda/device_inventory.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
namespace mmltk::frameworks::gpu {
namespace {
using common::io::ScopedFd;
struct Header final {
 std::uint64_t incarnation{};
 std::uint32_t version = 3;
 std::uint32_t count{};
 std::uint32_t adjacent{}, result{}, stage{};
 bool operator==(const Header&) const = default;
};
void require(bool value, const char* reason) {
 if (!value) throw std::runtime_error(reason);
}
void limit(int fd) {
 const timeval deadline{30, 0};
 require(!::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &deadline, sizeof(deadline)) && !::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline)), "DMA control deadline failed");
}
template <class T>
T number(std::string_view value) {
 T result{};
 const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
 require(parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size(), "malformed DMA child invitation");
 return result;
}
void send_packet(int fd, const Header& header) { require(::send(fd, &header, sizeof(header), MSG_NOSIGNAL) == sizeof(header), "DMA child packet failed"); }
template <class Record, std::size_t N>
void offer(int socket, Record backing, std::array<int, N> descriptors) {
 alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(descriptors))> ancillary{};
 iovec vector{&backing, sizeof(backing)};
 msghdr message{};
 message.msg_iov = &vector;
 message.msg_iovlen = 1;
 message.msg_control = ancillary.data();
 message.msg_controllen = ancillary.size();
 common::io::write_socket_descriptors(*CMSG_FIRSTHDR(&message), descriptors);
 require(::sendmsg(socket, &message, MSG_NOSIGNAL) == sizeof(backing), "DMA backing exchange failed");
}
template <std::size_t N, class Record>
std::array<ScopedFd, N> receive(int socket, Record& backing) {
 std::array<ScopedFd, N> result;
 alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(N * sizeof(int))> ancillary{};
 iovec vector{&backing, sizeof(backing)};
 msghdr message{};
 message.msg_iov = &vector;
 message.msg_iovlen = 1;
 message.msg_control = ancillary.data();
 message.msg_controllen = ancillary.size();
 const auto received = ::recvmsg(socket, &message, MSG_CMSG_CLOEXEC);
 std::size_t size = 0;
 if (received >= 0) {
  for (auto* header = CMSG_FIRSTHDR(&message); header; header = CMSG_NXTHDR(&message, header)) {
   if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) continue;
   const auto count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
   for (std::size_t i = 0; i < count; ++i) {
    int descriptor = -1;
    std::memcpy(&descriptor, CMSG_DATA(header) + i * sizeof(int), sizeof(int));
    ScopedFd owned(descriptor);
    if (size < result.size()) result[size] = std::move(owned);
    ++size;
   }
  }
 }
 require(received == sizeof(backing) && !(message.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) && size == result.size(), "DMA child descriptor count mismatch");
 return result;
}
void authenticate(int socket, int pid, std::uint64_t incarnation) {
 Header request{};
 alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(sizeof(ucred))> ancillary{};
 iovec vector{&request, sizeof(request)};
 msghdr message{};
 message.msg_iov = &vector;
 message.msg_iovlen = 1;
 message.msg_control = ancillary.data();
 message.msg_controllen = ancillary.size();
 const auto count = ::recvmsg(socket, &message, MSG_CMSG_CLOEXEC);
 auto* header = CMSG_FIRSTHDR(&message);
 require(count == sizeof(request) && !(message.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) && header && header->cmsg_type == SCM_CREDENTIALS && header->cmsg_level == SOL_SOCKET &&
          header->cmsg_len == CMSG_LEN(sizeof(ucred)) && request == Header{incarnation},
  "invalid DMA child challenge");
 ucred peer{};
 std::memcpy(&peer, CMSG_DATA(header), sizeof(peer));
 require(peer.pid == pid && peer.uid == ::geteuid() && peer.gid == ::getegid(), "unexpected DMA child credentials");
}
}  // namespace
struct DeviceDmaChild::State final {
 ScopedFd owner, child, adjacent, result, failed;
 bool retired{};
 std::uint64_t incarnation{};
 std::vector<std::shared_ptr<DeviceDmaPool>> pools;
 std::jthread supervision;
 ~State() {
  // A reaped child has queued its final receipt or closed its socket. Wake a
  // broken handshake as well, without relying on a liveness timeout for reuse.
  if (supervision.joinable()) {
   ::shutdown(owner.get(), SHUT_WR);
   supervision.join();
  }
 }
 void Serve(int pid) noexcept {
  bool sent = false;
  try {
   authenticate(owner.get(), pid, incarnation);
   Header header{incarnation, 3, static_cast<std::uint32_t>(pools.size()), adjacent.get() >= 0, result.get() >= 0};
   send_packet(owner.get(), header);
   if (header.adjacent) {
    offer(owner.get(), header, std::array{adjacent.get()});
    adjacent.reset();
   }
   if (header.result) {
    offer(owner.get(), header, std::array{result.get()});
    result.reset();
   }
   for (const auto& pool : pools) {
    offer(owner.get(), pool->backing(), std::array{pool->ShareDescriptor(), pool->ControlDescriptor()});
    sent = true;
   }
   const auto expect = [&](std::uint32_t stage) {
    header.stage = stage;
    Header packet{};
    ssize_t bytes;
    do { bytes = ::recv(owner.get(), &packet, sizeof(packet), MSG_TRUNC); } while (bytes < 0 && errno == EINTR);
    require(bytes == sizeof(packet) && packet == header, "missing DMA borrower acknowledgment");
   };
   expect(1);  // Import is bounded. No clock runs while the job owns its grants.
   const timeval indefinite{};
   require(!::setsockopt(owner.get(), SOL_SOCKET, SO_RCVTIMEO, &indefinite, sizeof(indefinite)), "DMA retirement wait failed");
   expect(2);
   limit(owner.get());
   expect(3);  // Retirement is separately bounded.
   retired = true;
  } catch (...) {
   result.reset();
   adjacent.reset();
   (void)common::io::signal_event_fd(failed.get());
   ::shutdown(owner.get(), SHUT_RDWR);
   if (sent)
    for (const auto& pool : pools) pool->Quarantine();
  }
 }
};
DeviceDmaChild::DeviceDmaChild() noexcept = default;
DeviceDmaChild::DeviceDmaChild(DeviceDmaChild&&) noexcept = default;
DeviceDmaChild& DeviceDmaChild::operator=(DeviceDmaChild&&) noexcept = default;
DeviceDmaChild::~DeviceDmaChild() = default;
int DeviceDmaChild::descriptor() const noexcept { return state_ ? state_->child.get() : -1; }
int DeviceDmaChild::failure_fd() const noexcept { return state_ ? state_->failed.get() : -1; }
void DeviceDmaChild::Attach(int pid) {
 if (!state_) return;
 require(pid > 0 && descriptor() >= 0, "invalid DMA child attachment");
 state_->child.reset();
 state_->supervision = std::jthread([state = state_.get(), pid] { state->Serve(pid); });
}
bool DeviceDmaChild::Retired() noexcept {
 if (!state_) return true;
 if (state_->supervision.joinable()) state_->supervision.join();
 return state_->retired;
}
ScopedFd DeviceDmaSession::TakeLocalChannel() noexcept { return std::move(adjacent_); }
DeviceDmaChild DeviceDmaSession::PrepareChild(std::vector<std::string>& argv, ScopedFd adjacent, ScopedFd result) const {
 require(!argv.empty(), "empty DMA child command");
 DeviceDmaChild child;
 auto& state = *(child.state_ = std::make_unique<DeviceDmaChild::State>());
 int sockets[2]{};
 require(!::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sockets), "DMA child socketpair failed");
 state.adjacent = std::move(adjacent);
 state.result = std::move(result);
 state.owner.reset(sockets[0]);
 state.child.reset(sockets[1]);
 state.failed.reset(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
 require(state.failed.get() >= 0, "DMA failure notification unavailable");
 limit(sockets[0]);
 limit(sockets[1]);
 const int enabled = 1;
 require(!::setsockopt(sockets[0], SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)), "DMA child credentials unavailable");
 require(::getrandom(&state.incarnation, sizeof(state.incarnation), 0) == sizeof(state.incarnation) && state.incarnation, "DMA incarnation generation failed");
 for (const auto& pool : pools_) {
  if (pool->Recheck().state != DmaState::Revoked && pool->available())
   state.pools.push_back(pool);
  else if (pool == pools_.front())
   throw std::runtime_error("application disk queue owner unavailable");
 }
 argv.insert(argv.begin() + 1, std::string(kInheritance) + std::to_string(sockets[1]) + "," + std::to_string(state.incarnation));
 return child;
}
DeviceDmaSession& DeviceDmaSession::Application(std::string_view inherited) {
 bool installed = false;
 static DeviceDmaSession session((installed = true, inherited));
 if (!inherited.empty() && !installed) throw std::logic_error("source inheritance after application startup");
 return session;
}
DeviceDmaSession::DeviceDmaSession(std::string_view inherited) {
 Header header;
 if (!inherited.empty()) {
  const auto comma = inherited.find(',');
  require(comma != std::string_view::npos, "missing DMA child incarnation");
  const auto fd = number<int>(inherited.substr(0, comma));
  incarnation_ = number<std::uint64_t>(inherited.substr(comma + 1));
  require(fd > STDERR_FILENO && incarnation_ && !::fcntl(fd, F_SETFD, FD_CLOEXEC), "invalid DMA parent descriptor");
  parent_.reset(fd);
  int type{};
  socklen_t bytes = sizeof(type);
  require(!::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &bytes) && type == SOCK_SEQPACKET && bytes == sizeof(type), "invalid DMA control channel");
  limit(fd);
  ucred peer{};
  bytes = sizeof(peer);
  require(!::getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &bytes) && bytes == sizeof(peer) && peer.pid == ::getppid() && peer.uid == ::geteuid() && peer.gid == ::getegid(),
   "DMA parent credentials changed");
  send_packet(fd, Header{incarnation_});
  require(::recv(fd, &header, sizeof(header), MSG_TRUNC) == sizeof(header) && header.incarnation == incarnation_ && header.version == 3 && header.count <= kCudaDeviceCapacity &&
           header.adjacent <= 1 && header.result <= 1 && !header.stage,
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
  if (header.count) throw;
  DmaCapability failed;
  failed.reason = std::string(error.what()).substr(0, 512);
  facts_.push_back(std::move(failed));
 }
 for (const auto& device : devices) facts_.push_back(inspect_dma_exporter(device.ordinal));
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
   require((backing.kind == SourceBacking::CudaAllocation || facts.state == DmaState::CheckPending) && unique.insert(facts.identity.gpu_uuid).second, "unverified or duplicate DMA offer");
   if (backing.kind == SourceBacking::CudaAllocation && facts.state == DmaState::CheckPending) {
    facts.state = DmaState::Refused;
    facts.reason = "parent selected a legacy CUDA source backing at startup";
   }
   auto pool = std::shared_ptr<DeviceDmaPool>(new DeviceDmaPool(ordinal, facts, &backing, std::move(descriptors[0]), std::move(descriptors[1])));
   facts = pool->capability();
   pools_.push_back(std::move(pool));
  }
  for (auto& facts : facts_)
   if (facts.state == DmaState::CheckPending && !facts.resident_bytes) {
    facts.state = DmaState::Refused;
    facts.reason = "parent did not admit this physical device";
   }
  header.stage = 1;
  send_packet(parent_.get(), header);
  // Endpoint loss cannot prove retirement. Revoke every local alias while
  // retaining physical custody, even if this borrower is a nested launcher.
  const timeval indefinite{};
  require(!::setsockopt(parent_.get(), SOL_SOCKET, SO_RCVTIMEO, &indefinite, sizeof(indefinite)), "DMA parent monitoring unavailable");
  watch_parent_ = std::jthread([this](std::stop_token stop) {
   char byte{};
   ssize_t count;
   do { count = ::recv(parent_.get(), &byte, sizeof(byte), 0); } while (count < 0 && errno == EINTR);
   if (!stop.stop_requested()) {
    lost_.request_stop();
    for (const auto& pool : pools_) pool->Quarantine();
   }
  });
 }
 if (!pools_.empty()) {
  auto& root = *pools_.front();
  for (std::size_t i = 0; i < root.disk_devices_.size(); ++i) root.disk_devices_[i] = static_cast<unsigned>(pools_[i % pools_.size()]->context().device());
  for (std::size_t i = 1; i < pools_.size(); ++i) pools_[i]->disk_owner_ = pools_.front();
 }
}
DeviceDmaSession::~DeviceDmaSession() noexcept {
 if (watch_parent_.joinable()) {
  watch_parent_.request_stop();
  ::shutdown(parent_.get(), SHUT_RD);
  watch_parent_.join();
 }
 Header settled{incarnation_, 3, static_cast<std::uint32_t>(pools_.size()), has_adjacent_, result_.get() >= 0, 2};
 bool complete = true;
 if (parent_.get() >= 0) {
  complete = ::send(parent_.get(), &settled, sizeof(settled), MSG_NOSIGNAL) == sizeof(settled);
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
 settled.stage = 3;
 if (parent_.get() >= 0 && complete) static_cast<void>(::send(parent_.get(), &settled, sizeof(settled), MSG_NOSIGNAL));
}
std::vector<DmaCapability> DeviceDmaSession::devices() const {
 auto result = facts_;
 for (const auto& pool : pools_) result.at(static_cast<std::size_t>(pool->context().device())) = pool->capability();
 return result;
}
DeviceDmaPool* DeviceDmaSession::Find(int device) const noexcept {
 for (const auto& pool : pools_)
  if (pool->context().device() == device) return pool.get();
 return nullptr;
}
}  // namespace mmltk::frameworks::gpu
