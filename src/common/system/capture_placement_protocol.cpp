#include "capture_placement_protocol.h"
#include "common/io/poll.h"
#include "common/io/socket_message.h"
#include <atomic>
#include <cerrno>
#include <exception>
#include <fcntl.h>
#include <latch>
#include <poll.h>
#include <thread>
#include <sys/syscall.h>
#include <cstring>
#include <stdexcept>
#include <pthread.h>
#include <string>
#include <system_error>
#include <utility>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

namespace mmltk::common::system {
void send_capture_packet(int socket, std::span<const std::byte> message,
                         std::span<const int> descriptors) {
  if (descriptors.size() > 2)
    throw std::invalid_argument("too many capture packet descriptors");
  iovec vector{const_cast<std::byte*>(message.data()), message.size()};
  alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(2 * sizeof(int))> control{};
  msghdr header{};
  header.msg_iov = &vector;
  header.msg_iovlen = 1;
  if (!descriptors.empty()) {
    header.msg_control = control.data();
    header.msg_controllen = CMSG_SPACE(descriptors.size_bytes());
    io::write_socket_descriptors(*CMSG_FIRSTHDR(&header), descriptors);
  }
  ssize_t n;
  do {
    n = ::sendmsg(socket, &header, MSG_NOSIGNAL);
  } while (n < 0 && errno == EINTR);
  if (n != static_cast<ssize_t>(message.size()))
    throw std::system_error(errno, std::generic_category(), "send capture placement packet");
}

std::ptrdiff_t receive_capture_packet(int socket, std::span<std::byte> message,
                                      CapturePacketDescriptors& descriptors, int* sender_pid) {
  iovec vector{message.data(), message.size()};
  alignas(cmsghdr) std::array<std::byte, CMSG_SPACE(2 * sizeof(int)) + CMSG_SPACE(sizeof(ucred))>
      control{};
  msghdr header{};
  header.msg_iov = &vector;
  header.msg_iovlen = 1;
  header.msg_control = control.data();
  header.msg_controllen = sender_pid ? control.size() : CMSG_SPACE(2 * sizeof(int));
  if (sender_pid)
    *sender_pid = -1;
  ssize_t n;
  do {
    n = ::recvmsg(socket, &header, MSG_CMSG_CLOEXEC | MSG_TRUNC);
  } while (n < 0 && errno == EINTR);
  if (n < 0)
    return n;
  for (auto* entry = CMSG_FIRSTHDR(&header); entry; entry = CMSG_NXTHDR(&header, entry)) {
    if (sender_pid && entry->cmsg_level == SOL_SOCKET && entry->cmsg_type == SCM_CREDENTIALS &&
        entry->cmsg_len == CMSG_LEN(sizeof(ucred))) {
      ucred peer{};
      std::memcpy(&peer, CMSG_DATA(entry), sizeof(peer));
      *sender_pid = peer.pid;
    }
    if (entry->cmsg_level != SOL_SOCKET || entry->cmsg_type != SCM_RIGHTS)
      continue;
    const auto bytes = entry->cmsg_len - CMSG_LEN(0);
    for (std::size_t offset = 0; offset + sizeof(int) <= bytes; offset += sizeof(int)) {
      int fd;
      std::memcpy(&fd, CMSG_DATA(entry) + offset, sizeof(fd));
      io::ScopedFd owned(fd);
      if (descriptors.count < descriptors.files.size())
        descriptors.files[descriptors.count++] = std::move(owned);
    }
  }
  if (header.msg_flags & (MSG_CTRUNC | MSG_TRUNC))
    throw std::runtime_error("truncated capture placement packet");
  return n;
}

io::ScopedFd grant_capture_process_watch(int registration, int readiness_cpu) {
  int pair[2];
  if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0)
    throw std::system_error(errno, std::generic_category(), "create capture process watch");
  io::ScopedFd supervisor(pair[0]), responder(pair[1]);
  if (::fcntl(supervisor.get(), F_SETFL, O_NONBLOCK) < 0)
    throw std::system_error(errno, std::generic_category(), "configure capture process watch");
  const int enabled = 1;
  if (::setsockopt(supervisor.get(), SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)) < 0)
    throw std::system_error(errno, std::generic_category(),
                            "authenticate capture process responses");
  const CapturePlacementReply grant{.cpu = readiness_cpu};
  send_capture_packet(registration, std::as_bytes(std::span(&grant, 1)), std::span(&pair[1], 1));
  return supervisor;
}

io::ScopedFd request_capture_process_watch(int registration) {
  const CaptureProcessWatchRequest request{::gettid()};
  send_capture_packet(registration, std::as_bytes(std::span(&request, 1)));
  CapturePlacementReply grant{};
  CapturePacketDescriptors received;
  if (receive_capture_packet(registration, std::as_writable_bytes(std::span(&grant, 1)),
                             received) != sizeof(grant))
    throw std::runtime_error("capture process watch unavailable");
  if (grant.cpu < 0)
    throw std::runtime_error(
        std::string(grant.error.data(), strnlen(grant.error.data(), grant.error.size())));
  if (received.count != 1)
    throw std::runtime_error("capture process watch descriptor unavailable");
  return std::move(received.files[0]);
}

/// Share the leader's registration and exit witness with a responder that may outlive thread
/// teardown.
struct CaptureLeaderExitWatch::State {
  /// Creating process ID used to reject inherited watches after a fork.
  const pid_t pid = ::getpid();
  /// Duplicate of the registration socket retained for signaling loss of the leader.
  io::ScopedFd registration;
  /// Thread-specific key whose destructor observes POSIX leader teardown.
  pthread_key_t key{};
  /// Robust mutex held through leader exit so a responder can observe kernel owner death.
  pthread_mutex_t death{};

  /// Duplicate the supplied socket with close-on-exec and initialize a robust mutex, throwing if
  /// either step fails.
  explicit State(int socket) : registration(::fcntl(socket, F_DUPFD_CLOEXEC, 0)) {
    if (registration.get() < 0)
      throw std::system_error(errno, std::generic_category(), "retain capture leader registration");
    pthread_mutexattr_t attributes;
    int error = ::pthread_mutexattr_init(&attributes);
    if (!error) {
      error = ::pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST);
      if (!error)
        error = ::pthread_mutex_init(&death, &attributes);
      ::pthread_mutexattr_destroy(&attributes);
    }
    if (error)
      throw std::system_error(error, std::generic_category(),
                              "prepare capture leader exit witness");
  }

  /// Destroy the exit witness once neither the leader nor the responder retains its state.
  ~State() { ::pthread_mutex_destroy(&death); }
};

/// Coordinate a detached supervisor responder with predecessor exit and any pending group leader
/// departure.
struct CaptureProcessResponder final {
  // One predecessor identity per process, including a start still opening its
  // thread pidfd. Only an enrolled leader entering POSIX teardown publishes
  // a robust owner-death witness on its current responder.
  /// Most recently started responder, published before its thread identity becomes available.
  inline static std::atomic<std::shared_ptr<CaptureProcessResponder>> latest;
  /// Identify the process owning this responder so a child ignores inherited state.
  const pid_t pid = ::getpid();
  /// Linux thread ID returned alongside each supervisor challenge.
  int tid{};
  /// Owned thread pidfd allowing the next responder to wait for actual exit.
  io::ScopedFd thread;
  /// Release startup waiters once thread identity has been established or acquisition failed.
  std::latch identified{1};
  /// Carry thread startup failure back to the caller waiting on identification.
  std::exception_ptr failure;
  /// Hold the departing leader's witness until the responder observes and settles its exit.
  std::atomic<std::shared_ptr<CaptureLeaderExitWatch::State>> departing;

  /// Wait for any local leader's robust mutex handoff and return false if the ownership state
  /// cannot be recovered.
  bool settle_departure() noexcept {
    auto state = departing.load();
    if (!state || state->pid != ::getpid())
      return true;
    // The POSIX destructor ran in userspace. Linux hands this lock back only
    // after the leader has entered kernel exit and set PF_EXITING.
    const int locked = ::pthread_mutex_lock(&state->death);
    if (locked != 0 && locked != EOWNERDEAD)
      return false;
    const bool recovered = locked == 0 || ::pthread_mutex_consistent(&state->death) == 0;
    ::pthread_mutex_unlock(&state->death);
    departing.compare_exchange_strong(state, {});
    return recovered;
  }
};

CaptureLeaderExitWatch::CaptureLeaderExitWatch(int registration) {
  if (::gettid() != ::getpid())
    return;
  state_ = std::make_shared<State>(registration);
  const int key_error = ::pthread_key_create(&state_->key, [](void* value) {
    auto& watch = *static_cast<CaptureLeaderExitWatch*>(value);
    auto state = watch.state_;
    if (state->pid == ::getpid()) {
      auto responder = CaptureProcessResponder::latest.load();
      if (responder && responder->pid == state->pid && !responder->departing.load() &&
          ::pthread_mutex_lock(&state->death) == 0)
        responder->departing.store(state);
      ::shutdown(state->registration.get(), SHUT_WR);
    }
    watch.disarm();
  });
  if (key_error)
    throw std::system_error(key_error, std::generic_category(),
                            "create capture leader exit notification");
  if (const int error = ::pthread_setspecific(state_->key, this)) {
    disarm();
    throw std::system_error(error, std::generic_category(), "arm capture leader exit notification");
  }
}

CaptureLeaderExitWatch::~CaptureLeaderExitWatch() {
  disarm();
}

void CaptureLeaderExitWatch::disarm() noexcept {
  if (!state_)
    return;
  ::pthread_key_delete(state_->key);
  state_->registration.reset();
  state_.reset();
}

io::ScopedFd capture_thread_exit_event(int tid) {
  // Linux 6.9 PIDFD_THREAD is O_EXCL, including on older build sysroots.
  io::ScopedFd identity(static_cast<int>(::syscall(SYS_pidfd_open, tid, O_EXCL)));
  if (identity.get() < 0)
    throw std::system_error(errno, std::generic_category(),
                            "capture requires PIDFD_THREAD lifetime observation");
  return identity;
}

void start_capture_process_watch(io::ScopedFd endpoint) {
  // This endpoint was granted after the prior stream released its server end.
  // Its detached thread can still be in libc or kernel exit. A new helper must
  // never qualify that predecessor as an independent application task.
  auto prior = CaptureProcessResponder::latest.load();
  if (prior && prior->pid == ::getpid()) {
    prior->identified.wait();
    if (prior->thread.get() >= 0) {
      pollfd previous{prior->thread.get(), POLLIN, 0};
      const int result = io::poll_descriptors({&previous, 1});
      if (result < 0)
        throw std::system_error(errno, std::generic_category(),
                                "wait for previous capture responder");
    }
    if (!prior->settle_departure())
      throw std::runtime_error("previous capture leader exit unresolved");
  }
  auto responder = std::make_shared<CaptureProcessResponder>();
  CaptureProcessResponder::latest.store(responder);
  std::thread helper;
  try {
    helper = std::thread([socket = std::move(endpoint), responder]() mutable {
      try {
        responder->tid = ::gettid();
        responder->thread = capture_thread_exit_event(responder->tid);
      } catch (...) {
        responder->failure = std::current_exception();
      }
      responder->identified.count_down();
      if (responder->failure)
        return;
      CaptureProcessWatchReply response{};
      response.responder_tid = responder->tid;
      for (;;) {
        ssize_t n;
        do {
          n = ::recv(socket.get(), &response.challenge, sizeof(response.challenge), MSG_TRUNC);
        } while (n < 0 && errno == EINTR);
        if (n != sizeof(response.challenge) || !responder->settle_departure())
          return;
        do {
          n = ::send(socket.get(), &response, sizeof(response), MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);
        if (n != sizeof(response))
          return;
      }
    });
  } catch (...) {
    responder->failure = std::current_exception();
    responder->identified.count_down();
    throw;
  }
  responder->identified.wait();
  if (responder->failure) {
    helper.join();
    std::rethrow_exception(responder->failure);
  }
  helper.detach();
}

void migrate_current_capture_thread(int membership) {
  // Linux resolves zero to current under the cgroup migration lock. The caller
  // retains its original-domain fd before this write, including failed admission.
  ssize_t n;
  do {
    n = ::write(membership, "0\n", 2);
  } while (n < 0 && errno == EINTR);
  if (n != 2)
    throw std::system_error(errno, std::generic_category(), "move current capture thread");
}
}  // namespace mmltk::common::system
