module;
#include "acceptance/tests/wayland/performance_workload.h"
#include "backend/media/capture/capture_transport.h"
#include "backend/media/live/analysis_duration.h"
#include "common/system/capture_placement_protocol.h"
#include "common/system/cpu_partition.h"
#include <nlohmann/json.hpp>
#include <linux/videodev2.h>
#include <sys/socket.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/inotify.h>
#include <sched.h>
#include <poll.h>
#include <pthread.h>
#include <cerrno>
#include <sys/resource.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cstring>
#include <sys/wait.h>
#include <csignal>
#include <unistd.h>
export module mmltk.tools.tests.test_capture_isolation;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.capture_host_policy;
import mmltk.tools.capture_isolation;
import mmltk.tools.capture_run;
import mmltk.tools.capture_comparison;
import mmltk.tools.tool_command;
import mmltk.tools.tests.cpp_test_support;

namespace {
namespace tools = mmltk::tools;
namespace sys = mmltk::common::system;
using tools::testing::require;

void camera_inventory() {
  tools::TemporaryDirectory inventory("mmltk-camera-inventory-");
  const auto& root = inventory.path();
  const auto card = root / "2-4";
  const auto selected = [&] {
    return tools::capture_rt::capture_card(root);
  };
  tools::testing::throws(selected, "empty USB device inventory");
  std::filesystem::create_directory(card);
  tools::write_text(card / "idVendor", "0fd9\n");
  tools::testing::throws(selected, "incomplete USB device inventory");
  tools::write_text(card / "idProduct", "009?\n");
  tools::testing::throws(selected, "invalid USB identity");
  tools::write_text(card / "idProduct", "009a\n");
  require(!selected(), "complete inventory without the card proves absence");
  for (const auto id : {"009b", "009c", "009d"}) {
    tools::write_text(card / "idProduct", id);
    require(selected() == std::filesystem::canonical(card),
            "physical camera identified at each link speed");
  }
  std::filesystem::create_directory_symlink(card, root / "2-4:1.0");
  require(selected().has_value(), "interfaces are not independent cameras");
  std::filesystem::copy(card, root / "2-5", std::filesystem::copy_options::recursive);
  tools::testing::throws(selected, "ambiguous physical capture card inventory");
}

void video_driver_recovery() {
  sys::CapturePlacementRequest request{};
  request.usb = {5, 0, 1, true};
  require(sys::capture_reply_descriptors(request) == 2, "Enter retains two migration descriptors");
  request.operation = sys::CapturePlacementOperation::Ready;
  require(sys::capture_reply_descriptors(request) == 1, "kernel readiness owns one session");
  for (const auto role : sys::capture_writer_roles) {
    request.role = role;
    require(!sys::capture_reply_descriptors(request), "writers cannot receive a kernel session");
  }
  request.role = sys::CaptureWorkerRole::Readiness;
  request.usb.kernel_session = false;
  require(!sys::capture_reply_descriptors(request), "legacy readiness receives no session");
  tools::TemporaryDirectory fixture("mmltk-video-recovery-");
  const auto usb = fixture.path() / "usb", uvc = fixture.path() / "uvcvideo",
             alsa = fixture.path() / "snd-usb-audio";
  const std::array interfaces{usb / "video-control", usb / "video-stream"};
  const auto audio = usb / "audio";
  for (const auto& path : {interfaces[0], interfaces[1], audio, uvc, alsa})
    std::filesystem::create_directories(path);
  std::filesystem::create_directory_symlink(uvc, interfaces[0] / "driver");
  std::filesystem::create_directory_symlink(alsa, audio / "driver");
  tools::capture_rt::CaptureVideoDriverCustody owner;
  tools::testing::throws([&] { owner.prepare(interfaces); }, "old UVC");
  std::filesystem::create_directory_symlink(uvc, interfaces[1] / "driver");
  const auto proc = fixture.path() / "proc", fds = proc / "12/fd";
  std::filesystem::create_directories(fds);
  struct stat video_node{}, meta_node{};
  require(::stat("/dev/null", &video_node) == 0 && ::stat("/dev/zero", &meta_node) == 0,
          "fixture character node identity");
  const std::array nodes{video_node.st_rdev, meta_node.st_rdev};
  for (auto name : {"/dev/null", "/dev/zero"}) {
    std::filesystem::create_symlink(name, fds / "17");
    tools::testing::throws([&] { owner.check_open_nodes(proc, nodes); }, "still open");
    std::filesystem::remove(fds / "17");
  }
  owner.check_open_nodes(proc, nodes);
  owner.prepare(interfaces);
  const auto journal = fixture.path() / "run-custody";
  tools::capture_rt::CaptureRun::create(journal);
  {
    tools::capture_rt::CaptureRun run(journal);
    run.video_binding("usb devnum=13 uvcvideo control stream");
    run.complete(false);
  }
  tools::testing::throws([&] { tools::capture_rt::CaptureRun::settle(journal); },
                         "devnum=13 uvcvideo control stream");
  require(std::filesystem::exists(journal),
          "failed restoration retains the selected binding journal");
  const auto lifetime = fixture.path() / "old-video-function";
  tools::write_text(lifetime, "");
  using mmltk::common::io::ScopedFd;
  ScopedFd video(::open(lifetime.c_str(), O_RDWR | O_CLOEXEC));
  ScopedFd selected_duplicate(::dup(video.get()));
  ScopedFd metadata(::open(lifetime.c_str(), O_RDWR | O_CLOEXEC));
  ScopedFd claim(::open(lifetime.c_str(), O_RDWR | O_CLOEXEC));
  require(::flock(video.get(), LOCK_SH) == 0 && ::flock(metadata.get(), LOCK_SH) == 0,
          "retain old video and metadata descriptions");
  auto claim_old = [&] {
    if (::flock(claim.get(), LOCK_EX | LOCK_NB) < 0)
      throw tools::ToolError("old streaming interface busy");
  };
  tools::testing::throws(
      [&] {
        owner.detach([&] { std::filesystem::remove(interfaces[0] / "driver"); }, claim_old,
                     [] { return false; });
      },
      "busy");
  std::vector<unsigned> released;
  owner.release([&](unsigned i) { released.push_back(i); });
  require(released == std::vector<unsigned>{0},
          "release only owned control after partial admission");
  auto bind = [&](const auto& path) {
    std::filesystem::create_directory_symlink(uvc, path / "driver");
  };
  for (auto* old : {&video, &selected_duplicate, &metadata}) {
    tools::testing::throws([&] { owner.settle_old(claim_old); }, "busy");
    tools::testing::throws([&] { owner.restore(usb, bind); }, "old UVC");
    require(owner.pending() && !std::filesystem::exists(interfaces[0] / "driver"),
            "no reprobe while an old file survives");
    old->reset();
  }
  std::filesystem::remove(interfaces[1] / "driver");
  owner.settle_old(claim_old);
  tools::testing::throws(
      [&] { owner.restore(usb, [](const auto&) { throw tools::ToolError("bind refused"); }); },
      "bind refused");
  require(owner.pending(), "failed rebind retains custody");
  owner.restore(usb, bind);
  owner.restore(usb, bind);
  require(!owner.pending() && std::filesystem::equivalent(interfaces[0] / "driver", uvc) &&
              std::filesystem::equivalent(interfaces[1] / "driver", uvc) &&
              std::filesystem::equivalent(audio / "driver", alsa),
          "last old release precedes verified new video bindings and preserves audio");
}

void partial_and_conflict() {
  camera_inventory();
  video_driver_recovery();
  tools::TemporaryDirectory directory("mmltk-capture-settings-");
  const auto first = directory.path() / "first", second = directory.path() / "second";
  tools::write_text(first, "powersave\n");
  const auto proc = directory.path() / "proc";
  for (const auto* pid : {"12", "13", "self"})
    std::filesystem::create_directories(proc / pid);
  tools::write_text(proc / "12/comm", "ordinary\n");
  tools::write_text(proc / "self/comm", "irqbalance\n");
  using Policy = tools::capture_rt::CaptureHostPolicy;
  const auto pci = directory.path() / "pci", irqs = directory.path() / "sys/kernel/irq",
             affinity = proc / "irq";
  std::filesystem::create_directories(pci / "msi_irqs");
  for (int irq : {31, 32, 33}) {
    tools::write_text(pci / "msi_irqs" / std::to_string(irq), "msix\n");
    std::filesystem::create_directories(irqs / std::to_string(irq));
  }
  for (int irq : {31, 32})
    std::filesystem::create_directories(affinity / std::to_string(irq));
  tools::write_text(irqs / "31/actions", "xhci_hcd\n");
  tools::write_text(irqs / "32/actions", "");
  tools::write_text(irqs / "33/actions", "");
  require(sys::active_pci_irqs(pci, irqs) == std::vector<int>{31},
          "allocated inactive vectors do not own an interrupt route");
  std::filesystem::remove(irqs / "32/actions");
  tools::testing::throws([&] { static_cast<void>(sys::active_pci_irqs(pci, irqs)); }, "actions");
  tools::write_text(irqs / "32/actions", "secondary\n");
  require(sys::active_pci_irqs(pci, irqs) == std::vector<int>({31, 32}),
          "every active MSI handler is checked");
  const auto irq_journal = directory.path() / "irq-admission";
  tools::capture_rt::CaptureRun::create(irq_journal);
  {
    tools::capture_rt::CaptureRun custody(irq_journal);
    sys::CaptureCorePlacement placement{};
    placement.reserved = {4, 5};
    Policy policy(placement, custody);
    tools::write_text(affinity / "31/effective_affinity_list", "4\n");
    tools::write_text(affinity / "32/effective_affinity_list", "0\n");
    {
      tools::ScopedEnvironment ordinary("MMLTK_CAPTURE_ORDINARY", "1");
      policy.admit_interrupts(pci, affinity, irqs);
      require(sys::read_kernel_value(affinity / "31/effective_affinity_list") == "4",
              "ordinary capture preserves the Linux-managed IRQ route");
    }
    tools::ScopedEnvironment isolated("MMLTK_CAPTURE_ORDINARY", "0");
    tools::testing::throws([&] { policy.admit_interrupts(pci, affinity, irqs); }, "overlaps");
    tools::write_text(affinity / "31/effective_affinity_list", "0\n");
    policy.admit_interrupts(pci, affinity, irqs);
    custody.complete(true);
  }
  require(tools::capture_rt::CaptureRun::settle(irq_journal),
          "interrupt admission fixture retires custody");
  std::filesystem::remove_all(pci / "msi_irqs");
  tools::write_text(pci / "irq", "31\n");
  require(sys::active_pci_irqs(pci, irqs) == std::vector<int>{31},
          "legacy IRQ identity retains its active handler");
  tools::write_text(irqs / "31/actions", "");
  tools::testing::throws([&] { static_cast<void>(sys::active_pci_irqs(pci, irqs)); },
                         "no active interrupt handlers");
  tools::write_text(pci / "irq", "0\n");
  tools::testing::throws([&] { static_cast<void>(sys::active_pci_irqs(pci, irqs)); },
                         "interrupt identity unavailable");
  Policy::check_irq_manager(proc);
  tools::testing::throws([&] { Policy::check_irq_manager(proc / "unavailable"); });
  tools::write_text(proc / "12/comm", "irqbalance\n");
  const auto custody_path = directory.path() / "irq-custody";
  tools::capture_rt::CaptureRun::create(custody_path);
  {
    tools::capture_rt::CaptureRun custody(custody_path);
    tools::testing::throws(
        [&] {
          tools::capture_rt::settle_capture_reservation(
              custody,
              [&] {
                Policy::check_irq_manager(proc);
                tools::write_text(first, "performance\n");
                return 0;
              },
              [] {});
        },
        "host irqbalance process 12");
  }
  require(tools::capture_rt::CaptureRun::settle(custody_path) &&
              sys::read_kernel_value(first) == "powersave",
          "competing IRQ owner refused before mutation with settled custody");
  {
    using tools::capture_rt::CaptureRun;
    for (bool unstarted : {false, true}) {
      auto original = CaptureRun::create(custody_path);
      {
        CaptureRun run(custody_path);
        const auto code = tools::capture_rt::settle_capture_reservation(
            run,
            [&] {
              if (unstarted)
                run.admission_refused();
              return sys::capture_admission_unavailable_exit;
            },
            [] {});
        require(code == sys::capture_admission_unavailable_exit, "child status preserved");
      }
      bool retry{};
      require(CaptureRun::settle(custody_path, original, &retry) && retry == unstarted,
              "only a restored pre-fork refusal permits fallback");
    }
    for (std::string_view fault :
         {"replaced", "removed", "cancelled", "unknown", "missing", "restoration"}) {
      auto original = CaptureRun::create(custody_path);
      {
        CaptureRun run(custody_path);
        run.admission_refused();
        run.complete(fault != "restoration");
      }
      if (fault == "removed" || fault == "replaced")
        std::filesystem::remove(custody_path);
      if (fault == "replaced") {
        CaptureRun::create(custody_path);
        CaptureRun replacement(custody_path);
        replacement.admission_refused();
        replacement.complete(true);
      } else if (fault == "missing") {
        require(::ftruncate(original.get(), 1) == 0, "remove cancellation byte");
      } else if (fault == "unknown" || fault == "cancelled") {
        require(::pwrite(original.get(), fault == "unknown" ? "?" : "C", 1, 1) == 1,
                "set cancellation byte");
      }
      bool retry = true;
      const auto settle = [&] {
        return CaptureRun::settle(custody_path, original, &retry);
      };
      if (fault == "restoration")
        tools::testing::throws(settle, "without successful host restoration");
      else
        static_cast<void>(settle());
      require(!retry, "uncertain or cancelled custody cannot launch again");
      if (fault == "replaced" || fault == "restoration")
        require(std::filesystem::exists(custody_path),
                "replacement or failed restoration preserved");
      std::filesystem::remove(custody_path);
    }
    sys::CaptureHostSettings owned;
    owned.set(first, "performance");
    tools::testing::throws([&] { owned.set(directory.path() / "absent", "on"); });
  }
  require(sys::read_kernel_value(first) == "powersave", "partial admission restored");
  using Controls = tools::capture_rt::CaptureHostControls;
  for (const std::string_view observation : {"enabled", "disabled", "failed"}) {
    tools::write_text(second, "auto\n");
    Controls owned;
    owned.observe(observation != "disabled");
    owned.set(Controls::Scope::Device, first, "performance");
    unsigned reads = 0;
    owned.collect(Controls::Scope::Device, [&](tools::json& facts) {
      ++reads;
      facts["usb_power"] =
          sys::read_kernel_value(observation == "failed" ? directory.path() / "absent" : second);
    });
    owned.set(Controls::Scope::Device, second, "on");
    tools::write_text(second, "external\n");
    tools::testing::throws([&] { owned.restore(Controls::Scope::Device); }, "ownership conflict");
    require(reads == (observation == "disabled" ? 0U : 1U) &&
                sys::read_kernel_value(first) == "powersave" &&
                sys::read_kernel_value(second) == "external",
            "observation availability preserves uncontested rollback and the external owner");
  }
}

void refused_and_applied_writes() {
  tools::TemporaryDirectory directory("mmltk-control-refusal-");
  const auto control = directory.path() / "power";
  tools::write_text(control, "auto");
  sys::CaptureHostSettings owner;
  rlimit original{};
  require(::getrlimit(RLIMIT_FSIZE, &original) == 0, "snapshot fixture file limit");
  struct sigaction previous{}, ignore{};
  ignore.sa_handler = SIG_IGN;
  require(::sigaction(SIGXFSZ, &ignore, &previous) == 0, "suppress fixture size fault");
  const rlimit zero{0, original.rlim_max};
  require(::setrlimit(RLIMIT_FSIZE, &zero) == 0, "deny control writes");
  bool refused = false;
  try {
    owner.set(control, "on");
  } catch (const std::system_error&) {
    refused = true;
  }
  ::setrlimit(RLIMIT_FSIZE, &original);
  ::sigaction(SIGXFSZ, &previous, nullptr);
  require(refused && sys::read_kernel_value(control) == "auto",
          "definite refusal preserved prior bytes");
  tools::write_text(control, "on");
  owner.restore();
  require(sys::read_kernel_value(control) == "on",
          "later independent write remained owned externally");
  unsigned checks{};
  tools::testing::throws(
      [&] {
        owner.set(control, "auto", [&] {
          if (++checks == 2)
            throw std::runtime_error("device readback unavailable");
        });
      },
      "readback unavailable");
  require(sys::read_kernel_value(control) == "auto",
          "write applied before failed identity readback");
  owner.restore();
  require(sys::read_kernel_value(control) == "on", "applied control reverted on failed readback");
}

void partition_observations() {
  tools::TemporaryDirectory directory("mmltk-capture-cgroup-");
  const auto leaf = directory.path() / "workers";
  std::filesystem::create_directory(leaf);
  const sys::CaptureCorePlacement placement{
    .node = 1, .workers = {4, 5, 6, 7}, .reserved = {4, 5, 6, 7, 12, 13, 14, 15}};
  tools::write_text(directory.path() / "cgroup.type", "domain threaded");
  tools::write_text(directory.path() / "cpuset.cpus.effective", "0-3,8-11");
  tools::write_text(leaf / "cgroup.type", "threaded");
  tools::write_text(leaf / "pids.max", "0");
  tools::write_text(leaf / "cpuset.cpus.partition", "isolated");
  tools::write_text(leaf / "cpuset.mems.effective", "1");
  for (auto name : {"cpuset.cpus.effective", "cpuset.cpus.exclusive.effective"})
    tools::write_text(leaf / name, "4-7,12-15");
  sys::CpuPartition::inspect(leaf, placement);
  for (const auto& [name, value] : std::array<std::pair<const char*, const char*>, 4>{
         {{"cpuset.cpus.partition", "isolated invalid (hotplug)"},
          {"cpuset.cpus.exclusive.effective", "4-7"},
          {"cpuset.cpus.effective", "4-6,12-14"},
          {"cpuset.mems.effective", "0"}}}) {
    sys::CaptureHostSettings changed;
    changed.set(leaf / name, value);
    tools::testing::throws([&] { sys::CpuPartition::inspect(leaf, placement); }, "lost exclusive");
  }
  tools::write_text(directory.path() / "cpuset.cpus.effective", "0-7");
  tools::testing::throws([&] { sys::CpuPartition::inspect(leaf, placement); }, "lost exclusive");
}

void disconnected_device() {
  tools::TemporaryDirectory directory("mmltk-capture-disconnect-");
  const auto control = directory.path() / "power";
  tools::write_text(control, "auto");
  sys::CaptureHostSettings owner;
  owner.set(control, "on");
  std::filesystem::remove(control);
  tools::write_text(control, "on");
  tools::testing::throws([&] { owner.restore(); }, "replaced");
  require(sys::read_kernel_value(control) == "on", "reconnected device kept its own power policy");
}
namespace fs = std::filesystem;
namespace rt = tools::capture_rt;
using mmltk::common::io::ScopedFd;

void await_fixture_event(int fd, const char* description) {
  pollfd event{fd, POLLIN, 0};
  int result;
  do {
    result = ::poll(&event, 1, 10000);
  } while (result < 0 && errno == EINTR);
  require(result == 1, description);
}

void ready_gate(const fs::path& path, bool signal) {
  ScopedFd fd(::open(path.c_str(), O_RDWR | O_CLOEXEC | O_NONBLOCK));
  require(fd.get() >= 0, "open fixture verification gate");
  if (signal)
    require(::write(fd.get(), "1", 1) == 1, "signal fixture verification gate");
  else {
    await_fixture_event(fd.get(), "wait for synchronized verification");
    char byte{};
    require(::read(fd.get(), &byte, 1) == 1 && byte == '1',
            "observe synchronized fixture verification");
  }
}

struct FixturePartition {
  fs::path leaf;
  bool restored = false;
  sys::CaptureHostSettings controls{};

  fs::path path() const { return leaf; }

  void inspect() const {
    if (fs::remove(leaf / "gate-ready")) {
      ready_gate(leaf / "checking-ready", true);
      ready_gate(leaf / "continue-ready", false);
    }
    if (sys::read_kernel_value(leaf / "cpuset.cpus.partition") != "isolated")
      throw std::runtime_error("fixture partition invalidated");
  }

  fs::path membership(const fs::path& task) const {
    const auto tid = fs::read_symlink(task).filename().string();
    return sys::read_kernel_value(leaf / ("enter-" + tid)) == "0" &&
                   sys::read_kernel_value(leaf / ("leave-" + tid)).empty()
               ? leaf
               : leaf.parent_path();
  }

  std::array<ScopedFd, 2> migration_files(const fs::path& task) {
    const auto tid = fs::read_symlink(task).filename().string();
    std::array<ScopedFd, 2> pair;
    int index = 0;
    for (const auto prefix : {"enter-", "leave-"}) {
      pair[index].reset(
          ::open((leaf / (prefix + tid)).c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0600));
      require(pair[index++].get() >= 0, "open fixture migration file");
    }
    return pair;
  }

  void restore() {
    controls.restore();
    restored = true;
  }
};

struct FixturePolicy {
  // The unprivileged suite observes real scheduling, affinity, locked pages,
  // pidfds and /proc. The packaged admission fixture requires actual SCHED_RR.
  static constexpr sys::CaptureWorkerScheduling scheduling{SCHED_OTHER, 0};
  using enum rt::CaptureHostControls::Scope;
  fs::path dir;
  rt::CaptureHostControls controls{};
  unsigned diagnostic_reads = 0;

  bool publish(auto write) noexcept { return controls.publish(write); }

  void apply(bool observe) {
    controls.observe(observe);
    controls.set(Run, dir / "governor", "performance");
  }

  ScopedFd streaming{};

  void admit_device(const sys::CapturePlacementRequest& request, int) {
    const auto opened =
        fs::path("/proc") / std::to_string(request.tid) / "fd" / std::to_string(request.camera_fd);
    if (!fs::equivalent(dir / "camera", opened))
      throw std::runtime_error("opened camera was replaced");
    if (streaming.get() >= 0) {
      controls.set(Device, dir / "power", "on");
      return;
    }
    streaming.reset(::open(opened.c_str(), O_RDONLY | O_CLOEXEC));
    require(streaming.get() >= 0 && ::flock(streaming.get(), LOCK_EX | LOCK_NB) == 0,
            "retain fixture stream lease");
    controls.set(Device, dir / "power", "on");
    controls.collect(Device, [&](tools::json& facts) {
      ++diagnostic_reads;
      facts["usb_device"] = sys::read_kernel_value(dir / "usb-device");
      if (fs::exists(dir / "gpu-unavailable"))
        facts["gpu_controls_unavailable"] = sys::read_kernel_value(dir / "gpu-unavailable");
    });
    controls.set(Device, dir / "clock", "configured", [&] {
      if (fs::exists(dir / "reject-clock") && sys::read_kernel_value(dir / "clock") == "configured")
        throw std::runtime_error("fixture clock verification failed");
    });
  }

  ScopedFd ready_device(const sys::CapturePlacementRequest& request) {
    if (request.role == sys::CaptureWorkerRole::Readiness &&
        fs::exists(dir / "refuse-after-detach")) {
      tools::write_text(dir / "video-binding", "detached");
      throw std::runtime_error("fixture failed after detachment");
    }
    return {};
  }

  void retire_stream() { streaming.reset(); }

  void release_device() {
    retire_stream();
    if (fs::exists(dir / "video-binding") &&
        sys::read_kernel_value(dir / "video-binding") == "detached") {
      require(fs::exists(dir / "received-refusal"), "client received refusal before reprobe");
      ScopedFd claim(::open((dir / "old-video").c_str(), O_RDONLY | O_CLOEXEC));
      require(claim.get() >= 0 && ::flock(claim.get(), LOCK_EX | LOCK_NB) == 0,
              "last old video handle closed before restoration");
      tools::write_text(dir / "video-binding", "restored");
    }
    controls.restore(Device);
  }

  void restore() {
    release_device();
    controls.restore(Run);
  }
};

struct FixtureWorker {
  ScopedFd socket;
  sys::CaptureLeaderExitWatch leader_exit;
  sys::CapturePlacementRequest request{};
  sys::CapturePacketDescriptors migration;
  int cpu = -1;

  static ScopedFd connect_registration() {
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    auto name = tools::env(sys::capture_endpoint_variable);
    require(!name.empty() && name.size() < sizeof(address.sun_path) - 1,
            "fixture supervisor endpoint");
    std::memcpy(address.sun_path + 1, name.data(), name.size());
    ScopedFd connection(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    require(::connect(connection.get(), reinterpret_cast<sockaddr*>(&address),
                      offsetof(sockaddr_un, sun_path) + 1 + name.size()) == 0,
            "connect production supervisor");
    return connection;
  }

  explicit FixtureWorker(sys::CaptureWorkerRole role, int camera,
                         std::function<void()> granted = {})
      : socket(connect_registration()), leader_exit(socket.get()) {
    request.role = role;
    request.node = 0;
    request.tid = ::gettid();
    request.camera_fd = camera;
    if (role == sys::CaptureWorkerRole::Readiness) {
      auto watch = sys::request_capture_process_watch(socket.get());
      if (granted)
        granted();
      sys::start_capture_process_watch(std::move(watch));
    }
    const auto reply = exchange({}, migration);
    if (reply.cpu < 0)
      throw std::runtime_error(reply.error.data());
    cpu = reply.cpu;
    require(migration.count == 2, "received owned migration files");
    sys::migrate_current_capture_thread(migration.files[0].get());
  }

  sys::CapturePlacementReply exchange(std::span<const int> files,
                                      sys::CapturePacketDescriptors& received) {
    sys::send_capture_packet(socket.get(), std::as_bytes(std::span(&request, 1)), files);
    sys::CapturePlacementReply reply{};
    require(sys::receive_capture_packet(socket.get(), std::as_writable_bytes(std::span(&reply, 1)),
                                        received) == sizeof(reply),
            "receive admission result");
    return reply;
  }

  void ready(const fs::path& dir, std::string_view expected_refusal = {}) {
    cpu_set_t mask;
    CPU_ZERO(&mask);
    CPU_SET(cpu, &mask);
    require(::sched_setaffinity(0, sizeof(mask), &mask) == 0, "pin real fixture worker");
    require(::mlock(&request, sizeof(request)) == 0, "lock fixture worker storage");
    tools::write_text(dir / "workers/cgroup.threads", std::to_string(request.tid));
    request.operation = sys::CapturePlacementOperation::Ready;
    request.locked_bytes = sizeof(request);
    sys::CapturePacketDescriptors received;
    const auto reply = exchange({}, received);
    require(received.count == (reply.cpu < 0 ? 0 : sys::capture_reply_descriptors(request)),
            "exact Ready descriptor count");
    if (expected_refusal.empty())
      require(reply.cpu == cpu, reply.error.data());
    else
      require(reply.cpu < 0 && std::string_view(reply.error.data()).contains(expected_refusal),
              "late Ready refused by stream owner");
  }

  void refused_ready() {
    request.operation = sys::CapturePlacementOperation::Ready;
    request.locked_bytes = 1;
    sys::CapturePacketDescriptors received;
    require(exchange({}, received).cpu < 0, "failed actual membership verification");
  }

  void retire_stream() {
    request.operation = sys::CapturePlacementOperation::RetireStream;
    sys::CapturePacketDescriptors received;
    require(exchange({}, received).cpu == cpu, "readiness retired the streaming reference");
  }

  void leave() {
    sys::migrate_current_capture_thread(migration.files[1].get());
    request.operation = sys::CapturePlacementOperation::Leave;
    sys::CapturePacketDescriptors received;
    require(exchange({}, received).cpu >= 0, "original membership acknowledged");
    leader_exit.disarm();
  }

  void disconnect() {
    leader_exit.disarm();
    socket.reset();
  }
};

// Keep the registered worker's socket open in another thread. EOF then
// witnesses the supervisor acting on the thread pidfd alone.
void await_registration_release(const ScopedFd& held) {
  await_fixture_event(held.get(), "wait for supervisor registration release");
  char byte{};
  require(::recv(held.get(), &byte, 1, MSG_DONTWAIT) == 0,
          "supervisor closed dead thread registration");
}

void retain_stream_custody(const fs::path& dir, int camera) {
  const int result = ::flock(camera, LOCK_EX | LOCK_NB);
  require(result < 0 && errno == EWOULDBLOCK && sys::read_kernel_value(dir / "power") == "on",
          "remaining registration retains stream and device policy");
}

void witness_released_device(const fs::path& dir, int camera) {
  ScopedFd changed(::inotify_init1(IN_CLOEXEC));
  require(changed.get() >= 0 &&
              ::inotify_add_watch(changed.get(), (dir / "power").c_str(), IN_CLOSE_WRITE) >= 0,
          "watch device policy release");
  while (sys::read_kernel_value(dir / "power") != "auto") {
    await_fixture_event(changed.get(), "device policy released after remaining participants");
    alignas(inotify_event) std::array<char, 512> changes{};
    require(::read(changed.get(), changes.data(), changes.size()) > 0,
            "receive device release notification");
  }
  require(::flock(camera, LOCK_EX | LOCK_NB) == 0,
          "last registration released stream and restored device policy");
  require(::flock(camera, LOCK_UN) == 0, "release independent stream witness");
}

void pending_owner(const fs::path& dir, int camera, std::string_view scenario) {
  const bool retire = scenario == "retire-pending", close = scenario == "close-pending";
  const auto leaf = dir / "workers";
  std::array<ScopedFd, 2> gates;
  if (close) {
    unsigned i = 0;
    for (const auto name : {"checking-ready", "continue-ready"}) {
      require(::mkfifo((leaf / name).c_str(), 0600) == 0,
              "create synchronized admission fixture gate");
      gates[i].reset(::open((leaf / name).c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
      require(gates[i++].get() >= 0, "retain fixture gate across event handoff");
    }
  }
  std::promise<void> entered, retired;
  auto owner_entered = entered.get_future(), owner_retired = retired.get_future();
  std::future<ScopedFd> owner;
  // On exceptional exit these producers go out of scope before the joining
  // future, releasing a participant waiting for the next protocol step.
  std::promise<void> writer_entered, writer_left;
  owner = std::async(
      std::launch::async,
      [&, notify_enter = std::move(entered), notify_retire = std::move(retired),
       installed = writer_entered.get_future(), finished = writer_left.get_future()]() mutable {
        auto enter = std::move(notify_enter), release = std::move(notify_retire);
        FixtureWorker readiness(sys::CaptureWorkerRole::Readiness, camera);
        if (retire)
          readiness.ready(dir);
        enter.set_value();
        installed.get();
        if (retire) {
          readiness.retire_stream();
          release.set_value();
          finished.get();
          readiness.leave();
        } else if (close) {
          ready_gate(leaf / "checking-ready", false);
          sys::migrate_current_capture_thread(readiness.migration.files[1].get());
          readiness.disconnect();
          ready_gate(leaf / "continue-ready", true);
          finished.get();
        }
        return std::move(readiness.socket);
      });
  owner_entered.get();
  FixtureWorker pending(sys::CaptureWorkerRole::Writer0, camera);
  if (close)
    tools::write_text(leaf / "gate-ready", "arm");
  writer_entered.set_value();
  ScopedFd held;
  if (retire) {
    owner_retired.get();
    require(
        ::flock(camera, LOCK_EX | LOCK_NB) == 0 && sys::read_kernel_value(dir / "power") == "on",
        "RetireStream released file before pending writer and owner leave");
    require(::flock(camera, LOCK_UN) == 0, "release retirement witness");
  } else if (!close) {
    held = owner.get();
    await_registration_release(held);
    retain_stream_custody(dir, camera);
  }
  pending.ready(dir, "no longer accepts ready");
  if (close)
    retain_stream_custody(dir, camera);
  tools::testing::throws([&] { FixtureWorker next(sys::CaptureWorkerRole::Readiness, camera); },
                         "no longer accepts");
  pending.leave();
  writer_left.set_value();
  if (retire || close)
    held = owner.get();
  witness_released_device(dir, camera);
}

int wait_for_fixture_child(pid_t child, int options = 0) {
  int status{}, result;
  do {
    result = ::waitpid(child, &status, options);
  } while (result < 0 && errno == EINTR);
  require(result == child, "observe enrolled descendant");
  return status;
}

void restart_with_held_responder(const fs::path& dir, int camera, int channel) {
  FixtureWorker first(sys::CaptureWorkerRole::Readiness, camera);
  first.ready(dir);
  int responder = -1;
  for (const auto& entry : fs::directory_iterator("/proc/self/task")) {
    const int tid = std::stoi(entry.path().filename().string());
    if (tid != ::gettid()) {
      require(responder < 0, "one enrolled housekeeping responder");
      responder = tid;
    }
  }
  require(responder > 0 &&
              ::send(channel, &responder, sizeof(responder), MSG_NOSIGNAL) == sizeof(responder),
          "identify outgoing responder");
  char armed{};
  require(::recv(channel, &armed, 1, 0) == 1, "parent armed responder exit-stop");
  first.retire_stream();
  first.leave();
  FixtureWorker next(sys::CaptureWorkerRole::Readiness, camera, [] {
    require(::ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) == 0,
            "trace restart after the next watch grant");
    ::raise(SIGSTOP);
  });
  next.ready(dir);
  next.retire_stream();
  next.leave();
}

void release_held_responder(pid_t child, int channel) {
  int responder = -1;
  require(::recv(channel, &responder, sizeof(responder), 0) == sizeof(responder) && responder > 0,
          "receive exact responder TID");
  require(::ptrace(PTRACE_SEIZE, responder, nullptr, PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL) == 0,
          "hold outgoing responder in kernel exit");
  require(::send(channel, "1", 1, MSG_NOSIGNAL) == 1, "permit immediate stream restart");
  const auto held = wait_for_fixture_child(responder, __WALL);
  require(WIFSTOPPED(held) && (held >> 16) == PTRACE_EVENT_EXIT,
          "outgoing responder held before physical thread retirement");
  const auto armed = wait_for_fixture_child(child);
  require(WIFSTOPPED(armed) && WSTOPSIG(armed) == SIGSTOP,
          "replacement received its own supervisor grant");
  require(
      ::ptrace(PTRACE_SETOPTIONS, child, nullptr, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL) == 0,
      "observe replacement startup wait");
  const auto process = fs::path("/proc") / std::to_string(child);
  for (;;) {
    require(::ptrace(PTRACE_SYSCALL, child, nullptr, nullptr) == 0,
            "step replacement startup to predecessor wait");
    const auto step = wait_for_fixture_child(child);
    require(WIFSTOPPED(step) && WSTOPSIG(step) == (SIGTRAP | 0x80),
            "replacement stayed in startup");
    long number{};
    std::uintptr_t address{};
    require(bool(std::ifstream(process / "syscall") >> number >> std::hex >> address),
            "read replacement startup syscall");
    require(number != SYS_clone && number != SYS_clone3,
            "replacement cannot create a second housekeeping responder during exit");
    if (number != SYS_ppoll
#ifdef SYS_poll
        && number != SYS_poll
#endif
    )
      continue;
    errno = 0;
    const auto word = ::ptrace(PTRACE_PEEKDATA, child, reinterpret_cast<void*>(address), nullptr);
    require(errno == 0, "inspect physical predecessor wait");
    int fd = -1;
    std::memcpy(&fd, &word, sizeof(fd));
    std::ifstream info(process / "fdinfo" / std::to_string(fd));
    bool exact = false;
    for (std::string line; std::getline(info, line);)
      if (line.starts_with("Pid:"))
        exact = std::stoi(line.substr(4)) == responder;
    require(exact, "replacement waits on the retiring responder's own thread pidfd");
    break;
  }
  require(::ptrace(PTRACE_DETACH, child, nullptr, nullptr) == 0 &&
              ::ptrace(PTRACE_DETACH, responder, nullptr, nullptr) == 0,
          "resume admission and release exact predecessor exit");
}

void group_exit(const fs::path& dir, int camera, std::string_view stage) {
  // The supervised root survives its enrolled descendant. Its own pidfd
  // cannot stand in for actual group exit of the process holding the roles.
  const bool trace = stage == "group-exit-stop";
  const bool restart = stage == "group-responder-epilogue";
  const bool final_leader = stage == "group-last-leader",
             final_worker = stage == "group-last-worker";
  int pair[]{-1, -1};
  if (trace || restart)
    require(::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0,
            "open descendant fixture channel");
  ScopedFd parent(pair[0]), descendant(pair[1]);
  const auto child = ::fork();
  require(child >= 0, "fork enrolled descendant");
  if (child == 0) {
    parent.reset();
    if (restart) {
      restart_with_held_responder(dir, camera, descendant.get());
      ::_exit(0);
    }
    if (final_leader || final_worker) {
      // Keep all protocol descriptors and the opened device outside the final
      // application thread's stack. No orderly Leave runs during pthread_exit.
      static ScopedFd device(::fcntl(camera, F_DUPFD_CLOEXEC, 0));
      require(device.get() >= 0, "retain descendant device through thread exit");
      if (final_leader) {
        static FixtureWorker owner(sys::CaptureWorkerRole::Readiness, device.get());
        owner.ready(dir);
      } else {
        std::promise<void> ready;
        auto admitted = ready.get_future();
        std::thread([root = dir, leader = ::pthread_self(),
                     installed = std::move(ready)]() mutable {
          static FixtureWorker owner(sys::CaptureWorkerRole::Readiness, device.get());
          owner.ready(root);
          installed.set_value();
          require(::pthread_join(leader, nullptr) == 0,
                  "last application worker outlived its original leader");
          ::pthread_exit(nullptr);
        }).detach();
        admitted.get();
      }
      ::pthread_exit(nullptr);
    }
    if (trace) {
      require(::ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) == 0,
              "allow fixture parent to observe group leader exit");
      ::raise(SIGSTOP);
    }
    FixtureWorker readiness(sys::CaptureWorkerRole::Readiness, camera);
    if (stage != "group-entered")
      readiness.ready(dir);
    // Retain a second registered task (and the process's shared sockets) at
    // group exit. Admission errors propagate to the outer workload witness.
    std::promise<void> entered;
    auto writer_entered = entered.get_future();
    std::future<void> writer;
    std::promise<void> stop;
    writer = std::async(std::launch::async, [&, signal = std::move(entered),
                                             stopped = stop.get_future()]() mutable {
      auto installed = std::move(signal);
      FixtureWorker member(sys::CaptureWorkerRole::Writer0, camera);
      if (stage != "group-entered")
        member.ready(dir);
      if (trace) {
        const int fd = member.socket.get();
        sys::send_capture_packet(descendant.get(), std::as_bytes(std::span(&member.request.tid, 1)),
                                 std::span(&fd, 1));
      }
      installed.set_value();
      stopped.get();
    });
    writer_entered.get();
    if (stage == "group-retired")
      readiness.retire_stream();
    if (trace)
      ::syscall(SYS_exit_group, 29);
    ::raise(SIGKILL);
    ::_exit(1);
  }
  descendant.reset();
  if (restart)
    release_held_responder(child, parent.get());
  if (trace) {
    const auto initial = wait_for_fixture_child(child);
    require(WIFSTOPPED(initial) && WSTOPSIG(initial) == SIGSTOP,
            "enrolled leader stopped for tracer setup");
    require(
        ::ptrace(PTRACE_SETOPTIONS, child, nullptr, PTRACE_O_TRACEEXIT | PTRACE_O_EXITKILL) == 0 &&
            ::ptrace(PTRACE_CONT, child, nullptr, nullptr) == 0,
        "arm exit stop only on enrolled group leader");
    int writer_tid{};
    sys::CapturePacketDescriptors held;
    require(
        sys::receive_capture_packet(parent.get(), std::as_writable_bytes(std::span(&writer_tid, 1)),
                                    held) == sizeof(writer_tid) &&
            held.count == 1 && writer_tid != child,
        "retain ready sibling socket across group exit");
    const auto stopped = wait_for_fixture_child(child);
    require(
        WIFSTOPPED(stopped) && WSTOPSIG(stopped) == SIGTRAP && (stopped >> 16) == PTRACE_EVENT_EXIT,
        "group-exit caller held in its kernel exit hook");
    const auto task = fs::path("/proc") / std::to_string(child);
    const auto record = sys::read_kernel_value(task / "stat");
    std::istringstream columns(record.substr(record.rfind(')') + 1));
    std::string field;
    for (int column = 3; column < 9; ++column)
      columns >> field;
    unsigned long flags{};
    require((columns >> flags) && !(flags & 0x4UL), "exit hook preceded PF_EXITING");
    await_registration_release(held.files[0]);
    retain_stream_custody(dir, camera);
    require(::ptrace(PTRACE_CONT, child, nullptr, nullptr) == 0,
            "resume exact group exit after supervisor withdrew ready sibling");
  }
  const auto status = wait_for_fixture_child(child);
  if (trace)
    require(WIFEXITED(status) && WEXITSTATUS(status) == 29, "retained original orderly group exit");
  else if (final_leader || final_worker || restart)
    require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
            "descendant retained ordinary process exit");
  else
    require(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL,
            "enrolled descendant died at requested admission stage");
  if (final_leader || final_worker)
    witness_released_device(dir, camera);
}

void retire_sealed_owner(FixtureWorker& owner, int camera) {
  owner.retire_stream();
  require(::flock(camera, LOCK_EX | LOCK_NB) == 0,
          "acknowledged stream release precedes membership Leave");
  auto sealed = std::async(std::launch::async, [&] {
    tools::testing::throws([&] { FixtureWorker late(sys::CaptureWorkerRole::Writer0, camera); },
                           "no longer accepts");
  });
  sealed.get();
  owner.leave();
}

void observation_lifecycle(const fs::path& dir, int camera, std::string_view scenario) {
  using tools::json;
  const bool enabled = scenario == "observe-enabled", disabled = scenario == "observe-disabled";
  const fs::path evidence = tools::env(sys::capture_evidence_variable);
  require(evidence.empty() == disabled, "only available observations reach the workload");
  const auto report = evidence / "observed.json";
  const json run = {{"host_controls",
                     {{fs::canonical(dir / "governor").string(),
                       {{"before", "ordinary"}, {"applied", "performance"}}}}}};
  if (!disabled)
    require(tools::read_json(report).at("host") == run,
            "initial publication contains the applied run policy");
  if (scenario == "observe")
    fs::create_directory(evidence / "observed.next");
  if (scenario == "observe-read-failure")
    fs::remove(dir / "usb-device");
  auto verify_host = [&](const json& expected) {
    if (enabled)
      require(tools::read_json(report).at("host") == expected,
              "published exactly the run and current device facts");
    else if (!disabled)
      require(!fs::exists(report), "failed observation withdrew the last publication");
  };
  fs::rename(dir / "power", dir / "first-power");
  fs::create_symlink("first-power", dir / "power");
  tools::write_text(dir / "gpu-unavailable", "selected GPU UUID unavailable");
  tools::write_text(dir / "reject-clock", "yes");
  tools::testing::throws([&] { FixtureWorker rejected(sys::CaptureWorkerRole::Readiness, camera); },
                         "fixture clock verification failed");
  require(sys::read_kernel_value(dir / "clock") == "default",
          "partial device admission restored its clock");
  witness_released_device(dir, camera);
  verify_host(run);
  fs::remove(dir / "reject-clock");
  tools::write_text(dir / "usb-device", "first");
  auto admit_and_release = [&](int fd, bool first) {
    FixtureWorker owner(sys::CaptureWorkerRole::Readiness, fd);
    owner.ready(dir);
    require(sys::read_kernel_value(dir / "governor") == "performance" &&
                sys::read_kernel_value(dir / "power") == "on" &&
                sys::read_kernel_value(dir / "clock") == "configured",
            "admitted run and device controls across observation modes");
    json expected = run;
    expected["device_controls"] = {
      {fs::canonical(dir / (first ? "first-power" : "second-power")).string(),
       {{"before", "auto"}, {"applied", "on"}}},
      {fs::canonical(dir / "clock").string(), {{"before", "default"}, {"applied", "configured"}}}};
    expected["usb_device"] = first ? "first" : "second";
    if (first)
      expected["gpu_controls_unavailable"] = "selected GPU UUID unavailable";
    verify_host(expected);
    retire_sealed_owner(owner, fd);
    require(::flock(fd, LOCK_UN) == 0, "release external retirement witness");
    witness_released_device(dir, fd);
    require(sys::read_kernel_value(dir / "clock") == "default",
            "release restored the admitted device clock");
    verify_host(run);
  };
  admit_and_release(camera, true);
  fs::remove(dir / "gpu-unavailable");
  fs::remove(dir / "power");
  tools::write_text(dir / "second-power", "auto");
  fs::create_symlink("second-power", dir / "power");
  tools::write_text(dir / "usb-device", "second");
  fs::remove(dir / "camera");
  tools::write_text(dir / "camera", "successor");
  ScopedFd successor(::open((dir / "camera").c_str(), O_RDONLY | O_CLOEXEC));
  admit_and_release(successor.get(), false);
  require(sys::read_kernel_value(dir / "first-power") == "auto",
          "successor left the released device untouched");
}

void verify_observation_signals(bool blocked, bool already_pending) {
  sigset_t mask{}, pending{};
  require(::pthread_sigmask(SIG_BLOCK, nullptr, &mask) == 0 && ::sigpending(&pending) == 0,
          "read fixture signal policy");
  for (const int signal : {SIGXFSZ, SIGPIPE}) {
    struct sigaction action{};
    require(::sigaction(signal, nullptr, &action) == 0 && action.sa_handler == SIG_DFL &&
                ::sigismember(&mask, signal) == blocked &&
                ::sigismember(&pending, signal) == already_pending,
            "optional output restored the original signal policy");
  }
}

int admission_client(const fs::path& dir, std::string_view scenario) {
  tools::write_text(dir / "workload-started", "yes");
  if (scenario.starts_with("limit-")) {
    verify_observation_signals(scenario == "limit-pending", false);
    require(!std::getenv(sys::capture_evidence_variable) &&
                sys::read_kernel_value(dir / "governor") == "performance",
            "workload ran under admitted host policy after initial observation failed");
    return 0;
  }
  ScopedFd camera(::open((dir / "camera").c_str(), O_RDONLY | O_CLOEXEC));
  if (scenario.starts_with("observe")) {
    observation_lifecycle(dir, camera.get(), scenario);
    return 0;
  }
  if (scenario == "old-placement") {
    auto registration = FixtureWorker::connect_registration();
    auto watch = sys::request_capture_process_watch(registration.get());
    sys::CapturePlacementRequest old{};
    sys::send_capture_packet(
        registration.get(),
        std::as_bytes(std::span(&old, 1)).first(offsetof(sys::CapturePlacementRequest, usb)));
    for (;;)
      ::pause();
  }
  if (scenario.starts_with("group-"))
    group_exit(dir, camera.get(), scenario);
  if (scenario == "pending-owner-death" || scenario == "retire-pending" ||
      scenario == "close-pending")
    pending_owner(dir, camera.get(), scenario);
  if (scenario == "pending-only" || scenario == "watch-only") {
    auto dead = std::async(std::launch::async, [&] {
      if (scenario == "watch-only") {
        auto socket = FixtureWorker::connect_registration();
        sys::start_capture_process_watch(sys::request_capture_process_watch(socket.get()));
        return socket;
      }
      FixtureWorker owner(sys::CaptureWorkerRole::Readiness, camera.get());
      return std::move(owner.socket);
    });
    const auto held = dead.get();
    await_registration_release(held);
    witness_released_device(dir, camera.get());
  }
  FixtureWorker readiness(sys::CaptureWorkerRole::Readiness, camera.get());
  if (scenario.starts_with("group-"))
    readiness.ready(dir);
  if (scenario == "pending-writer") {
    auto worker = [&](bool leave) {
      FixtureWorker writer(sys::CaptureWorkerRole::Writer0, camera.get());
      if (leave)
        writer.leave();
      return std::move(writer.socket);
    };
    const auto held = std::async(std::launch::async, worker, false).get();
    await_registration_release(held);
    retain_stream_custody(dir, camera.get());
    std::async(std::launch::async, worker, true).get();
  }
  if (scenario.starts_with("failed-direct-")) {
    tools::write_text(dir / "old-video", "");
    ScopedFd old(::open((dir / "old-video").c_str(), O_RDONLY | O_CLOEXEC));
    require(old.get() >= 0 && ::flock(old.get(), LOCK_SH) == 0,
            "retain old source until Ready refusal");
    tools::write_text(dir / "refuse-after-detach", "yes");
    readiness.ready(dir, "failed after detachment");
    tools::write_text(dir / "received-refusal", "yes");
    if (scenario == "failed-direct-death")
      ::raise(SIGKILL);
    old.reset();
    readiness.retire_stream();
    readiness.leave();
    return 0;
  }
  if (scenario == "ready-process-death") {
    readiness.ready(dir);
    ::raise(SIGKILL);
  }
  if (scenario == "worker-exit" || scenario == "ready-leave") {
    auto writer = std::async(std::launch::async, [&] {
      FixtureWorker worker(sys::CaptureWorkerRole::Writer0, camera.get());
      worker.ready(dir);
      auto file = fs::path(tools::env(sys::capture_evidence_variable)) / "observed.json";
      tools::write_text(dir / "observation", file.string());
      const auto workers = tools::read_json(file).at("active_workers");
      require(workers.size() == 1 && workers[0].at("pid") == ::getpid() &&
                  workers[0].at("tid") == ::gettid() &&
                  workers[0].at("role") == static_cast<int>(sys::CaptureWorkerRole::Writer0) &&
                  workers[0].at("scheduler") == FixturePolicy::scheduling.policy &&
                  workers[0].at("priority") == FixturePolicy::scheduling.priority,
              "supervisor observed the enrolled live task with the fixture scheduler");
      if (scenario == "ready-leave")
        worker.leave();
      // The thread exits with its control socket still open in the process.
      return std::move(worker.socket);
    });
    auto held = writer.get();
    if (scenario == "worker-exit")
      for (;;)
        ::pause();
  }
  if (scenario == "death")
    ::raise(SIGKILL);
  if (scenario == "invalidation") {
    tools::write_text(dir / "workers/cpuset.cpus.partition", "invalid");
    for (;;)
      ::pause();
  }
  if (scenario == "disconnect") {
    readiness.disconnect();
    for (;;)
      ::pause();
  }
  if (scenario == "partial" || scenario == "replace") {
    if (scenario == "replace") {
      fs::remove(dir / "camera");
      tools::write_text(dir / "camera", "new");
    }
    auto writer = std::async(std::launch::async, [&] {
      if (scenario == "replace") {
        tools::testing::throws(
            [&] { FixtureWorker refused(sys::CaptureWorkerRole::Writer0, camera.get()); },
            "replaced");
        return;
      }
      FixtureWorker worker(sys::CaptureWorkerRole::Writer0, camera.get());
      worker.refused_ready();
      worker.leave();
    });
    writer.get();
  }
  if (scenario == "queued-release") {
    readiness.ready(dir);
    for (auto op :
         {sys::CapturePlacementOperation::RetireStream, sys::CapturePlacementOperation::Leave}) {
      if (op == sys::CapturePlacementOperation::Leave)
        sys::migrate_current_capture_thread(readiness.migration.files[1].get());
      readiness.request.operation = op;
      sys::send_capture_packet(readiness.socket.get(),
                               std::as_bytes(std::span(&readiness.request, 1)));
    }
    require(::shutdown(readiness.socket.get(), SHUT_WR) == 0,
            "close request stream after ordered releases");
    for (unsigned i = 0; i < 2; ++i) {
      sys::CapturePlacementReply reply;
      sys::CapturePacketDescriptors received;
      require(sys::receive_capture_packet(readiness.socket.get(),
                                          std::as_writable_bytes(std::span(&reply, 1)),
                                          received) == sizeof(reply) &&
                  reply.cpu == readiness.cpu && !received.count,
              "acknowledge each queued release before EOF");
    }
    witness_released_device(dir, camera.get());
    return 0;
  }
  if (scenario == "lost-release") {
    readiness.request.operation = sys::CapturePlacementOperation::RetireStream;
    sys::migrate_current_capture_thread(readiness.migration.files[1].get());
    require(::shutdown(readiness.socket.get(), SHUT_RD) == 0,
            "discard stream release acknowledgement");
    sys::send_capture_packet(readiness.socket.get(),
                             std::as_bytes(std::span(&readiness.request, 1)));
    // Blocking on the independent open description witnesses physical release
    // even when the client never receives an acknowledgement.
    require(::flock(camera.get(), LOCK_EX) == 0,
            "physical stream custody retired after lost reply");
    return 0;
  }
  retire_sealed_owner(readiness, camera.get());
  if (scenario == "ready-leave") {
    require(::flock(camera.get(), LOCK_UN) == 0, "release external retirement witness");
    FixtureWorker next(sys::CaptureWorkerRole::Readiness, camera.get());
    next.ready(dir);
    next.retire_stream();
    next.leave();
  }
  return 0;
}

void comparison_evidence() {
  using tools::json;
  const std::string governor = "/sys/devices/system/cpu/cpufreq/policy4/scaling_governor";
  const json before = {
    {"capture_controls", {{governor, "powersave"}}},
    {"cpus", {{"cpu4", {{"governor", "powersave"}, {"governor_control", governor}}}}}};
  json after = before;
  after["capture_controls"][governor] = "performance";
  after["cpus"]["cpu4"]["governor"] = "performance";
  const json host = {
    {"gpu_pci", "0000:01:00.0"},
    {"host_controls", {{governor, {{"before", "powersave"}, {"applied", "performance"}}}}},
    {"gpu_controls", {{"persistence", {{"before", "Disabled"}, {"applied", "Enabled"}}}}}};
  const json gpu = {{"rows", "00000000:01:00.0, Disabled, 100, 200\n"}};
  const auto compare = [&](const json& origin, const json& treatment, const json& measurement) {
    auto policy = treatment;
    rt::compare_capture_policies(host, origin, policy, gpu, measurement);
  };
  const json applied = {{"rows", "00000000:01:00.0, Enabled, 100, 200\n"}};
  compare(before, after, applied);
  auto wrong = before;
  wrong["capture_controls"][governor] = "userspace";
  tools::testing::throws([&] { compare(wrong, after, applied); }, "transition mismatch");
  tools::testing::throws([&] { compare(before, after, gpu); }, "transition mismatch");
  tools::testing::throws([&] { compare(before, after, json::object()); }, "unavailable");
  tools::testing::throws(
      [&] { compare(before, after, {{"rows", "00000000:01:00.0, Enabled, 100, 300"}}); },
      "independent configured GPU");
  const std::array reserved{4, 12};
  require(sys::capture_irq_route_matches(reserved, "0-3", "0-3") &&
              !sys::capture_irq_route_matches(reserved, "0-3", "1-3") &&
              !sys::capture_irq_route_matches(reserved, "4", "4") &&
              !sys::capture_irq_route_matches(reserved, "", ""),
          "endpoint IRQ route must be observed and disjoint");
  using mmltk::backend::media::capture::CaptureTransport;
  const std::string power_control = "/sys/devices/pci0000:00/0000:00:14.0/usb2/2-4/power/control";
  const auto usb_run = [&](CaptureTransport route, int launch) {
    const bool direct = route != CaptureTransport::V4l2;
    json camera = {{"path", "/dev/video0"},
                   {"usb_path", "2-4"},
                   {"usb_mbps", 10000.0},
                   {"transport", mmltk::frameworks::reflection::enum_name(route)},
                   {"identity",
                    {{"idVendor", "0fd9"},
                     {"idProduct", "009b"},
                     {"busnum", "2"},
                     {"devnum", "4"},
                     {"bcdDevice", "0100"},
                     {"serial", nullptr}}},
                   {"video_drivers", {{"2-4:1.0", direct ? "usbfs" : "uvcvideo"}}},
                   {"width", 1920},
                   {"height", 1080},
                   {"format", V4L2_PIX_FMT_BGR24},
                   {"stride", 5760},
                   {"colorspace", 0},
                   {"quantization", 0},
                   {"ycbcr_enc", 0},
                   {"xfer_func", 0},
                   {"rate", {5000000, 20833}}};
    if (direct)
      camera.update({{"request_bytes", 32768},
                     {"request_depth", 32},
                     {"persistent_dma", true},
                     {"cuda_registered", false}});
    json host = {{"xhci_irqs", {{"31", "0-3"}}},
                 {"controller", "0000:00:14.0"},
                 {"usb_device", "2-4"},
                 {"usb_power", "on"},
                 {"rt_runtime_us", "950000"},
                 {"rt_period_us", "1000000"},
                 {"gpu_pci", "0000:01:00.0"},
                 {"gpu_persistence", "Enabled"},
                 {"gpu_application_clocks_mhz", "100,200"},
                 {"prior_gpu_persistence", launch % 2 ? "Enabled" : "Disabled"}};
    if (direct)
      host.update({{"usb_control_interface", 0}, {"usb_stream_interface", 1}});
    json workers = json::array();
    for (unsigned i = 0; i < (direct ? sys::capture_worker_roles.size() : 1U); ++i) {
      const auto role = direct && launch % 2 ? sys::capture_worker_roles.size() - 1 - i : i;
      workers.push_back({{"role", role},
                         {"pid", 1000 + launch},
                         {"tid", 1000 + launch + role},
                         {"cpu", 4 + role},
                         {"numa_node", 0},
                         {"scheduler", sys::capture_worker_scheduling.policy},
                         {"priority", sys::capture_worker_scheduling.priority},
                         {"locked_bytes", 4096 * (1 + launch)}});
    }
    const json schedule = {
      {"mode", "isolated-active"},
      {"verified", true},
      {"irq_route_verified", true},
      {"all_four_active", direct},
      {"active_workers", workers},
      {"node", 0},
      {"reserved", {4, 5, 6, 7}},
      {"worker_cpus", {4, 5, 6, 7}},
      {"controller_observed", {{"pci", "0000:00:14.0"}, {"usb", "2-4"}, {"irqs", {"31"}}}},
      {"xhci_interrupts",
       {{"31", {{"actions", "xhci_hcd"}, {"effective_cpus", "0-3"}, {"count", 1000 + launch}}}}},
      {"host", host}};
    json policy = {
      {"camera", camera},
      {"rt_runtime_us", "950000"},
      {"rt_period_us", "1000000"},
      {"usb_power_control", power_control},
      {"capture_controls", {{governor, "performance"}, {power_control, "on"}}},
      {"wayland_current_outputs",
       json::array({{{"name", "headless"},
                     {"current_mode", "width: 1920 px, height: 1080 px, refresh: 60.000 Hz"}}})},
      {"gpu",
       {{"columns", "uuid,driver_version,power.limit,clocks.max.graphics,clocks.max.memory"},
        {"rows", "GPU-card, 555.0, 300.0, 2000, 10000\n"}}}};
    for (int cpu = 4; cpu < 8; ++cpu)
      policy["cpus"]["cpu" + std::to_string(cpu)] = {
        {"core", std::to_string(cpu)}, {"package", "0"}, {"siblings", std::to_string(cpu)}};
    const json platform = {{"capture_scheduling", schedule},
                           {"clock_policy", policy},
                           {"gpu_configured_clocks", applied}};
    return json{
      {"capture_scheduling", schedule},
      {"platform", platform},
      {"after_analysis", platform},
      {"fixture",
       {{"clock_policy", policy},
        {"model_sha256", "model"},
        {"older_than_period", {{"origin", direct ? "UVC" : "G_PARM"}}}}},
      {"transport_observability", {{"restoration_verified", direct ? json(true) : json(nullptr)}}}};
  };
  constexpr auto usb_route = CaptureTransport::UsbDmaRows;
  const auto runs = [&](int pair) {
    return std::array{usb_run(CaptureTransport::V4l2, 10 * pair),
                      usb_run(usb_route, 10 * pair + pair % 2)};
  };
  const std::array images{std::string("image A"), std::string("image A")};
  const std::array validations{std::string("validation A"), std::string("validation A")};
  json reference;
  const auto compare_pair = [&](const auto& pair) {
    return rt::compare_usb_treatment(pair, usb_route, images, validations, reference);
  };
  for (int pair = 1; pair <= 5; ++pair)
    require(compare_pair(runs(pair)),
            "five stable same-image pairs with new PIDs, TIDs and IRQ counts");
  require(reference.at("candidate")
                  .at("fixture")
                  .at("clock_policy")
                  .at("camera")
                  .at("cuda_registered") == false,
          "observed staged request storage retained");
  const auto rejected = [&](int status, const auto& operation, std::string_view reason = {},
                            const std::source_location location = std::source_location::current()) {
    try {
      operation();
    } catch (const tools::ToolError& error) {
      require(error.status == status && (reason.empty() || reason == error.what()), error.what(),
              location);
      return;
    }
    require(false, "expected comparison rejection", location);
  };
  const auto reject_pair = [&](int status, const auto& pair,
                               std::source_location location = std::source_location::current()) {
    rejected(status, [&] { compare_pair(pair); }, {}, location);
  };
  for (const unsigned count : {1U, 3U}) {
    const json extent = {1920, 1080};
    const std::string file(64, 'a'), descriptor(64, 'b');
    json rectangles = json::array();
    for (unsigned i = 0; i < count; ++i)
      rectangles.push_back({10 + 500 * i, 100, 432, 432});
    const json model = {{"artifact_sha256", file},
                        {"descriptor_sha256", descriptor},
                        {"companion_sha256", nullptr},
                        {"preset", "fixture"},
                        {"resolution", 384},
                        {"queries", 300},
                        {"classes", 91},
                        {"selected", 300},
                        {"provider", "weights"},
                        {"precision", "Float16"},
                        {"input_scalar", "Half"},
                        {"score_scalar", "Half"},
                        {"masks", false},
                        {"keypoints", false}};
    const json sampled = {10, 100, 432 + 500 * (count - 1), 432};
    const json fixture = {{"source_geometry", extent},
                          {"crop", sampled},
                          {"ordered_crops", rectangles},
                          {"model_sha256", file},
                          {"admitted_model", model}};
    const auto browser = [](bool candidate) {
      return json{{"capture_session", candidate ? "73" : "54"}, {"capture_session_changed", false}};
    };
    const auto role = [&](bool candidate) {
      const auto session = candidate ? 4 : 9, generation = candidate ? 1 : 3;
      json a = {{"crops", json::array()},
                {"source_extent", extent},
                {"sampled", sampled},
                {"provider_frames", 25},
                {"display_session", session},
                {"session", session},
                {"display_model", generation},
                {"model_generation", generation},
                {"capture_session", session + 10},
                {"capture_generation", 1},
                {"geometry_session", candidate ? 73 : 54},
                {"geometry_generation", 2},
                {"installation_generation", generation},
                {"missing_source", 0},
                {"invalid_source", 0},
                {"mismatched_frames", 0},
                {"display_changes", 0},
                {"incomplete_frames", 0},
                {"readback_failures", 0}};
      for (unsigned i = 0; i < count; ++i)
        a["crops"].push_back({{"source", rectangles.at(i)},
                              {"artifact_sha256", file},
                              {"descriptor_sha256", descriptor},
                              {"companion_sha256", nullptr},
                              {"measure_detector", true},
                              {"scores", {1, 300, 91}},
                              {"provider", "weights"},
                              {"provider_generation", generation + i},
                              {"input_resolution", 384},
                              {"input_scalar", "Half"},
                              {"score_scalar", "Half"},
                              {"precision", "Float16"},
                              {"masks", false},
                              {"keypoints", false},
                              {"proposals", true},
                              {"admitted_masks", false},
                              {"admitted_keypoints", false},
                              {"selected", 300},
                              {"operation", rt::selection_role(candidate)},
                              {"ordered", candidate ? 300 : 27300},
                              {"key_bytes", candidate ? 218400 : 0},
                              {"eager_key_bytes", candidate ? 218400 : 0},
                              {"captured_key_bytes", 0}});
      auto& joined = a["matched_provider_commits"];
      joined = {{"scope", "distinct_forward"},
                {"overflow", false},
                {"observed_commits", 25},
                {"matched", 24},
                {"unmatched", 1},
                {"ambiguous", 0}};
      for (auto prefix : {std::string{}, std::string{"estimated_"}}) {
        for (auto suffix : {"arrival_to_analyzed_commit", "source_timestamp_to_analyzed_commit"}) {
          a[prefix + suffix] = {{"count", prefix.empty() ? 25 : 0}, {"overflow", false}};
          joined[prefix + suffix] = {{"count", prefix.empty() ? 24 : 0}};
          if (prefix.empty())
            joined[prefix + suffix]["p50_ns"] = 154;
        }
      }
      return json{
        {"analysis", a}, {"presented_analyzed_products", 12}, {"estimated_analyzed_products", 1}};
    };
    const auto stable = role(false), bounded = role(true);
    const auto admit = [&](const json& source, bool candidate) {
      return rt::selection_treatment(source, fixture, browser(candidate), count, candidate);
    };
    require(admit(stable, false) == admit(bounded, true),
            "matching ordered treatments across independent process and source-buffer identities");
    const auto reject_candidate = [&](int status, const json& report, std::string_view reason = {},
                                      std::source_location location =
                                          std::source_location::current()) {
      rejected(status, [&] { admit(report, true); }, reason, location);
    };
    reject_candidate(2, json::object());
    rejected(2, [&] { rt::selection_treatment(stable, fixture, browser(false), count, true); });
    for (auto field : {"operation",
                       "provider",
                       "input_scalar",
                       "score_scalar",
                       "precision",
                       "input_resolution",
                       "scores",
                       "selected",
                       "ordered",
                       "key_bytes",
                       "eager_key_bytes",
                       "captured_key_bytes",
                       "masks",
                       "keypoints",
                       "proposals",
                       "admitted_masks",
                       "admitted_keypoints",
                       "measure_detector",
                       "provider_generation",
                       "artifact_sha256",
                       "descriptor_sha256",
                       "companion_sha256"}) {
      auto missing = bounded;
      missing["analysis"]["crops"].back().erase(field);
      reject_candidate(2, missing);
    }
    const json invalid_fields{
      {"input_scalar", 16}, {"precision", nullptr},   {"input_resolution", 384.5},
      {"scores", {1, 300}}, {"selected", 0},          {"ordered", -1},
      {"key_bytes", -1},    {"eager_key_bytes", "0"}, {"captured_key_bytes", false},
      {"masks", 1}};
    for (const auto& [field, value] : invalid_fields.items()) {
      auto malformed = bounded;
      malformed["analysis"]["crops"].back()[field] = value;
      reject_candidate(2, malformed);
    }
    const auto first_failure = [&](json faults, std::string_view missing, std::string_view reason) {
      auto malformed = bounded;
      auto& crop = malformed["analysis"]["crops"].back();
      crop.update(faults);
      if (!missing.empty())
        crop.erase(std::string(missing));
      reject_candidate(2, malformed, reason);
    };
    first_failure({{"masks", 1}, {"key_bytes", -1}}, {}, "executed crop flag unavailable: masks");
    first_failure({{"provider", ""}, {"operation", ""}}, {},
                  "executed crop fact unavailable: provider");
    first_failure({{"measure_detector", 0}}, "scores",
                  "executed crop flag unavailable: measure_detector");
    first_failure({{"selected", 0}}, "input_resolution",
                  "physical ranking shape or provider unavailable");
    first_failure({{"provider_generation", 0}}, "captured_key_bytes",
                  "physical ranking shape or provider unavailable");
    const auto reject_analysis = [&](int status, const auto& mutate,
                                     std::source_location location =
                                         std::source_location::current()) {
      auto candidate = bounded;
      mutate(candidate.at("analysis"));
      reject_candidate(status, candidate, {}, location);
    };
    reject_analysis(2, [](json& data) { data["crops"].back()["scores"] = {1, 0, 91}; });
    reject_analysis(3, [](json& data) { data["crops"].back()["scores"] = {1, 299, 91}; });
    reject_analysis(3, [](json& data) { data["crops"].back()["score_scalar"] = "Float"; });
    reject_analysis(3, [](json& data) { data["mismatched_frames"] = 1; });
    reject_analysis(2, [](json& data) { data["incomplete_frames"] = 1; });
    reject_analysis(3, [](json& data) { data["geometry_session"] = data.at("capture_session"); });
    reject_analysis(2, [](json& data) { data["provider_frames"] = "25"; });
    reject_analysis(3, [](json& data) { data["crops"].back()["proposals"] = false; });
    reject_analysis(3, [](json& data) { data["sampled"][1] = 0; });
    reject_analysis(3, [](json& data) { data["crops"].back()["source"][0] = 19; });
    reject_analysis(
        2, [](json& data) { data["crops"].back()["operation"] = rt::selection_role(false); });
    reject_analysis(2, [](json& data) { data["matched_provider_commits"]["ambiguous"] = 1; });
    reject_analysis(2, [](json& data) { data["matched_provider_commits"]["overflow"] = true; });
    reject_analysis(2, [](json& data) { data["arrival_to_analyzed_commit"]["count"] = 24; });
    reject_analysis(2, [](json& data) {
      data["matched_provider_commits"]["source_timestamp_to_analyzed_commit"]["count"] = 23;
    });  // Every raw arrival has a source, so every matched arrival must too.
    auto change = bounded;
    change["analysis"]["missing_source"] = 25;
    change["analysis"]["source_timestamp_to_analyzed_commit"]["count"] = 0;
    change["analysis"]["matched_provider_commits"]["source_timestamp_to_analyzed_commit"] = {
      {"count", 0}};
    require(admit(change, true) == admit(bounded, true),
            "missing source timestamp preserves arrival evidence");
    const auto available = rt::analyzed_ages(change);
    require(available.at("source_timestamp_to_analyzed_commit").is_null() &&
                available.at("arrival_to_analyzed_commit").at("count") == 24,
            "each origin independently available");
    change["analysis"]["missing_source"] = 10;
    change["analysis"]["invalid_source"] = 15;
    require(admit(change, true) == admit(bounded, true),
            "invalid source clocks retain independent arrival coverage");
    change["analysis"]["invalid_source"] = 14;
    reject_candidate(2, change);
    reject_analysis(2, [](json& data) { data["matched_provider_commits"]["matched"] = 23; });
    reject_analysis(2, [](json& data) { data["provider_frames"] = 23; });
    const auto unavailable_inventory = [&](const json& report) {
      reject_candidate(2, report);
      const auto ages = rt::analyzed_ages(report);
      const auto& evidence = report.at("analysis");
      const auto& coverage = ages.at("coverage");
      require(coverage.at("provider_frames") == evidence.at("provider_frames") &&
                  coverage.at("observed_commits") ==
                      evidence.at("matched_provider_commits").at("observed_commits") &&
                  ages.at("arrival_to_analyzed_commit").is_null() &&
                  ages.at("source_timestamp_to_analyzed_commit").is_null(),
              "contradictory inventory preserves counts without matched ages");
    };
    constexpr auto inventory_capacity =
        mmltk::backend::media::live::performance::analysis_inventory_capacity;
    for (const bool providers : {false, true}) {
      change = bounded;
      auto& analysis = change["analysis"];
      for (const auto total : {inventory_capacity, inventory_capacity + 1}) {
        if (providers)
          analysis["provider_frames"] = total;
        else {
          analysis["arrival_to_analyzed_commit"]["count"] = total;
          analysis["source_timestamp_to_analyzed_commit"]["count"] = total;
          analysis["matched_provider_commits"]["observed_commits"] = total;
          analysis["matched_provider_commits"]["unmatched"] = total - 24;
        }
        if (total == inventory_capacity) {
          require(admit(change, true) == admit(bounded, true) &&
                      rt::analyzed_ages(change).at("arrival_to_analyzed_commit").at("count") == 24,
                  "exact analysis inventory capacity remains available");
        } else
          unavailable_inventory(change);
      }
    }
    change = bounded;
    change["analysis"]["matched_provider_commits"]["observed_commits_at_least"] =
        inventory_capacity + 1;
    unavailable_inventory(change);
    require(rt::analyzed_ages(change).at("coverage").at("observed_commits_at_least") ==
                inventory_capacity + 1,
            "retain contradictory lower bound");
    change = bounded;
    change["presented_analyzed_products"] = "12";
    reject_candidate(2, change);
    change = bounded;
    auto& legacy = change["analysis"]["matched_provider_commits"];
    legacy.erase("scope");
    legacy.erase("matched");
    const auto prior = rt::analyzed_ages(change);
    require(prior.at("coverage").at("scope") == "first_source" &&
                prior.at("arrival_to_analyzed_commit").at("count") == 24,
            "saved first-source reports preserve historical endpoints");
    reject_candidate(2, change);
    legacy["scope"] = "first_source";
    reject_candidate(2, change);
    legacy["scope"] = "unknown";
    reject_candidate(2, change);
    require(rt::analyzed_ages(change).at("arrival_to_analyzed_commit").is_null(),
            "unrecognized coverage is unavailable");
    change = bounded;
    auto& mixed = change["analysis"];
    for (const std::string origin :
         {"arrival_to_analyzed_commit", "source_timestamp_to_analyzed_commit"}) {
      mixed[origin]["count"] = 22;
      mixed["estimated_" + origin]["count"] = 3;
      mixed["matched_provider_commits"][origin]["count"] = 21;
      mixed["matched_provider_commits"]["estimated_" + origin] = {{"count", 3}, {"p50_ns", 90}};
    }
    require(admit(change, true) == admit(bounded, true),
            "confirmed and estimated distinct ages coexist independently of v2");
    const auto historical = rt::analyzed_ages(nullptr);
    require(
        historical.size() == 5 &&
            std::ranges::all_of(historical, [](const auto& sample) { return sample.is_null(); }),
        "explicit historical endpoint absence");
  }
  {
    json route = {{"known", true}, {"changed", false}, {"pitch", 1920}};
    json report;
    auto& control = report["retained_reader"] = {{"complete", true},
                                                 {"pixel_error", ""},
                                                 {"stage", "retained-reader"},
                                                 {"capture_route", route}};
    auto& source = control["native"]["source_to_display"] = {
      {"overflow", false}, {"stale", 0}, {"duplicates", 0}, {"invalid_clocks", 0}};
    auto& rows = source["operation_evidence"] = json::array();
    for (const std::string name : {"direct_sample", "final_output", "exclusive_edit"}) {
      const auto id = rows.size() + 1;
      auto ops = json::array();
      for (const auto kind : {"snapshot", "in_place", "restore", "output"}) {
        if (name == "direct_sample" ||
            (name == "final_output") != (std::string_view(kind) == "output"))
          continue;
        const auto begin = 100 + ops.size() * 100;
        ops.push_back({{"kind", kind},
                       {"gpu_ns", 10},
                       {"wall_ns", 15},
                       {"read_bytes", 21},
                       {"write_bytes", 9},
                       {"begin_ns", begin},
                       {"end_ns", begin + 15}});
      }
      rows.push_back({{"complete", true},
                      {"pixels_verified", true},
                      {"independent", true},
                      {"route", name},
                      {"session", 9},
                      {"ordinal", id},
                      {"revision", id},
                      {"publication", id},
                      {"transfer", id},
                      {"allocation", 5},
                      {"charged_bytes", 11059200},
                      {"release_ns", 250},
                      {"operations", ops}});
    }
    const auto require_control = [&] {
      rt::require_retained_reader(report, route);
    };
    require_control();
    route.update({{"camera", "UsbVramDma"},
                  {"active_hdmi", true},
                  {"verified", false},
                  {"qualification_run", false}});
    control["capture_route"] = route;
    require_control();
    route["active_hdmi"] = false;
    control["capture_route"] = route;
    rejected(2, require_control);
    route["active_hdmi"] = true;
    route["verified"] = true;
    control["capture_route"] = route;
    rejected(2, require_control);
    route["verified"] = false;
    route["qualification_run"] = true;
    control["capture_route"] = route;
    require_control();
    rows[2]["operations"][2]["gpu_ns"] = nullptr;
    rejected(2, require_control);
    rows[2]["operations"][2]["gpu_ns"] = 10;
    rows[2]["publication"] = 2;
    rejected(2, require_control);
    rows[2]["publication"] = 3;
    rows[2]["pixels_verified"] = false;
    rejected(2, require_control);
    rows.erase(rows.begin() + 2);
    rejected(2, require_control);
  }
  using Stage = mmltk::acceptance::wayland::WorkloadStage;
  for (const bool dma : {false, true}) {
    const json mode = {{"geometry", {1280, 720}},
                       {"rate", dma ? json{120, 1} : json{60000, 1001}},
                       {"transport", dma ? "dma-buf" : "shm"},
                       {"spa_video_format", 8},
                       {"modifier", dma ? json(0u) : json(nullptr)},
                       {"planes", 1}};
    const json fixture = {{"screen_source", mode}, {"crop", {7, 9, 30, 20}}};
    rt::compare_screen_admission(fixture, fixture, nullptr);
    rt::compare_screen_admission(fixture, fixture, &fixture);
    for (const bool baseline_role : {false, true}) {
      json disputed = fixture;
      const auto admit = [&] {
        rt::compare_screen_admission(baseline_role ? disputed : fixture,
                                     baseline_role ? fixture : disputed, &fixture);
      };
      disputed.erase("screen_source");
      rejected(2, admit);
      disputed = fixture;
      disputed.at("screen_source").erase("planes");
      rejected(2, admit);
      disputed["screen_source"]["planes"] = 0;
      rejected(2, admit);
      disputed["screen_source"]["planes"] = 2;
      rejected(3, admit);
      rt::compare_screen_admission(disputed, disputed, nullptr);
      rejected(3, [&] { rt::compare_screen_admission(disputed, disputed, &fixture); });
      auto incomplete_reference = fixture;
      incomplete_reference.at("screen_source").erase("modifier");
      rejected(2, [&] { rt::compare_screen_admission(fixture, disputed, &incomplete_reference); });
      disputed["screen_source"]["transport"] = "unknown";
      rejected(2, admit);
    }
    const auto used = dma ? "screen_dma_d2d" : "screen_shm_h2d",
               other = dma ? "screen_shm_h2d" : "screen_dma_d2d";
    const json copies = {
      {used, {{"bytes", 5400}, {"rectangles", 3}, {"mean_active_bytes_per_copy", 1800}}},
      {other, {{"bytes", 0}, {"rectangles", 0}, {"mean_active_bytes_per_copy", nullptr}}}};
    const json layout = {{"dma", dma},
                         {"spa_video_format", 8},
                         {"modifier", mode.at("modifier")},
                         {"planes", 1},
                         {"offsets", {0, 0, 0, 0}},
                         {"strides", {5120, 0, 0, 0}},
                         {"visible", {0, 0, 1280, 720}},
                         {"buffer_extent", {1280, 720}},
                         {"color", {0, 0, 0, 0}},
                         {"transform", 0},
                         {"bytes_per_pixel", 4},
                         {"bgr", true}};
    const json window = {
      {"screen_source", {{"begin", mode}, {"end", mode}}},
      {"native", {{"copies", copies}}},
      {"capture_route",
       {{"known", true}, {"changed", false}, {"rate", mode.at("rate")}, {"layout", layout}}}};
    json historical = window;
    historical["native"] = nullptr;
    for (const auto stage : {Stage::Preview, Stage::Analysis, Stage::Held}) {
      const auto family = rt::compare_screen_window(stage, fixture, historical, window);
      require(family && *family == used && historical.at("native").is_null(),
              "selected physical family and unavailable historical metrics");
    }
    if (dma) {
      auto direct = window;
      direct["capture_route"].update(
          {{"desktop", "DesktopVramDma"}, {"verified", true}, {"qualification_run", false}});
      auto& operations = direct["native"]["copies"];
      operations["desktop_conversion"] = copies.at(used);
      operations[used] = copies.at(other);
      const auto selected = rt::compare_screen_window(Stage::Analysis, fixture, window, direct);
      require(selected && *selected == "desktop_conversion",
              "direct conversion does not imply a screen copy");
      direct["capture_route"]["layout"]["strides"][0] = 5152;
      rejected(3, [&] { rt::compare_screen_window(Stage::Analysis, fixture, window, direct); });
      direct["capture_route"]["layout"]["strides"][0] = 0;
      rejected(2, [&] { rt::compare_screen_window(Stage::Analysis, fixture, window, direct); });
      direct["capture_route"]["layout"] = layout;
      operations[used] = copies.at(used);
      rejected(3, [&] { rt::compare_screen_window(Stage::Analysis, fixture, window, direct); });
      operations[used] = copies.at(other);
      direct["capture_route"]["changed"] = true;
      rejected(2, [&] { rt::compare_screen_window(Stage::Analysis, fixture, window, direct); });
      direct["capture_route"]["changed"] = false;
      direct["capture_route"]["desktop"] = "PipeWire";
      rejected(2, [&] { rt::compare_screen_window(Stage::Analysis, fixture, window, direct); });
    }
    rejected(1,
             [&] { rt::compare_screen_window(Stage::Analysis, fixture, historical, historical); });
    rejected(2,
             [&] { rt::compare_screen_window(Stage::Preview, fixture, historical, historical); });
    require(!rt::compare_screen_window(Stage::AnalysisControl, fixture, historical, historical),
            "active control requires mode without native copies");
    auto idle = historical;
    idle["screen_source"] = {{"begin", nullptr}, {"end", nullptr}};
    require(!rt::compare_screen_window(Stage::Static, fixture, idle, idle),
            "idle permits two absent modes");
    for (const auto boundary : {"begin", "end"}) {
      for (const bool first_role : {false, true}) {
        auto changed = window;
        const auto compare = [&] {
          rt::compare_screen_window(Stage::Analysis, fixture, first_role ? changed : window,
                                    first_role ? window : changed);
        };
        changed.at("screen_source")[boundary] = nullptr;
        rejected(2, compare);
        changed.at("screen_source")[boundary] = mode;
        changed.at("screen_source").at(boundary).erase("modifier");
        rejected(2, compare);
        changed.at("screen_source")[boundary] = mode;
        changed.at("screen_source").at(boundary)["planes"] = 2;
        rejected(3, compare);
      }
    }
    auto changed = window;
    const auto compare_analysis = [&] {
      rt::compare_screen_window(Stage::Analysis, fixture, historical, changed);
    };
    changed.at("native").at("copies").at(other)["rectangles"] = 1;
    rejected(3, compare_analysis);
    changed = window;
    changed.at("native").at("copies").at(used)["bytes"] = 0;
    rejected(2, compare_analysis);
    changed = window;
    changed.at("native").at("copies").at(used)["rectangles"] = 0;
    rejected(2, compare_analysis);
    changed = window;
    changed.at("native").at("copies").at(used)["bytes"] = 5401;
    rejected(3, compare_analysis);
    changed = window;
    changed.at("native").at("copies").at(used)["mean_active_bytes_per_copy"] = 1801;
    rejected(3, compare_analysis);
    require(rt::compare_screen_window(Stage::Preview, fixture, historical, changed).has_value(),
            "preview checks the transfer without applying the analysis crop");
  }
  const auto reject_live_policy = [&](int status, const auto& edit) {
    auto pair = runs(1);
    for (auto& run : pair)
      for (auto section : {"fixture", "platform", "after_analysis"})
        edit(run.at(section).at("clock_policy"));
    json first;
    rejected(status,
             [&] { rt::compare_usb_treatment(pair, usb_route, images, validations, first); });
    require(first.is_null(), "unverified applied policy cannot establish either role's reference");
  };
  for (auto key : {"rt_runtime_us", "rt_period_us"}) {
    reject_live_policy(2, [&](json& policy) { policy.erase(key); });
    reject_live_policy(2, [&](json& policy) { policy[key] = nullptr; });
    reject_live_policy(3, [&](json& policy) { policy[key] = "900000"; });
  }
  reject_live_policy(2, [](json& policy) { policy.erase("usb_power_control"); });
  reject_live_policy(2, [&](json& policy) { policy.at("capture_controls").erase(power_control); });
  reject_live_policy(2,
                     [&](json& policy) { policy.at("capture_controls")[power_control] = nullptr; });
  reject_live_policy(3,
                     [&](json& policy) { policy.at("capture_controls")[power_control] = "auto"; });
  reject_live_policy(3, [](json& policy) {
    const auto other = "/sys/devices/pci0000:00/0000:00:14.0/usb2/2-5/power/control";
    policy["usb_power_control"] = other;
    policy.at("capture_controls")[other] = "on";
  });
  for (auto boundary : {"platform", "after_analysis"}) {
    for (auto role : {0U, 1U}) {
      auto pair = runs(2);
      auto& policy = pair[role].at(boundary).at("clock_policy");
      const auto original = policy;
      policy["gpu"] = {{"unavailable", "query failed"}, {"exit", 1}};
      reject_pair(2, pair);
      policy = original;
      policy["wayland_current_outputs"] = json::array();
      reject_pair(2, pair);
      policy = original;
      policy["gpu"]["rows"] = "GPU-card, 555.0, 250.0, 2000, 10000\n";
      reject_pair(3, pair);
      policy = original;
      policy.at("wayland_current_outputs").at(0)["current_mode"] =
          "width: 1280 px, height: 720 px, refresh: 60.000 Hz";
      reject_pair(3, pair);
    }
  }
  const auto edit_camera = [](json& run, const auto& edit) {
    for (auto section : {"fixture", "platform", "after_analysis"})
      edit(run.at(section).at("clock_policy").at("camera"));
  };
  for (const auto index : {0U, 1U}) {
    auto pair = runs(1);
    edit_camera(pair[index], [](json& camera) {
      camera["format"] = V4L2_PIX_FMT_MJPEG;
      camera["stride"] = 0;
    });
    json unmatched;
    rejected(3,
             [&] { rt::compare_usb_treatment(pair, usb_route, images, validations, unmatched); });
    require(unmatched.is_null(),
            "V4L2 JPEG and direct uncompressed acquisition cannot establish the same workload");
  }
  auto first_pair = runs(1);
  json staged;
  edit_camera(first_pair[1], [](json& camera) { camera["persistent_dma"] = false; });
  require(rt::compare_usb_treatment(first_pair, usb_route, images, validations, staged) &&
              staged.at("candidate")
                      .at("fixture")
                      .at("clock_policy")
                      .at("camera")
                      .at("persistent_dma") == false,
          "false persistent mapping is an observed treatment");
  for (const auto& [key, replacement] :
       {std::pair{"devnum", "9"}, std::pair{"idProduct", "009c"}, std::pair{"idProduct", "009d"}}) {
    first_pair = runs(1);
    edit_camera(first_pair[1], [&](json& camera) { camera["identity"][key] = replacement; });
    json unmatched;
    rejected(3, [&] {
      rt::compare_usb_treatment(first_pair, usb_route, images, validations, unmatched);
    });
    require(unmatched.is_null(), "unmatched camera cannot become the first accepted configuration");
  }
  for (auto field : {"cuda_registered", "persistent_dma", "request_bytes", "request_depth",
                     "usb_mbps", "quantization", "rate"}) {
    auto pair = runs(5);
    edit_camera(pair[1], [&](json& camera) {
      auto& value = camera.at(field);
      if (value.is_boolean())
        value = !value.get<bool>();
      else if (value.is_array())
        value = {120, 1};
      else if (value.is_number_integer())
        value = value.get<unsigned>() + 1;
      else
        value = value.get<double>() + 1;
    });
    reject_pair(3, pair);
  }
  for (auto field :
       {"persistent_dma", "cuda_registered", "request_depth", "usb_mbps", "identity"}) {
    auto pair = runs(2);
    edit_camera(pair[1], [&](json& camera) { camera.erase(field); });
    reject_pair(2, pair);
  }
  auto verification = runs(3);
  verification[1]["after_analysis"]["clock_policy"]["camera"]["cuda_registered"] = true;
  reject_pair(3, verification);
  verification = runs(4);
  verification[0]["after_analysis"]["capture_scheduling"]["active_workers"][0]["tid"] = 7;
  reject_pair(3, verification);
  verification = runs(5);
  for (auto& run : verification) {
    for (auto section : {"platform", "after_analysis"}) {
      auto& schedule = run.at(section).at("capture_scheduling");
      schedule["host"]["xhci_irqs"]["31"] = "1-3";
      schedule["xhci_interrupts"]["31"]["effective_cpus"] = "1-3";
    }
    run["capture_scheduling"] = run.at("platform").at("capture_scheduling");
  }
  reject_pair(3, verification);
  verification = runs(2);
  verification[1]["after_analysis"]["capture_scheduling"]["xhci_interrupts"]["31"]
              ["effective_cpus"] = nullptr;
  reject_pair(2, verification);
  verification = runs(2);
  verification[1]["after_analysis"]["gpu_configured_clocks"]["rows"] =
      "00000000:01:00.0, Enabled, 100, 300";
  reject_pair(3, verification);
  verification = runs(2);
  edit_camera(verification[1], [](json& camera) { camera["usb_mbps"] = nullptr; });
  reject_pair(2, verification);
  verification = runs(3);
  verification[1]["transport_observability"]["restoration_verified"] = nullptr;
  reject_pair(2, verification);
  verification[1]["transport_observability"]["restoration_verified"] = false;
  reject_pair(1, verification);
  auto different = images;
  different[1] = "image B";
  rejected(
      3, [&] { rt::compare_usb_treatment(runs(3), usb_route, different, validations, reference); });
  json packages;
  require(
      !rt::compare_usb_treatment(runs(1), usb_route, different, validations, packages) &&
          !rt::compare_usb_treatment(runs(2), usb_route, different, validations, packages),
      "stable distinct packages retain comparison evidence separately from route qualification");
  json population{{"unique_sources", 3U}, {"unique_origin_stamps", 0U}, {"overflow", false}};
  json completed{
    {"frames", 3U},
    {"request_timing_complete", true},
    {"drops", 0U},
    {"corrupt", 0U},
    {"overflow", false},
    {"matched_sources", 3U},
    {"arrival_sources", 3U},
    {"invalid_request_boundaries", 0U},
    {"duplicate_requests", 0U},
    {"foreign_requests", 0U},
    {"writer_bytes", 18662400U},
    {"negotiated_frame_bytes", 6220800U},
    {"first_wire_byte_ns", nullptr},
    {"wire_to_first_request_completion_ns", nullptr},
    {"card_buffering_ns", nullptr},
    {"missing_request_boundaries", 0U},
    {"uvc_device_clock", {{"overflow", false}}},
    {"frame_payload_bytes", 6220800U},
    {"throughput_reference_ns", 5529600U},
    {"first_participating_request_to_gpu_visible",
     {{"count", 3U}, {"p50_ns", 5U}, {"p95_ns", 7U}, {"p99_ns", 7U}, {"maximum_observed_ns", 8U}}}};
  require(rt::complete_usb_transfer(completed, population),
          "complete USB request and GPU visibility clocks");
  for (auto key : {"duplicate_requests", "foreign_requests", "invalid_request_boundaries",
                   "missing_request_boundaries", "arrival_sources", "matched_sources",
                   "writer_bytes", "negotiated_frame_bytes"}) {
    auto changed = completed;
    changed[key] = 1U;
    require(!rt::complete_usb_transfer(changed, population),
            "unmatched request evidence cannot prove transfer");
  }
  population["unique_sources"] = 4U;
  require(!rt::complete_usb_transfer(completed, population),
          "independent source population is authoritative");
  json overlap;
  require(rt::usb_overlap(overlap).is_null(), "absent USB timing is unavailable");
  for (const auto metric :
       {"write_before_final_request", "physical_completion_before_final_request"})
    overlap[metric] = {{"count", 5u}, {"positive", 0u}, {"overflow", false}};
  const auto zero = rt::usb_overlap(overlap);
  require(zero.at("physical").at("outcome") == "measured_no_overlap" &&
              zero.at("physical").at("matched") == 5u,
          "observed zero overlap remains a measured result");
  overlap["write_before_final_request"]["positive"] = 2u;
  auto early = rt::usb_overlap(overlap);
  require(early.at("submission").at("outcome") == "observed_overlap" &&
              early.at("physical") == zero.at("physical"),
          "submission and physical completion have independent denominators");
  overlap["physical_completion_before_final_request"]["count"] = 0u;
  require(rt::usb_overlap(overlap).is_null(), "zero matched frames is missing evidence");
  require(rt::capture_notification_distribution(json::object(), 10).is_null(),
          "missing distribution unavailable");
  const auto sample = json{{"count", 101U},       {"p95_ns", 5U},
                           {"p99_ns", 10U},       {"maximum_observed_ns", 12U},
                           {"threshold_ns", 10U}, {"deadline_misses", 1U}};
  json measurements = {{"v4l2_dequeue_to_exact_ingress_acquisition", sample}};
  require(rt::capture_notification_distribution(measurements, 10) == sample,
          "matched exact-acquisition distribution");
  measurements.begin().value().erase("p99_ns");
  require(rt::capture_notification_distribution(measurements, 10).is_null(),
          "insufficient quantile coverage unavailable");
}

void limited_observation(const fs::path& dir, std::string_view scenario, auto supervise) {
  const auto child = ::fork();
  require(child >= 0, "fork supervisor with limited optional output");
  if (child == 0) {
    const ScopedFd diagnostics(::fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3));
    try {
      const bool pending = scenario == "limit-pending";
      sigset_t signals{};
      ::sigemptyset(&signals);
      for (const int signal : {SIGXFSZ, SIGPIPE}) {
        struct sigaction action{};
        action.sa_handler = SIG_DFL;
        ::sigemptyset(&action.sa_mask);
        require(::sigaction(signal, &action, nullptr) == 0,
                "install default fixture signal disposition");
        ::sigaddset(&signals, signal);
      }
      require(::pthread_sigmask(pending ? SIG_BLOCK : SIG_UNBLOCK, &signals, nullptr) == 0,
              "install original supervisor signal mask");
      if (pending)
        require(::raise(SIGXFSZ) == 0 && ::raise(SIGPIPE) == 0,
                "retain caller-owned pending signals");
      constexpr rlim_t limit = 128;
      rlimit bounds{};
      require(::getrlimit(RLIMIT_FSIZE, &bounds) == 0, "read fixture file-size limit");
      bounds.rlim_cur = limit;
      require(::setrlimit(RLIMIT_FSIZE, &bounds) == 0,
              "limit report size above control and custody writes");
      ScopedFd sink;
      if (scenario == "limit-pipe" || pending) {
        int pipe[2];
        require(::pipe2(pipe, O_CLOEXEC) == 0, "create withdrawal notice pipe");
        ::close(pipe[0]);
        sink.reset(pipe[1]);
      } else {
        sink.reset(
            ::open((dir / "notice").c_str(), O_CREAT | O_WRONLY | O_APPEND | O_CLOEXEC, 0600));
        require(sink.get() >= 0, "open fixture notice file");
        if (scenario == "limit-full-file")
          require(::ftruncate(sink.get(), limit) == 0, "fill withdrawal notice file to its limit");
      }
      require(::dup2(sink.get(), STDERR_FILENO) == STDERR_FILENO,
              "redirect optional withdrawal notice");
      supervise();
      verify_observation_signals(pending, pending);
      ::_exit(0);
    } catch (const std::exception& error) {
      tools::try_write_all(diagnostics.get(), error.what());
      ::_exit(1);
    }
  }
  const int status = wait_for_fixture_child(child);
  require(WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "supervisor survived failed optional output and restored host policy");
  require(sys::read_kernel_value(dir / "workload-started") == "yes",
          "supervisor launched the workload after withdrawal");
  if (scenario == "limit-notice") {
    const auto notice = tools::read_text(dir / "notice");
    require(
        notice.starts_with("capture observation unavailable: write verified capture placement") &&
            notice.ends_with('\n') && std::ranges::count(notice, '\n') == 1,
        "writable stderr received one notice for the failed staged write");
  }
}

void admission_lifecycle() {
  const tools::ProcessIdentity owner{73, "1900"};
  constexpr std::string_view lease_name = "capture-73-1900-2.lease";
  require(owner.registration() == "73 1900\n" &&
              owner.registration(lease_name) == "73 1900 capture-73-1900-2.lease\n",
          "wrapper owner wire format");
  const auto record = tools::OwnerRecord::parse("73 1900 capture-73-1900-2.lease\n");
  require(record && record->owner.pid == 73 && record->owner.start == "1900" &&
              record->lease == lease_name,
          "capture owner registration did not round-trip");
  for (const auto text :
       {"73 1900\n", "73 1900 capture-73-19001-2.lease", "73 1900 capture-731-1900-2.lease",
        "73 1900 capture-73-1900-2.lease extra"}) {
    const auto parsed = tools::OwnerRecord::parse(text);
    require(parsed && parsed->lease.empty(), "unexpected custody from a missing or foreign lease");
  }
  for (const auto text : {"", "0 1900", "073 1900", "73 -1", "73", "73 19x"})
    require(!tools::OwnerRecord::parse(text), "invalid owner identity accepted");
  auto fields = tools::ProcStat::parse("73 (worker ) second (name)) S 12 73 73 0 -1 4\n");
  require(fields && fields->state == "S" && tools::take_word(fields->fields) == "12",
          "task name confused the parent or state");
  require(!tools::ProcStat::parse("") && !tools::ProcStat::parse("73 (unfinished") &&
              tools::ProcStat::parse("73 (missing) ")->state.empty(),
          "missing task state invented");
  bool supported = true;
  try {
    rt::require_capture_thread_events();
  } catch (const tools::ToolError& error) {
    require(error.status == sys::capture_admission_unavailable_exit,
            "unsupported thread observation is explicit");
    std::cerr << "capture task lifetime fixtures unavailable: " << error.what() << '\n';
    supported = false;
  }
  for (const auto scenario : {"normal",
                              "old-placement",
                              "failed-direct-live",
                              "failed-direct-death",
                              "partial",
                              "replace",
                              "lost-release",
                              "queued-release",
                              "observe",
                              "observe-enabled",
                              "observe-disabled",
                              "observe-read-failure",
                              "limit-pipe",
                              "limit-full-file",
                              "limit-notice",
                              "limit-pending",
                              "preflight",
                              "conflict",
                              "death",
                              "ready-process-death",
                              "group-entered",
                              "group-ready",
                              "group-retired",
                              "group-exit-stop",
                              "group-last-leader",
                              "group-last-worker",
                              "group-responder-epilogue",
                              "watch-only",
                              "pending-only",
                              "pending-writer",
                              "pending-owner-death",
                              "retire-pending",
                              "close-pending",
                              "worker-exit",
                              "ready-leave",
                              "invalidation",
                              "disconnect"}) {
    const std::string_view test = scenario;
    const bool limited = test.starts_with("limit-");
    if (!supported && test != "preflight" && test != "conflict" && !limited)
      continue;
    tools::TemporaryDirectory directory("mmltk-worker-lifecycle-");
    const auto dir = directory.path();
    FixturePartition partition{dir / "workers"};
    fs::create_directory(partition.leaf);
    for (const auto name :
         {"cpuset.cpus.partition", "cpuset.cpus.effective", "cpuset.cpus.exclusive.effective",
          "cpuset.mems.effective", "cgroup.threads"})
      tools::write_text(partition.leaf / name,
                        std::string_view(name) == "cpuset.cpus.partition" ? "isolated" : "");
    FixturePolicy policy{dir};
    tools::write_text(dir / "camera", "opened");
    tools::write_text(dir / "governor", "ordinary");
    tools::write_text(dir / "power", "auto");
    tools::write_text(dir / "usb-device", "first");
    tools::write_text(dir / "clock", "default");
    const auto lease = dir / "custody";
    rt::CaptureRun::create(lease);
    const bool conflict = test == "conflict";
    auto supervise = [&] {
      rt::CaptureRun custody(lease);
      tools::ScopedEnvironment observation("MMLTK_CAPTURE_RT_OBSERVE", "1");
      if (test == "observe-disabled")
        ::unsetenv("MMLTK_CAPTURE_RT_OBSERVE");
      tools::ScopedEnvironment inherited(sys::capture_evidence_variable,
                                         (dir / "previous-run").string());
      const int cpu = ::sched_getcpu();
      require(cpu >= 0 && cpu < CPU_SETSIZE, "fixture eligible CPU");
      const sys::CaptureCorePlacement placement{
        .node = 0, .workers = {cpu, cpu, cpu, cpu}, .reserved = {cpu}};
      const auto count = ::getgroups(0, nullptr);
      require(count >= 0, "fixture supplementary group count");
      std::vector<gid_t> groups(count);
      require(::getgroups(count, groups.data()) == count, "fixture supplementary group identity");
      rt::Supervisor<FixturePartition, FixturePolicy, FixturePolicy::scheduling> server(
          placement, ::getuid(), ::getgid(), groups, partition, policy);
      auto args = tools::command::self_invocation(tools::command::Command::test_capture_isolation,
                                                  {"--admission-client", dir.string(), scenario});
      auto argv = tools::detail::argument_pointers(args);
      sigset_t signals, prior;
      ::sigemptyset(&signals);
      ::sigprocmask(SIG_BLOCK, nullptr, &prior);
      auto run = [&] {
        return rt::settle_capture_reservation(
            custody,
            [&] {
              if (test == "preflight" || conflict) {
                partition.controls.set(dir / "governor", "reserved");
                if (conflict)
                  tools::write_text(dir / "governor", "external");
                throw std::runtime_error("final preflight rejected");
              }
              return server.run(argv.data(), signals, prior, custody);
            },
            [&] { server.restore(); });
      };
      if (test == "preflight" || conflict)
        tools::testing::throws(run, conflict ? "ownership conflict" : "final preflight rejected");
      else if (test == "old-placement") {
        try {
          run();
          throw std::runtime_error("obsolete capture protocol was accepted");
        } catch (const tools::ToolError& e) {
          require(e.status == sys::capture_admission_unavailable_exit &&
                      std::string_view(e.what()).contains("incompatible"),
                  "obsolete immutable supervisor admission retains its capability reason");
        }
      } else if (test == "worker-exit") {
        tools::testing::throws(run, "ready worker lost");
        const auto evidence = tools::read_json(sys::read_kernel_value(dir / "observation"));
        require(
            evidence.at("active_workers").empty() && !evidence.at("all_four_active").get<bool>(),
            "withdraw lost role and settle survivors");
      } else if (test == "invalidation")
        tools::testing::throws(run, "invalidated");
      else if (std::string_view(scenario) == "disconnect")
        tools::testing::throws(run, "disconnected");
      else if (test == "death" || test == "ready-process-death" || test == "failed-direct-death") {
        require(run() == 128 + SIGKILL, "preserved actual workload death");
      } else
        require(run() == 0, "supervised workload exit");
      if (test.starts_with("failed-direct-"))
        require(sys::read_kernel_value(dir / "video-binding") == "restored",
                "recovered after live or dead client admission refusal");
      if (test.starts_with("observe")) {
        const auto expected = test == "observe-enabled" ? 3U : test == "observe-disabled" ? 0U : 1U;
        require(policy.diagnostic_reads == expected,
                "deferred device read evaluated only while an observation was available");
      }
      require(partition.restored != conflict, "supervisor settled the fixture partition");
    };
    if (limited)
      limited_observation(dir, test, supervise);
    else
      supervise();
    if (conflict)
      tools::testing::throws([&] { rt::CaptureRun::settle(lease); },
                             "without successful host restoration");
    else
      require(rt::CaptureRun::settle(lease), "wrapper received actual restoration acknowledgement");
    if (test == "preflight" || conflict)
      require(!fs::exists(dir / "workload-started"),
              "failed final preflight prevented workload launch");
    require(sys::read_kernel_value(dir / "governor") == (conflict ? "external" : "ordinary") &&
                sys::read_kernel_value(dir / "power") == "auto",
            "supervisor retired workload before restoring owned controls");
  }
}
}  // namespace

export int mmltk_tool_test_capture_isolation(int argc, char** argv) {
  if (argc == 4 && std::string_view(argv[1]) == "--admission-client")
    return admission_client(argv[2], argv[3]);
  constexpr std::array cases{
    tools::testing::Case{"capture controls, IRQ route and acquisition distribution",
                         &comparison_evidence},
    tools::testing::Case{"definite control refusal and applied change with failed readback",
                         &refused_and_applied_writes},
    tools::testing::Case{"threaded isolation loss and partial effective sibling sets",
                         &partition_observations},
    tools::testing::Case{"disconnected camera and replacement ownership", &disconnected_device},
    tools::testing::Case{"capture admission rollback and ownership conflict",
                         &partial_and_conflict},
    tools::testing::Case{
      "capture admission, rollback, disconnection, invalidation and abnormal workload exit",
      &admission_lifecycle}};
  return tools::testing::run_cases(cases, argc, argv);
}
