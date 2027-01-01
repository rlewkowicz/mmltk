module;
#include "common/io/poll.h"
#include "common/system/capture_placement_protocol.h"
#include "common/system/cpu_partition.h"
#include "common/system/cpu_affinity.h"
#include <nlohmann/json.hpp>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <grp.h>
#include <linux/netlink.h>
#include <poll.h>
#include <sched.h>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/prctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
/// Supervise isolated capture workers and restore host resources after exit.
export module mmltk.tools.capture_isolation;
import std;
import mmltk.tools.capture_host_policy;
import mmltk.tools.capture_run;
import mmltk.tools.cpp_support;

namespace mmltk::tools::capture_rt {
/// Use shared placement, scheduling and worker protocol contracts.
namespace sys = mmltk::common::system;
/// Access native process lifetime and capture policy helpers.
namespace support = mmltk::tools;
/// Inspect pinned task paths and stage optional capture evidence.
namespace fs = std::filesystem;
/// Own Linux descriptors through admission, event handling and teardown.
using support::FileDescriptor;
/// Describe observed worker placement and locked memory.
using support::json;
/// Surface worker admission and supervision failures to the wrapper.
using support::ToolError;

/// Reject a failed supervision precondition with its contextual diagnostic.
void require(bool ok, const std::string& reason) {
  if (!ok)
    throw ToolError(reason);
}

/// Convert a failed kernel call into an operation-specific system error.
int checked(int result, const char* label) {
  if (result < 0)
    throw std::system_error(errno, std::generic_category(), label);
  return result;
}

/// Read a required named field from a Linux task status record.
std::string status_field(const fs::path& task, const std::string& name) {
  std::ifstream input(task / "status");
  for (std::string line; std::getline(input, line);)
    if (line.starts_with(name + ":"))
      return support::trim(line.substr(name.size() + 1));
  throw ToolError("missing capture thread status " + name);
}

/// Follow process ancestry and accept the root process itself.
bool descendant(int process, int root) {
  while (process > 0 && process != root)
    process = std::stoi(status_field(fs::path("/proc") / std::to_string(process), "PPid"));
  return process == root;
}

/// Check thread exit notification availability before admitting supervised capture.
export void require_capture_thread_events() {
  try {
    static_cast<void>(sys::capture_thread_exit_event(::gettid()));
  } catch (const std::system_error& error) {
    throw ToolError(error.what(), sys::capture_admission_unavailable_exit);
  }
}

/// Inspect descriptor readiness immediately without waiting.
bool signalled(int fd, short events) {
  pollfd event{fd, events, 0};
  const int result = common::io::poll_descriptors({&event, 1}, 0);
  checked(result, "inspect capture task lifetime");
  return result != 0;
}

/// Check whether a pinned process or thread has exited.
bool exited(int fd) {
  return signalled(fd, POLLIN);
}
/// Track whether new work can join the admitted camera stream.
enum class StreamState {
  /// Permit admission while the readiness owner remains valid.
  Open,
  /// Block new work while stream ownership is unresolved.
  Sealed,
  /// Record that retained stream descriptors have been released.
  Retired
};
/// Track worker registration and disconnect resolution through process exit.
enum class Admission {
  /// Retain peer identity before assigning a worker role.
  Connected,
  /// Represent an admitted worker awaiting final readiness.
  Entered,
  /// Mark a worker whose placement and readiness were verified.
  Ready,
  /// Resolve an entered worker’s disconnect against the pinned process.
  ResolvingEntered,
  /// Determine whether losing a ready worker interrupted a live workload.
  ResolvingReady,
  /// Keep process identity until group termination is observed.
  ProcessExiting
};

/// Own one authenticated peer’s admission state and lifetime watches.
struct Client {
  /// Carry placement requests and responses for this worker.
  FileDescriptor socket;
  /// Pin the connected process independently of numeric PID reuse.
  FileDescriptor process;
  /// Retain a directory descriptor for the selected task.
  FileDescriptor task;
  /// Watch the registered thread’s lifetime independently of its leader.
  FileDescriptor thread;
  /// Pin the process task directory used for worker identity checks.
  FileDescriptor group;
  /// Hold a proposed process watch pending acceptance.
  common::io::ScopedFd offered_watch;

  /// Address the pinned task through this process’s descriptor directory.
  fs::path task_path() const { return fs::path("/proc/self/fd") / std::to_string(task.get()); }

  /// Retain the process ID authenticated from socket credentials.
  int pid = -1;
  /// Store the selected thread ID after task admission.
  int tid = -1;
  /// Associate this peer with its assigned capture responsibility.
  sys::CaptureWorkerRole role{};
  /// Remember the selected USB function through the readiness handshake.
  sys::CaptureUsbFunction function{};
  /// Track active admission or the pending disconnect check.
  Admission admission = Admission::Connected;

  /// Report whether the worker has advanced beyond initial connection.
  bool registered() const noexcept { return admission != Admission::Connected; }

  /// Identify registrations awaiting proof of workload survival.
  bool resolving() const noexcept {
    return admission == Admission::ResolvingEntered || admission == Admission::ResolvingReady;
  }

  /// Exclude resolving and exiting clients from ordinary worker monitoring.
  bool watch_worker() const noexcept {
    return !resolving() && admission != Admission::ProcessExiting;
  }

  /// Retain the verified locked-memory count in bytes.
  std::uint64_t locked = 0;
  /// Identify the pending workload check for this disconnected peer.
  std::uint64_t challenge = 0;

  /// Pin one live thread in the authenticated group and reject identity changes.
  void pin_task(int requested_tid) {
    require(requested_tid > 0 && !exited(process.get()), "capture process identity expired");
    if (thread.get() < 0) {
      task.reset(checked(::openat(group.get(), std::to_string(requested_tid).c_str(),
                                  O_PATH | O_DIRECTORY | O_CLOEXEC),
                         "retain capture task identity"));
      thread.reset(sys::capture_thread_exit_event(requested_tid).release());
      tid = requested_tid;
    }
    require(tid == requested_tid && !exited(thread.get()) && fs::exists(task_path() / "status"),
            "capture task identity expired before admission");
  }
};
// A fresh userspace reply can qualify a surviving application task only when
// it is distinct from the responder in this pinned group. A leader can remain
// visible as a zombie throughout the remaining threads' lives.
/// Classify a task using available Linux exit evidence.
enum class TaskState {
  /// Indicate insufficient information to establish task lifetime.
  Unknown,
  /// Represent an observed task without a detected exit condition.
  Present,
  /// Identify an individual task leaving execution or already dead.
  Exiting,
  /// Recognize a process-wide exit syscall.
  GroupExit
};

/// Inspect syscalls, process flags and pending signals for termination evidence.
TaskState task_state(const fs::path& task) {
  long syscall_number{};
  if (std::ifstream(task / "syscall") >> syscall_number) {
    if (syscall_number == SYS_exit_group)
      return TaskState::GroupExit;
    if (syscall_number == SYS_exit)
      return TaskState::Exiting;
  }
  std::ifstream input(task / "stat");
  std::string record{std::istreambuf_iterator<char>(input), {}};
  const auto stat = ProcStat::parse(record);
  if (!stat || stat->state.size() != 1)
    return TaskState::Unknown;
  const char state = stat->state.front();
  std::ispanstream values(stat->fields);
  int ppid{}, pgrp{}, sid{}, tty{}, foreground{};
  unsigned long flags{};
  if (!(values >> ppid >> pgrp >> sid >> tty >> foreground >> flags))
    return TaskState::Unknown;
  constexpr unsigned long pf_exiting = 0x4UL;
  if ((flags & pf_exiting) || state == 'Z' || state == 'X' || state == 'x')
    return TaskState::Exiting;
  // Group exit sends SIGKILL to siblings before each reaches PF_EXITING.
  std::ifstream status(task / "status");
  for (std::string field; std::getline(status, field);) {
    if (field.starts_with("SigPnd:"))
      return (std::stoull(field.substr(7), nullptr, 16) & (1ULL << (SIGKILL - 1)))
                 ? TaskState::Exiting
                 : TaskState::Present;
  }
  return TaskState::Unknown;
}
/// Describe whether the worker’s wider workload is still executing.
enum class WorkloadState {
  /// Wait for stronger evidence before classifying a disconnected worker.
  Unresolved,
  /// Confirm a live application task distinct from the responder.
  Survives,
  /// Recognize process termination so cleanup can await final exit.
  Exiting
};

/// Evaluate workload survival using pinned process identity and an optional responder.
WorkloadState workload_state(const Client& client, int responder_tid = -1) {
  if (exited(client.process.get()))
    return WorkloadState::Exiting;
  const auto group = fs::path("/proc/self/fd") / std::to_string(client.group.get());
  const auto responder = std::to_string(responder_tid);
  if (responder_tid > 0) {
    // The numeric /proc/TID entry remains accessible independently of the
    // leader's task directory. Read Tgid and Threads from the same task.
    const auto leader = task_state(fs::path("/proc") / std::to_string(client.pid));
    if (leader == TaskState::GroupExit)
      return WorkloadState::Exiting;
    std::ifstream status(fs::path("/proc") / responder / "status");
    int tgid = -1, threads = -1;
    for (std::string field; std::getline(status, field);) {
      if (field.starts_with("Tgid:"))
        tgid = std::stoi(field.substr(5));
      if (field.starts_with("Threads:"))
        threads = std::stoi(field.substr(8));
    }
    if (exited(client.process.get()))
      return WorkloadState::Exiting;
    if (tgid != client.pid || responder_tid == tgid || threads <= 0)
      return WorkloadState::Unresolved;
    if (threads == 1 || (threads == 2 && leader == TaskState::Exiting))
      return WorkloadState::Exiting;
  }
  std::error_code error;
  fs::directory_iterator tasks(group, error), end_tasks;
  bool responder_seen = false, application_present = false, observed = false, incomplete = false;
  for (; !error && tasks != end_tasks; tasks.increment(error)) {
    const auto task = tasks->path();
    const auto state = task_state(task);
    if (state == TaskState::GroupExit)
      return WorkloadState::Exiting;
    if (state == TaskState::Unknown) {
      std::error_code missing;
      if (fs::exists(task, missing) || missing)
        incomplete = true;
      continue;
    }
    observed = true;
    if (responder_tid > 0 && task.filename() == responder)
      responder_seen = true;
    else if (state == TaskState::Present)
      application_present = true;
  }
  if (exited(client.process.get()))
    return WorkloadState::Exiting;
  if (error || incomplete || !observed || (responder_tid > 0 && !responder_seen))
    return WorkloadState::Unresolved;
  if (!application_present)
    return WorkloadState::Exiting;
  return responder_seen ? WorkloadState::Survives : WorkloadState::Unresolved;
}

// The wrapper reads the terminal byte only after this supervisor unlocks the
// run. Every acquisition, including the last pre-launch check, shares it.
/// Always restore reserved resources and preserve both operation and cleanup failures.
export template <class Operate, class Restore>
int settle_capture_reservation(CaptureRun& custody, Operate operate, Restore restore) {
  int status{};
  std::exception_ptr failure;
  bool restored = true;
  try {
    status = operate();
  } catch (const sys::CaptureRestorationError&) {
    failure = std::current_exception();
    restored = false;
  } catch (...) {
    failure = std::current_exception();
  }
  try {
    restore();
  } catch (const std::exception& cleanup) {
    custody.complete(false);
    if (failure) {
      try {
        std::rethrow_exception(failure);
      } catch (const std::exception& original) {
        throw sys::CaptureRestorationError(std::string(original.what()) +
                                           "; capture restoration: " + cleanup.what());
      }
    }
    throw;
  } catch (...) {
    custody.complete(false);
    throw;
  }
  custody.complete(restored);
  if (failure)
    std::rethrow_exception(failure);
  return status;
}

/// Coordinate process lifetime, worker placement and reversible capture policy.
export template <class Partition, class HostPolicy,
                 sys::CaptureWorkerScheduling scheduling = sys::capture_worker_scheduling>
class Supervisor final {
public:
  /// Borrow partition and host policy owners while establishing worker event channels.
  Supervisor(const sys::CaptureCorePlacement& placement, uid_t uid, gid_t gid,
             std::vector<gid_t> groups, Partition& partition, HostPolicy& policy)
      : placement_(placement),
        uid_(uid),
        gid_(gid),
        groups_(std::move(groups)),
        partition_(partition),
        policy_(policy) {
    listener_.reset(checked(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0),
                            "capture service socket"));
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    checked(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), sizeof(sa_family_t)),
            "bind capture service");
    socklen_t len = sizeof(address);
    checked(::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&address), &len),
            "identify capture service");
    endpoint_.assign(address.sun_path + 1, len - offsetof(sockaddr_un, sun_path) - 1);
    checked(::listen(listener_.get(), 8), "listen capture service");
    notify_.reset(
        checked(::inotify_init1(IN_CLOEXEC | IN_NONBLOCK), "capture partition notification"));
    for (const char* name : {"cpuset.cpus.partition", "cpuset.cpus.effective",
                             "cpuset.cpus.exclusive.effective", "cpuset.mems.effective"})
      checked(::inotify_add_watch(notify_.get(), (partition_.path() / name).c_str(),
                                  IN_MODIFY | IN_DELETE_SELF | IN_MOVE_SELF),
              "watch CPU partition");
    hotplug_.reset(checked(
        ::socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_KOBJECT_UEVENT),
        "capture CPU hotplug socket"));
    sockaddr_nl events{};
    events.nl_family = AF_NETLINK;
    events.nl_groups = 1;
    checked(::bind(hotplug_.get(), reinterpret_cast<sockaddr*>(&events), sizeof(events)),
            "subscribe to capture CPU hotplug");
    partition_.inspect();
    if (!std::getenv("MMLTK_CAPTURE_RT_OBSERVE"))
      return;
    char directory[] = "/tmp/mmltk-capture-XXXXXX";
    if (!::mkdtemp(directory))
      return;
    try {
      directory_ = directory;
      staging_ = directory_ / "observed.next";
      published_ = directory_ / "observed.json";
      checked(::chmod(directory, 0755), "prepare capture evidence permissions");
    } catch (const std::exception&) {
      ::rmdir(directory);
      directory_.clear();
    }
  }

  /// Stop the supervised process and remove temporary observation files.
  ~Supervisor() {
    terminate();
    if (directory_.empty())
      return;
    std::error_code ignored;
    fs::remove(published_, ignored);
    fs::remove(staging_, ignored);
    fs::remove(directory_, ignored);
  }

  /// Attempt both host and partition restoration and report combined failures.
  void restore() {
    terminate();
    std::string failures;
    try {
      policy_.restore();
    } catch (const std::exception& error) {
      failures = error.what();
    }
    publish();
    try {
      partition_.restore();
    } catch (const std::exception& error) {
      failures += std::string("\n") + error.what();
    }
    if (!failures.empty())
      throw sys::CaptureRestorationError(failures);
  }

  /// Launch the requested program and handle worker events until termination.
  int run(char** program, const sigset_t& signals, const sigset_t& original,
          support::capture_rt::CaptureRun& custody) {
    try {
      policy_.apply(!directory_.empty());
    } catch (const sys::CaptureRestorationError&) {
      throw;
    } catch (const std::exception& error) {
      if (std::getenv("MMLTK_CAPTURE_ORDINARY"))
        custody.admission_refused();
      throw ToolError(std::string("capture host policy unavailable: ") + error.what(),
                      sys::capture_admission_unavailable_exit);
    }
    if (custody.cancelled())
      return 143;
    FileDescriptor signal_fd(
        checked(::signalfd(-1, &signals, SFD_CLOEXEC | SFD_NONBLOCK), "monitor capture signals"));
    FileDescriptor shutdown_deadline(
        checked(::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK),
                "capture shutdown deadline"));
    bool shutting_down = false;
    checked(::prctl(PR_SET_CHILD_SUBREAPER, 1), "supervise capture process tree");
    const bool evidence_available = publish();
    std::vector<gid_t> inherited(static_cast<std::size_t>(
        checked(::getgroups(0, nullptr), "inspect capture supplementary groups")));
    checked(::getgroups(static_cast<int>(inherited.size()), inherited.data()),
            "read capture supplementary groups");
    std::ranges::sort(inherited);
    std::ranges::sort(groups_);
    groups_.erase(std::unique(groups_.begin(), groups_.end()), groups_.end());
    bool apply_groups = inherited != groups_;
    child_ = checked(::fork(), "start capture workload");
    if (!child_) {
      if (::setpgid(0, 0) || (apply_groups && ::setgroups(groups_.size(), groups_.data())) ||
          ::setresgid(gid_, gid_, gid_) || ::setresuid(uid_, uid_, uid_) ||
          ::prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) ||
          ::sigprocmask(SIG_SETMASK, &original, nullptr) ||
          ::setenv(sys::capture_endpoint_variable, endpoint_.c_str(), 1)) {
        ::perror("capture workload setup");
        ::_exit(126);
      }
      ::unsetenv(sys::capture_evidence_variable);
      if (evidence_available)
        ::setenv(sys::capture_evidence_variable, directory_.c_str(), 1);
      ::execvp(program[0], program);
      ::perror("capture workload exec");
      ::_exit(127);
    }
    if (::setpgid(child_, child_) < 0 && errno != EACCES && errno != ESRCH)
      throw std::system_error(errno, std::generic_category(), "own capture process group");
    FileDescriptor process(checked(static_cast<int>(::syscall(SYS_pidfd_open, child_, 0)),
                                   "observe capture workload exit"));
    for (;;) {
      std::vector<pollfd> waits{
        {process.get(), POLLIN, 0},
        {signal_fd.get(), POLLIN, 0},
        {notify_.get(), POLLIN, 0},
        {listener_.get(), POLLIN, 0},
        {shutdown_deadline.get(), POLLIN, 0},
        {hotplug_.get(), POLLIN, 0},
        {custody.events(), POLLIN, 0},
        {std::ranges::any_of(clients_, &Client::resolving) ? process_watch_.get() : -1, POLLIN, 0}};
      for (const auto& client : clients_) {
        waits.push_back({client.watch_worker() ? client.socket.get() : -1, POLLIN, 0});
        waits.push_back({client.watch_worker() ? client.thread.get() : -1, POLLIN, 0});
        waits.push_back({client.process.get(), POLLIN, 0});
      }
      const int result = common::io::poll_descriptors(waits);
      checked(result, "monitor capture reservation");
      if (waits[0].revents)
        break;
      bool cancel = false;
      if (waits[6].revents) {
        alignas(inotify_event) std::array<char, 512> changes;
        checked(static_cast<int>(::read(custody.events(), changes.data(), changes.size())),
                "read wrapper cancellation");
        cancel = custody.cancelled();
      }
      if (waits[1].revents || (cancel && !shutting_down)) {
        signalfd_siginfo event{};
        event.ssi_signo = SIGTERM;
        if (waits[1].revents)
          checked(static_cast<int>(::read(signal_fd.get(), &event, sizeof(event))),
                  "read capture shutdown signal");
        ::kill(-child_, shutting_down ? SIGKILL : static_cast<int>(event.ssi_signo));
        if (!shutting_down) {
          shutting_down = true;
          itimerspec grace{};
          grace.it_value.tv_sec = 10;
          checked(::timerfd_settime(shutdown_deadline.get(), 0, &grace, nullptr),
                  "arm capture shutdown deadline");
        }
      }
      if (waits[2].revents) {
        alignas(inotify_event) std::array<char, 4096> events;
        checked(static_cast<int>(::read(notify_.get(), events.data(), events.size())),
                "read capture partition event");
        partition_.inspect();
      }
      if (waits[4].revents) {
        ::kill(-child_, SIGKILL);
        ::kill(child_, SIGKILL);
        std::uint64_t expiration{};
        checked(static_cast<int>(::read(shutdown_deadline.get(), &expiration, sizeof(expiration))),
                "capture shutdown deadline");
      }
      if (waits[5].revents) {
        std::array<char, 8192> message{};
        sockaddr_nl sender{};
        socklen_t length = sizeof(sender);
        const auto bytes = ::recvfrom(hotplug_.get(), message.data(), message.size(), MSG_TRUNC,
                                      reinterpret_cast<sockaddr*>(&sender), &length);
        checked(static_cast<int>(bytes), "receive CPU topology event");
        require(static_cast<std::size_t>(bytes) <= message.size(),
                "capture topology event exceeded receive capacity");
        if (sender.nl_pid == 0) {
          const std::string_view event(message.data(), bytes);
          if (event.contains(std::string_view("\0SUBSYSTEM=cpu\0", 15)))
            sys::verify_online_capture_siblings(placement_);
        }
      }
      // A surviving parent may already have connected to restart capture after
      // waitpid. Settle every signalled group before serving that connection.
      for (std::size_t i = 0; i < clients_.size(); ++i)
        if (waits[8 + 3 * i + 2].revents)
          forget(clients_[i]);
      for (std::size_t i = clients_.size(); i-- > 0;) {
        auto& client = clients_[i];
        const auto base = 8 + 3 * i;
        bool keep = true;
        if (waits[base + 2].revents)
          keep = false;
        else if (waits[base].revents & POLLIN)
          keep = serve(client);
        else if (waits[base + 1].revents || waits[base].revents)
          keep = disconnected(client);
        if (!keep)
          clients_.erase(clients_.begin() + static_cast<std::ptrdiff_t>(i));
      }
      if (waits[7].revents && waits[7].fd == process_watch_.get())
        resolve_challenge();
      if (waits[3].revents)
        accept();
    }
    retire_stream();
    // Hold the zombie PID until any inherited process-group members are retired.
    ::kill(-child_, SIGKILL);
    int status{};
    while (::waitpid(child_, &status, 0) < 0)
      if (errno != EINTR)
        throw std::system_error(errno, std::generic_category(), "reap capture workload");
    child_ = -1;
    return wait_status(status, UnknownWait::signal_bits).shell_code;
  }

private:
  /// Stop and reap the supervised workload during shutdown.
  void terminate() noexcept {
    retire_stream();
    // pidfds name actual participating processes even if a fixture started a new
    // process group, or the kernel reused a numerical PID after an earlier exit.
    for (auto& client : clients_)
      if (client.process.get() >= 0)
        ::syscall(SYS_pidfd_send_signal, client.process.get(), SIGKILL, nullptr, 0);
    if (child_ > 0) {
      ::kill(-child_, SIGKILL);
      ::kill(child_, SIGKILL);
      while (::waitpid(child_, nullptr, 0) < 0 && errno == EINTR) {
      }
      child_ = -1;
    }
    for (auto& client : clients_)
      if (client.process.get() >= 0) {
        pollfd wait{client.process.get(), POLLIN, 0};
        static_cast<void>(common::io::poll_descriptors({&wait, 1}));
      }
    clients_.clear();
    process_watch_.reset();
  }

  /// Check peer credentials and available worker capacity before retaining a connection.
  void accept() {
    FileDescriptor socket(
        checked(::accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK),
                "accept capture worker"));
    ucred peer{};
    socklen_t bytes = sizeof(peer);
    checked(::getsockopt(socket.get(), SOL_SOCKET, SO_PEERCRED, &peer, &bytes),
            "authenticate capture worker");
    if (peer.uid != uid_ || peer.pid <= 0 || clients_.size() >= placement_.workers.size())
      return;
    Client client;
    client.socket = std::move(socket);
    client.pid = peer.pid;
    int identity = -1;
    bytes = sizeof(identity);
    checked(::getsockopt(client.socket.get(), SOL_SOCKET, SO_PEERPIDFD, &identity, &bytes),
            "retain connected capture process identity");
    client.process.reset(identity);
    pollfd process{identity, POLLIN, 0};
    if (::poll(&process, 1, 0) != 0 || !descendant(peer.pid, child_) || ::poll(&process, 1, 0) != 0)
      return;
    client.group.reset(::open((fs::path("/proc") / std::to_string(peer.pid) / "task").c_str(),
                              O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (client.group.get() < 0 || exited(identity))
      return;
    clients_.push_back(std::move(client));
  }

  /// Process one worker protocol request against its current admission state.
  bool serve(Client& client) {
    sys::CapturePlacementRequest request{};
    sys::CapturePacketDescriptors received;
    const auto size = sys::receive_capture_packet(
        client.socket.get(), std::as_writable_bytes(std::span(&request, 1)), received);
    if (size <= 0) {
      if (size < 0 && (errno == EAGAIN || errno == EINTR))
        return true;
      // A vanished admitted worker must never leave running capture in a degraded placement.
      return disconnected(client);
    }
    // Previous immutable packages used the V4L2-only packet ending before
    // the USB function. Its bytes cannot authorize a same-build registration.
    if (size == offsetof(sys::CapturePlacementRequest, usb) && !client.registered() &&
        !received.count)
      throw ToolError(
          "selected program uses an incompatible V4L2-only capture supervision protocol",
          sys::capture_admission_unavailable_exit);
    sys::CapturePlacementReply reply;
    bool finished = false;
    std::array<mmltk::common::io::ScopedFd, 2> controls;
    try {
      if (size == sizeof(sys::CaptureProcessWatchRequest)) {
        sys::CaptureProcessWatchRequest watch{};
        std::memcpy(&watch, &request, sizeof(watch));
        require(stream_ == StreamState::Open && (process_watch_.get() < 0 || readiness_alive()),
                "stream no longer accepts worker registrations");
        require(
            !client.registered() && !received.count && process_watch_.get() < 0 &&
                std::ranges::none_of(
                    clients_, [](const Client& entry) { return entry.offered_watch.get() >= 0; }),
            "capture process watch already occupied");
        client.pin_task(watch.tid);
        client.offered_watch = sys::grant_capture_process_watch(
            client.socket.get(),
            placement_.workers[static_cast<std::size_t>(sys::CaptureWorkerRole::Readiness)]);
        return true;
      }
      require(size == sizeof(request) && request.node == placement_.node &&
                  static_cast<unsigned>(request.role) < placement_.workers.size(),
              "invalid capture role or NUMA node");
      const auto role = request.role;
      const int cpu = placement_.workers[static_cast<std::size_t>(role)];
      require(request.tid > 0 && received.count == 0, "invalid capture task or descriptors");
      switch (request.operation) {
        case sys::CapturePlacementOperation::Enter: {
          require(stream_ == StreamState::Open && request.camera_fd >= 0,
                  "stream no longer accepts worker registrations");
          require(role == sys::CaptureWorkerRole::Readiness || readiness_alive(),
                  "writer requires an admitted readiness owner");
          require((role == sys::CaptureWorkerRole::Readiness) == (client.offered_watch.get() >= 0),
                  "capture process watch registration mismatch");
          require(!client.registered() && std::ranges::none_of(clients_,
                                                               [&](const auto& peer) {
                                                                 return peer.registered() &&
                                                                        (peer.pid != client.pid ||
                                                                         peer.role == role ||
                                                                         peer.tid == request.tid);
                                                               }),
                  "capture owner, role or TID already occupied");
          client.pin_task(request.tid);
          controls = partition_.migration_files(client.task_path());
          policy_.admit_device(request, client.thread.get());
          require(!exited(client.thread.get()) && !exited(client.process.get()) &&
                      fs::exists(client.task_path() / "status"),
                  "capture task exited during admission");
          if (role != sys::CaptureWorkerRole::Readiness)
            require(readiness_alive(), "stream no longer accepts worker registrations");
          if (role == sys::CaptureWorkerRole::Readiness)
            process_watch_ = std::move(client.offered_watch);
          client.function = request.usb;
          client.role = role;
          client.admission = Admission::Entered;
          break;
        }
        case sys::CapturePlacementOperation::Ready: {
          require(stream_ == StreamState::Open && readiness_alive(),
                  "stream no longer accepts ready workers");
          require(client.admission == Admission::Entered && client.tid == request.tid &&
                      client.role == role && request.locked_bytes > 0,
                  "capture worker admission sequence invalid");
          partition_.inspect();
          std::istringstream members(sys::read_kernel_value(partition_.path() / "cgroup.threads"));
          std::set<int> actual, registered;
          for (int tid; members >> tid;)
            actual.insert(tid);
          for (const auto& peer : clients_)
            if (peer.registered())
              registered.insert(peer.tid);
          require(actual.contains(client.tid) && std::ranges::includes(registered, actual),
                  "capture partition contains a thread without worker admission");
          require(partition_.membership(client.task_path()) == partition_.path() &&
                      sys::parse_cpu_list(status_field(client.task_path(), "Cpus_allowed_list")) ==
                          std::vector<int>{cpu},
                  "capture TID placement changed");
          sched_param params{};
          checked(::sched_getparam(client.tid, &params), "observe capture worker priority");
          require(::sched_getscheduler(client.tid) == scheduling.policy &&
                      params.sched_priority == scheduling.priority,
                  "capture TID lacks admitted RT scheduling");
          require(
              std::stoull(status_field(client.task_path(), "VmLck")) * 1024 >= request.locked_bytes,
              "capture process locked pages below admitted working set");
          require(!exited(client.thread.get()) &&
                      partition_.membership(client.task_path()) == partition_.path(),
                  "capture task identity expired during verification");
          require(readiness_alive(), "stream no longer accepts ready workers");
          require(request.usb.kernel_session == client.function.kernel_session &&
                      request.usb.control == client.function.control &&
                      request.usb.stream == client.function.stream,
                  "capture producer changed between Enter and Ready");
          controls[0] = policy_.ready_device(request);
          require((controls[0].get() >= 0) == (sys::capture_reply_descriptors(request) == 1),
                  "capture session descriptor mismatch");
          client.locked = request.locked_bytes;
          client.admission = Admission::Ready;
          break;
        }
        case sys::CapturePlacementOperation::RetireStream:
          require(client.registered() && role == sys::CaptureWorkerRole::Readiness &&
                      client.role == role && client.tid == request.tid,
                  "stream release identity mismatch");
          retire_stream();
          break;
        case sys::CapturePlacementOperation::Leave:
          require(request.role != sys::CaptureWorkerRole::Readiness ||
                      client.admission != Admission::Ready || stream_ == StreamState::Retired,
                  "ready capture owner must retire its stream before leaving");
          require(client.registered() && client.tid == request.tid && client.role == role,
                  "capture worker release identity mismatch");
          require(exited(client.thread.get()) ||
                      partition_.membership(client.task_path()) == partition_.path().parent_path(),
                  "capture task did not restore original membership");
          forget(client);
          finished = true;
          break;
        default:
          throw ToolError("unknown capture placement request");
      }
      reply.cpu = cpu;
    } catch (const sys::CaptureRestorationError&) {
      throw;
    } catch (const std::exception& error) {
      std::snprintf(reply.error.data(), reply.error.size(), "%s", error.what());
      if (!client.registered() && std::ranges::none_of(clients_, &Client::registered))
        release_device();
      finished = !client.registered();
    }
    publish();
    const std::array files{controls[0].get(), controls[1].get()};
    try {
      sys::send_capture_packet(client.socket.get(), std::as_bytes(std::span(&reply, 1)),
                               std::span<const int>(files).first(
                                   reply.cpu < 0 ? 0 : sys::capture_reply_descriptors(request)));
    } catch (const std::exception&) {
      return disconnected(client);
    }
    return !finished;
  }

  /// Prevent further admission to a previously open stream.
  void seal_stream() noexcept {
    if (stream_ == StreamState::Open)
      stream_ = StreamState::Sealed;
  }

  /// Release retained stream resources and record retirement.
  void retire_stream() noexcept {
    policy_.retire_stream();
    stream_ = StreamState::Retired;
  }

  /// Release device policy and reopen admission for a subsequent stream.
  void release_device() {
    process_watch_.reset();
    policy_.release_device();
    stream_ = StreamState::Open;
  }

  /// Require a live readiness owner without unresolved disconnects.
  bool readiness_alive() {
    const auto owner = std::ranges::find_if(clients_, [](const Client& worker) {
      return (worker.admission == Admission::Entered || worker.admission == Admission::Ready) &&
             worker.role == sys::CaptureWorkerRole::Readiness;
    });
    if (owner == clients_.end())
      return false;
    if (exited(owner->thread.get()) || signalled(owner->socket.get(), POLLRDHUP))
      seal_stream();
    return stream_ == StreamState::Open && std::ranges::none_of(clients_, &Client::resolving);
  }

  /// Drop a registered worker’s admission and refresh published observations.
  void forget(Client& client) {
    if (!client.registered())
      return;
    if (client.role == sys::CaptureWorkerRole::Readiness)
      seal_stream();
    client.admission = Admission::Connected;
    client.thread.reset();
    if (std::ranges::none_of(clients_, &Client::registered))
      release_device();
    publish();
  }

  /// Seal admission and retain only the process lifetime check for teardown.
  void await_process_exit(Client& client) {
    seal_stream();
    client.admission = Admission::ProcessExiting;
    process_watch_.reset();
    client.socket.reset();
    client.thread.reset();
  }

  /// Distinguish process exit from ambiguous worker loss using a fresh challenge.
  bool disconnected(Client& client) {
    if (!client.registered())
      return false;
    const bool ready = client.admission == Admission::Ready;
    if (client.role == sys::CaptureWorkerRole::Readiness)
      seal_stream();
    if (workload_state(client) == WorkloadState::Exiting) {
      await_process_exit(client);
    } else {
      // Absence of visible exit flags is ambiguous. Pin this registration and
      // disarm both consumed watches until the group exits or userspace answers.
      client.admission = ready ? Admission::ResolvingReady : Admission::ResolvingEntered;
      if (ready)
        client.socket.reset();
      require(last_challenge_ != std::numeric_limits<std::uint64_t>::max(),
              "capture process challenge space exhausted");
      client.challenge = ++last_challenge_;
      if (process_watch_.get() >= 0) {
        try {
          sys::send_capture_packet(process_watch_.get(),
                                   std::as_bytes(std::span(&client.challenge, 1)));
        } catch (const std::system_error& error) {
          if (error.code().value() != EPIPE && error.code().value() != ECONNRESET)
            throw;
          process_watch_.reset();
        }
      }
    }
    publish();
    return true;
  }

  /// Validate the responding process and reject ready-worker loss during a live workload.
  void resolve_challenge() {
    sys::CaptureProcessWatchReply response{};
    int sender = -1;
    sys::CapturePacketDescriptors received;
    const auto size = sys::receive_capture_packet(
        process_watch_.get(), std::as_writable_bytes(std::span(&response, 1)), received, &sender);
    if (size <= 0) {
      if (size < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        return;
      if (size < 0 && errno != ECONNRESET)
        throw std::system_error(errno, std::generic_category(), "read capture process response");
      process_watch_.reset();
      return;
    }
    require(size == sizeof(response) && response.responder_tid > 0 && !received.count,
            "invalid capture process response");
    const auto lost = std::ranges::find_if(clients_, [&](const Client& client) {
      return client.resolving() && client.challenge == response.challenge && client.pid == sender;
    });
    if (lost == clients_.end())
      return;
    const auto workload = workload_state(*lost, response.responder_tid);
    if (workload == WorkloadState::Unresolved)
      return;
    if (workload == WorkloadState::Exiting) {
      await_process_exit(*lost);
      return;
    }
    if (lost->admission == Admission::ResolvingReady)
      throw ToolError("capture ready worker lost while its workload was live");
    // A zombie leader's PIDFD_THREAD can remain unreadable while an independent
    // application task survives. Consult the same pinned task after the reply.
    if (!exited(lost->thread.get()) &&
        !(lost->tid == lost->pid && task_state(lost->task_path()) == TaskState::Exiting)) {
      const auto group = fs::exists(lost->task_path() / "cgroup")
                             ? partition_.membership(lost->task_path())
                             : fs::path{};
      require(group.empty() || group == partition_.path().parent_path(),
              "capture worker disconnected inside isolated partition");
    }
    forget(*lost);
    clients_.erase(lost);
  }

  /// Publish optional observations or withdraw stale evidence after failure.
  bool publish() noexcept {
    if (directory_.empty())
      return false;
    if (policy_.publish([&](json host) { write_observation(std::move(host)); })) {
      publication_visible_ = true;
      return true;
    }
    if (publication_visible_) {
      std::error_code error;
      fs::remove(published_, error);
      if (!error)
        publication_visible_ = false;
    }
    return false;
  }

  /// Write host and admitted worker facts through staged publication.
  void write_observation(json host) {
    json evidence = {{"mode", "isolated-active"},
                     {"partition", partition_.path().string()},
                     {"reserved", placement_.reserved},
                     {"worker_cpus", placement_.workers},
                     {"node", placement_.node}};
    evidence["host"] = std::move(host);
    auto& workers = evidence["active_workers"] = json::array();
    for (const auto& worker : clients_)
      if (worker.admission == Admission::Ready)
        workers.push_back({{"role", static_cast<int>(worker.role)},
                           {"pid", worker.pid},
                           {"tid", worker.tid},
                           {"cpu", placement_.workers[static_cast<std::size_t>(worker.role)]},
                           {"scheduler", scheduling.policy},
                           {"priority", scheduling.priority},
                           {"numa_node", placement_.node},
                           {"locked_bytes", worker.locked}});
    evidence["all_four_active"] = workers.size() == placement_.workers.size();
    FileDescriptor file(
        checked(::open(staging_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600),
                "open capture placement staging file"));
    if (const int error = write_capture_observation(file.get(), {evidence.dump(), "\n"}))
      throw std::system_error(error, std::generic_category(), "write verified capture placement");
    checked(::fchmod(file.get(), 0644), "publish capture evidence permissions");
    checked(::close(file.release()), "close capture placement staging file");
    fs::rename(staging_, published_);
  }

  /// Retain the reservation and worker placement plan.
  sys::CaptureCorePlacement placement_;
  /// Authenticate worker connections against the selected user ID.
  uid_t uid_;
  /// Set the primary group for the supervised workload.
  gid_t gid_;
  /// Restore the workload’s selected supplementary group membership.
  std::vector<gid_t> groups_;
  /// Borrow the CPU partition until all workers have stopped.
  Partition& partition_;
  /// Borrow the owner of reversible host and device controls.
  HostPolicy& policy_;
  /// Accept local worker connections through this listening descriptor.
  FileDescriptor listener_;
  /// Watch partition changes through Linux filesystem notifications.
  FileDescriptor notify_;
  /// Observe hardware changes affecting the active capture reservation.
  FileDescriptor hotplug_;
  /// Exchange disconnect challenges with the admitted application process.
  common::io::ScopedFd process_watch_;
  /// Allocate distinct challenge values and reject counter exhaustion.
  std::uint64_t last_challenge_ = 0;
  /// Contain optional observation files for this supervisor.
  fs::path directory_;
  /// Hold an in-progress observation before publication.
  fs::path staging_;
  /// Identify the observation file visible to diagnostic readers.
  fs::path published_;
  /// Remember whether a stale report must be withdrawn.
  bool publication_visible_ = false;
  /// Identify the local socket endpoint supplied to capture workers.
  std::string endpoint_;
  /// Gate new worker admission on stream lifetime.
  StreamState stream_ = StreamState::Open;
  /// Track the supervised process or use minus one when absent.
  pid_t child_ = -1;
  /// Keep peer registrations alive through challenge resolution and exit.
  std::vector<Client> clients_;
};
}  // namespace mmltk::tools::capture_rt

/// Execute supervised capture with the requested credentials and restoration guarantees.
export int mmltk_tool_capture_isolation(int argc, char** argv) {
  /// Resolve supervisor and device policy through the capture runtime namespace.
  using namespace mmltk::tools::capture_rt;
  require(argc >= 7 && std::string_view(argv[5]) == "--",
          "capture isolation requires UID GID GROUPS NUMA_NODE -- PROGRAM");
  require(::geteuid() == 0, "capture RT supervisor requires its privileged container");
  const auto uid = static_cast<uid_t>(std::stoul(argv[1])),
             gid = static_cast<gid_t>(std::stoul(argv[2]));
  require(uid != 0 && uid != static_cast<uid_t>(-1) && gid != static_cast<gid_t>(-1),
          "invalid capture workload identity");
  std::vector<gid_t> groups;
  std::istringstream group_list(argv[3]);
  for (std::string text; std::getline(group_list, text, ',');) {
    gid_t group{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), group);
    require(
        error == std::errc{} && end == text.data() + text.size() && group != static_cast<gid_t>(-1),
        "invalid capture workload supplementary group");
    groups.push_back(group);
  }
  const auto node = std::stoi(argv[4]);
  sigset_t signals, original;
  ::sigemptyset(&signals);
  for (int sig : {SIGINT, SIGHUP, SIGTERM, SIGQUIT})
    ::sigaddset(&signals, sig);
  checked(::sigprocmask(SIG_BLOCK, &signals, &original), "arm capture supervisor shutdown");
  support::capture_rt::CaptureRun custody;
  FileDescriptor lock;
  std::unique_ptr<sys::CpuPartition> partition;
  std::unique_ptr<CaptureHostPolicy> policy;
  std::unique_ptr<Supervisor<sys::CpuPartition, CaptureHostPolicy>> supervisor;
  return settle_capture_reservation(
      custody,
      [&] {
        try {
          require_capture_thread_events();
          // sysfs may reject exclusive locks on read-only attributes. Share one
          // host-owned inode across containers and leave it in place until boot.
          lock.reset(checked(::open("/host/run/mmltk-capture.lock",
                                    O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600),
                             "capture host lease"));
          checked(::flock(lock.get(), LOCK_EX | LOCK_NB),
                  "acquire exclusive host capture policy lease");
          // The container PID namespace hides the host's competing IRQ owner.
          // Refuse it before creating the partition or changing host controls.
          if (!std::getenv("MMLTK_CAPTURE_ORDINARY"))
            CaptureHostPolicy::check_irq_manager("/host/proc");
          const auto topology = sys::NumaTopology::Capture();
          const auto placement = sys::resolve_placement(topology, -1, node);
          const auto cores = sys::select_capture_cores(topology, placement);
          sys::verify_online_capture_siblings(cores);
          partition = std::make_unique<sys::CpuPartition>(sys::unified_cgroup(::gettid()), cores);
          policy = std::make_unique<CaptureHostPolicy>(cores, custody);
          supervisor = std::make_unique<Supervisor<sys::CpuPartition, CaptureHostPolicy>>(
              cores, uid, gid, groups, *partition, *policy);
          sys::verify_online_capture_siblings(cores);
        } catch (const sys::CaptureRestorationError&) {
          throw;
        } catch (const std::exception& error) {
          if (std::getenv("MMLTK_CAPTURE_ORDINARY"))
            custody.admission_refused();
          throw ToolError(std::string("capture RT unavailable: ") + error.what(),
                          sys::capture_admission_unavailable_exit);
        }
        return supervisor->run(argv + 6, signals, original, custody);
      },
      [&] {
        if (supervisor)
          supervisor->restore();
        else if (partition)
          partition->restore();
      });
}
