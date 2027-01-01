module;
#include "usb/usb_vram_uapi.h"
#include "backend/media/capture/detail/usb_video.h"
#include "common/system/capture_placement_protocol.h"
#include "common/system/cpu_partition.h"
#include "common/system/cpu_affinity.h"
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <linux/videodev2.h>
#include <linux/usbdevice_fs.h>
#include <linux/kcmp.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <cstring>
#include <cerrno>
#include <unistd.h>
/// Manage reversible host and device policy for supervised camera capture.
export module mmltk.tools.capture_host_policy;
import std;
import mmltk.tools.cpp_support;
import mmltk.tools.capture_run;

namespace mmltk::tools::capture_rt {
/// Locate kernel controls and physical USB device identities.
namespace fs = std::filesystem;
/// Use shared CPU placement and capture device contracts.
namespace sys = common::system;
/// Read kernel attributes through the common system utility.
using sys::read_kernel_value;

namespace {
/// Visit process directories while examining host ownership constraints.
template <class Visit>
void for_each_process(const fs::path& proc, Visit visit) {
  for (const auto& process : fs::directory_iterator(proc)) {
    const auto pid = process.path().filename().string();
    if (!pid.empty() && pid.find_first_not_of("0123456789") == std::string::npos)
      visit(process, pid);
  }
}

/// Validate USB vendor and product identifiers before checking camera support.
bool supported_card(const fs::path& usb) {
  const auto id = [&](const char* name) {
    const auto text = read_kernel_value(usb / name);
    unsigned number{};
    const auto result = std::from_chars(text.data(), text.data() + text.size(), number, 16);
    if (text.size() != 4 || result.ec != std::errc{} || result.ptr != text.data() + text.size())
      throw ToolError("invalid USB identity at " + usb.string());
    return number;
  };
  return usb_vram_camera(id("idVendor"), id("idProduct"));
}

/// Decode the kernel CPU list associated with a policy control.
std::vector<int> policy_cpus(const fs::path& control) {
  auto text = read_kernel_value(control);
  std::ranges::replace(text, ' ', ',');
  return sys::parse_cpu_list(text);
}

/// Normalize a positive memory and graphics clock pair or return empty.
std::string number_pair(const std::string& text) {
  std::istringstream fields(text);
  unsigned memory{}, graphics{};
  char comma{};
  if (!(fields >> memory >> comma >> graphics) || comma != ',' || !memory || !graphics ||
      !(fields >> std::ws).eof())
    return {};
  return std::to_string(memory) + "," + std::to_string(graphics);
}
}  // namespace

/// Write optional evidence with scoped signal handling and return the first error.
export int write_capture_observation(int fd,
                                     std::initializer_list<std::string_view> parts) noexcept {
  return capture_output_write([&] {
    for (const auto part : parts)
      if (int error = try_write_all(fd, part))
        return error;
    return 0;
  });
}

/// Journal reversible capture settings independently of optional observation data.
export class CaptureHostControls final {
public:
  /// Choose the lifetime that owns a host control change.
  enum class Scope {
    /// Retain host-wide settings until the capture invocation ends.
    Run,
    /// Restore camera-specific changes when releasing the selected device.
    Device
  };

  /// Reset collected observations and enable or disable future collection.
  void observe(bool available) noexcept {
    observing_ = available;
    run_.facts = nullptr;
    device_.facts = nullptr;
  }

  /// Collect optional facts and withdraw reporting if the collector fails.
  template <class Collect>
  void collect(Scope scope, Collect collect_facts) noexcept {
    if (!observing_)
      return;
    try {
      collect_facts(group(scope).facts);
    } catch (const std::exception& error) {
      withdraw(error);
    }
  }

  /// Apply a setting under the selected lifetime and optionally record its transition.
  void set(Scope scope, const fs::path& control, const std::string& desired,
           const std::function<void()>& identity = {}) {
    const char* key = scope == Scope::Run ? "host_controls" : "device_controls";
    fs::path path;
    collect(scope, [&](json& facts) {
      path = fs::canonical(control);
      static_cast<void>(facts[key]);
    });
    if (auto previous = group(scope).settings.set(control, desired, identity))
      collect(scope, [&](json& facts) {
        facts[key][path.string()] = {{"before", *previous}, {"applied", desired}};
      });
  }

  /// Restore owned settings and discard retired device observations.
  void restore(Scope scope) {
    auto& controls = group(scope);
    if (scope == Scope::Device)
      controls.facts = nullptr;
    controls.settings.restore();
  }

  /// Merge available facts and return whether reporting remains usable after writing.
  template <class Write>
  bool publish(Write write) noexcept {
    if (!observing_)
      return false;
    try {
      json host = run_.facts.is_null() ? json::object() : run_.facts;
      if (!device_.facts.is_null())
        host.update(device_.facts);
      write(std::move(host));
    } catch (const std::exception& error) {
      withdraw(error);
    }
    return observing_;
  }

private:
  /// Disable further observations and emit a best-effort diagnostic.
  void withdraw(const std::exception& error) noexcept {
    observe(false);
    write_capture_observation(STDERR_FILENO,
                              {"capture observation unavailable: ", error.what(), "\n"});
  }

  /// Pair one lifetime’s mandatory restoration journal with optional evidence.
  struct Group {
    /// Keep pinned controls and original values for restoration.
    sys::CaptureHostSettings settings;
    /// Retain descriptive measurements independently of active control ownership.
    json facts;
  };

  /// Select the control journal associated with a restoration scope.
  Group& group(Scope scope) noexcept { return scope == Scope::Run ? run_ : device_; }

  /// Own changes spanning the full capture invocation.
  Group run_;
  /// Own changes limited to one device admission.
  Group device_;
  /// Gate evidence collection without affecting actual control restoration.
  bool observing_ = false;
};

// The surviving supervisor owns the binding snapshot before the first
// disconnect. VC detach can unbind VS as a side effect of driver teardown.
/// Track UVC driver bindings and user claims through partial detachment and recovery.
export class CaptureVideoDriverCustody final {
public:
  /// Require both control and streaming interfaces to retain their UVC driver.
  void prepare(const std::array<fs::path, 2>& interfaces) {
    for (const auto& intf : interfaces) {
      if (!fs::exists(intf / "driver") || fs::canonical(intf / "driver").filename() != "uvcvideo")
        throw ToolError("direct admission requires the old UVC control and streaming bindings");
    }
    interfaces_ = interfaces;
  }

  /// Check for open video nodes before attempting authoritative kernel claims.
  static void check_open_nodes(const fs::path& proc, std::span<const dev_t> nodes) {
    // Admission preflight after both owners dropped their selection/queue
    // files. The kernel claim remains authoritative for raced or hidden fds.
    for_each_process(proc, [&](const fs::directory_entry& process, const std::string& pid) {
      std::error_code error;
      fs::directory_iterator fd(process.path() / "fd", error), end;
      while (!error && fd != end) {
        struct stat node{};
        if (::stat(fd->path().c_str(), &node) == 0 && S_ISCHR(node.st_mode) &&
            std::ranges::contains(nodes, node.st_rdev))
          throw std::system_error(
              EBUSY, std::generic_category(),
              "selected UVC video or metadata node still open by process " + pid);
        fd.increment(error);
      }
    });
  }

  /// Claim control and streaming interfaces while retaining partial rollback state.
  template <class Control, class Stream, class StillRegistered>
  void detach(Control control, Stream stream, StillRegistered old_video_still_registered) {
    if (interfaces_[0].empty() || pending())
      throw ToolError("video driver custody unavailable");
    original_ = interfaces_;
    await_old_stream_ = true;
    try {
      control();
    } catch (...) {
      // DISCONNECT_CLAIM can fail after disconnecting the original driver.
      if (old_video_still_registered()) {
        original_ = {};
        await_old_stream_ = false;
      }
      throw;
    }
    claimed_[0] = true;
    stream();
    claimed_[1] = true;
    await_old_stream_ = false;
  }

  /// Finish acquiring a released stream left pending after detachment.
  template <class Claim>
  void settle_old(Claim acquire_released_stream) {
    if (!await_old_stream_)
      return;
    acquire_released_stream();
    await_old_stream_ = false;
  }

  /// Release owned interface claims in reverse order.
  template <class Release>
  void release(Release release_one) {
    for (const auto i : {1u, 0u}) {
      if (claimed_[i])
        release_one(i);
      claimed_[i] = false;
    }
  }

  /// Restore original bindings against the expected physical USB device.
  template <class Bind>
  void restore(const fs::path& physical, Bind bind) {
    std::string errors;
    for (unsigned i = 0; i < original_.size(); ++i) {
      auto& intf = original_[i];
      if (intf.empty())
        continue;
      try {
        if (!fs::exists(intf) || !fs::equivalent(intf.parent_path(), physical))
          throw ToolError("capture device disconnected before video driver restoration");
        const auto driver = intf / "driver";
        if (await_old_stream_)
          throw ToolError("old UVC video or metadata instance still owns the streaming interface");
        if (!fs::exists(driver))
          bind(intf);
        if (!fs::exists(driver) || fs::canonical(driver).filename() != "uvcvideo")
          throw ToolError("capture video driver restoration failed for " +
                          intf.filename().string());
        intf.clear();
      } catch (const std::exception& error) {
        errors += std::string(error.what()) + '\n';
      }
    }
    if (!errors.empty())
      throw sys::CaptureRestorationError(errors);
    interfaces_ = {};
  }

  /// Report whether either original driver binding still needs restoration.
  bool pending() const { return !original_[0].empty() || !original_[1].empty(); }

private:
  /// Retain the two verified interface paths for the selected function.
  std::array<fs::path, 2> interfaces_{};
  /// Track original bindings that remain the custodian’s responsibility.
  std::array<fs::path, 2> original_{};
  /// Remember which USB interfaces were successfully claimed.
  std::array<bool, 2> claimed_{};
  /// Indicate an outstanding handoff from the previous UVC stream owner.
  bool await_old_stream_{};
};

// Same physical inventory as the supervised binding. Only complete USB
// enumeration and the selected card's ENOLINK can establish absence.
/// Find the sole supported card or reject incomplete and ambiguous inventories.
export std::optional<fs::path> capture_card(const fs::path& directory = "/sys/bus/usb/devices") {
  std::optional<fs::path> selected;
  bool scanned = false;
  for (const auto& item : fs::directory_iterator(directory)) {
    if (item.path().filename().string().contains(':'))
      continue;
    const auto usb = fs::canonical(item.path());
    if (!fs::is_regular_file(usb / "idVendor") || !fs::is_regular_file(usb / "idProduct"))
      throw ToolError("incomplete USB device inventory");
    scanned = true;
    if (!supported_card(usb))
      continue;
    if (selected)
      throw ToolError("ambiguous physical capture card inventory");
    selected = usb;
  }
  if (!scanned)
    throw ToolError("empty USB device inventory");
  return selected;
}

/// Describe capture prerequisites without claiming physical camera qualification.
export json capture_prerequisite() {
  json evidence{{"physical_usb_measured", false}, {"camera_qualified", false}};
  const auto card = capture_card();
  if (!card) {
    evidence["absence"] = "supported USB device absent from complete USB inventory";
    return evidence;
  }
  evidence["port"] = card->filename().string();
  evidence["product"] = read_kernel_value(*card / "idProduct");
  evidence["speed_mbps"] = read_kernel_value(*card / "speed");
  for (const auto& item : fs::directory_iterator("/sys/class/video4linux")) {
    if (fs::canonical(item.path() / "device").parent_path() != *card)
      continue;
    const auto path = fs::path("/dev") / item.path().filename();
    FileDescriptor file(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    v4l2_capability caps{};
    struct stat info{};
    if (file.get() < 0 || ::fstat(file.get(), &info) || !S_ISCHR(info.st_mode) ||
        fs::canonical(fs::path("/sys/dev/char") /
                      std::format("{}:{}", major(info.st_rdev), minor(info.st_rdev))) !=
            fs::canonical(item.path()) ||
        ::ioctl(file.get(), VIDIOC_QUERYCAP, &caps) < 0)
      throw ToolError("cannot inspect selected camera " + path.string());
    const auto capabilities =
        caps.capabilities & V4L2_CAP_DEVICE_CAPS ? caps.device_caps : caps.capabilities;
    if (!(capabilities & V4L2_CAP_VIDEO_CAPTURE))
      continue;
    v4l2_dv_timings timing{};
    evidence["camera"] = path.string();
    if (::ioctl(file.get(), VIDIOC_QUERY_DV_TIMINGS, &timing) < 0) {
      if (errno == ENOLINK)
        evidence["absence"] = "VIDIOC_QUERY_DV_TIMINGS returned ENOLINK";
      else if (errno == ENOTTY || errno == EINVAL || errno == ENODATA) {
        usb_video_input_timing input{};
        const auto error = backend::media::capture::read_bound_usb_timing(
            *card, {file.get(), nullptr, nullptr}, input);
        if (error == ENOLINK)
          evidence["absence"] = "descriptor-matched HDMI input reports ENOLINK";
        else if (error == ENOBUFS || error == ENOTTY || error == ENOTSUP)
          evidence["signal_query"] = "bound input query unsupported; physical capture required";
        else if (error)
          throw std::system_error(error, std::generic_category(), "query bound USB HDMI timing");
        else
          evidence["hdmi"] = {{"width", input.width},
                              {"height", input.height},
                              {"rate", {input.rate_numerator, input.rate_denominator}}};
      } else
        throw std::system_error(errno, std::generic_category(), "query active HDMI timing");
    } else if (timing.type != V4L2_DV_BT_656_1120 || !timing.bt.width || !timing.bt.height ||
               !timing.bt.pixelclock)
      throw ToolError("invalid active HDMI timing");
    return evidence;
  }
  throw ToolError("supported USB capture card has no video capture interface");
}

/// Apply and unwind scheduling, USB and GPU settings for a supervised run.
export class CaptureHostPolicy final {
  /// Select run-wide or device-specific control ownership.
  using enum CaptureHostControls::Scope;

public:
  /// Copy the placement and borrow the capture run through restoration.
  CaptureHostPolicy(const sys::CaptureCorePlacement& placement, CaptureRun& custody)
      : placement_(placement), custody_(custody) {}

  /// Keep recovery obligations under one policy owner.
  CaptureHostPolicy(const CaptureHostPolicy&) = delete;
  /// Prevent assignment from discarding outstanding host changes.
  CaptureHostPolicy& operator=(const CaptureHostPolicy&) = delete;

  /// Attempt restoration and report failures during destruction.
  ~CaptureHostPolicy() {
    try {
      restore();
    } catch (const std::exception& error) {
      std::cerr << "capture host policy restoration: " << error.what() << '\n';
    }
  }

  /// Inspect running processes for competing interrupt placement management.
  static void check_irq_manager(const fs::path& proc) {
    for_each_process(proc, [&](const fs::directory_entry& process, const std::string& pid) {
      std::string name;
      try {
        name = read_kernel_value(process.path() / "comm");
      } catch (const std::system_error& error) {
        if (error.code().value() == ENOENT || error.code().value() == ESRCH)
          return;
        throw;
      }
      if (name == "irqbalance")
        throw ToolError("host irqbalance process " + pid +
                        " owns IRQ affinity; exclusive capture IRQ policy unavailable");
    });
  }

  /// Publish optional host controls without changing capture admission.
  bool publish(auto write) noexcept { return controls.publish(write); }

  /// Apply run-scoped host placement policy with optional measurements.
  void apply(bool observe) {
    controls.observe(observe);
    if (env("MMLTK_CAPTURE_ORDINARY") == "1")
      return;
    const fs::path cpu_root("/sys/devices/system/cpu");
    std::set<fs::path> domains;
    for (int cpu : placement_.reserved) {
      const auto dir = cpu_root / ("cpu" + std::to_string(cpu));
      if (fs::exists(dir / "cpufreq"))
        domains.insert(fs::canonical(dir / "cpufreq"));
      else
        controls.collect(Run, [&](json& facts) { facts["frequency_unavailable"].push_back(cpu); });
      const auto idle = dir / "cpuidle";
      if (!fs::exists(idle)) {
        controls.collect(Run, [&](json& facts) { facts["idle_unavailable"].push_back(cpu); });
        continue;
      }
      for (const auto& state : fs::directory_iterator(idle)) {
        if (state.path().filename() == "state0" || !fs::exists(state.path() / "disable"))
          continue;
        controls.set(Run, state.path() / "disable", "1");
      }
    }
    for (const auto& dir : domains) {
      const auto cpus = policy_cpus(dir / "related_cpus");
      if (!std::ranges::all_of(
              cpus, [&](int cpu) { return std::ranges::contains(placement_.reserved, cpu); })) {
        controls.collect(
            Run, [&](json& facts) { facts["shared_frequency_domains"].push_back(dir.string()); });
        continue;
      }
      auto available = read_kernel_value(dir / "scaling_available_governors");
      std::istringstream values(available);
      std::string value;
      bool supported = false;
      while (values >> value)
        supported |= value == "performance";
      const auto preference = dir / "energy_performance_preference";
      const auto choices = dir / "energy_performance_available_preferences";
      if (fs::exists(preference) && fs::exists(choices)) {
        std::istringstream values(read_kernel_value(choices));
        std::string option;
        while (values >> option)
          if (option == "performance") {
            controls.set(Run, preference, option);
            break;
          }
      }
      controls.collect(Run, [&](json& facts) {
        if (!fs::exists(preference) || !fs::exists(choices))
          facts["epp_unavailable"].push_back(dir.string());
        if (!supported)
          facts["performance_governor_unavailable"].push_back(dir.string());
      });
      if (supported && read_kernel_value(dir / "scaling_governor") != "performance") {
        controls.set(Run, dir / "scaling_governor", "performance");
      }
      controls.collect(Run, [&](json& facts) {
        facts["frequency_domains"][dir.filename().string()] =
            read_kernel_value(dir / "scaling_governor");
      });
    }
    const auto interrupts = sys::capture_irq_directory();
    const auto housekeeping = sys::allowed_cpu_set();
    for (const auto& item : fs::directory_iterator(interrupts)) {
      const auto control = item.path() / "smp_affinity_list";
      if (!fs::exists(control))
        continue;
      const auto previous = sys::parse_cpu_list(read_kernel_value(control));
      auto cpus = previous;
      std::erase_if(cpus, [&](int cpu) { return std::ranges::contains(placement_.reserved, cpu); });
      if (cpus == previous)
        continue;
      if (cpus.empty())
        cpus = housekeeping;
      try {
        controls.set(Run, control, sys::format_cpu_list(cpus));
      } catch (const std::system_error& error) {
        if (error.code().value() != EIO && error.code().value() != EINVAL &&
            error.code().value() != EPERM && error.code().value() != EROFS &&
            error.code().value() != EACCES)
          throw;
        controls.collect(Run, [&](json& facts) {
          facts["unmovable_irqs"][item.path().filename().string()] = error.what();
        });
      }
    }
    const auto runtime = read_kernel_value("/proc/sys/kernel/sched_rt_runtime_us");
    const auto period = read_kernel_value("/proc/sys/kernel/sched_rt_period_us");
    if (std::stoll(runtime) == 0 || std::stoll(period) <= 0)
      throw ToolError("kernel has no admitted RT bandwidth");
    controls.collect(Run, [&](json& facts) {
      facts["rt_runtime_us"] = runtime;
      facts["rt_period_us"] = period;
      facts["preempt_rt"] = fs::exists("/sys/kernel/realtime")
                                ? json(read_kernel_value("/sys/kernel/realtime"))
                                : json(nullptr);
      facts["firmware_and_per_cpu_interruptions"] = "not bounded by CPU partition";
    });
  }

  /// Verify active controller interrupts respect isolated capture reservations.
  void admit_interrupts(const fs::path& pci,
                        const fs::path& interrupts = sys::capture_irq_directory(),
                        const fs::path& descriptors = "/sys/kernel/irq") {
    for (int irq : sys::active_pci_irqs(pci, descriptors)) {
      const auto effective =
          read_kernel_value(interrupts / std::to_string(irq) / "effective_affinity_list");
      // Ordinary supervision observes Linux-managed IRQs; only isolated capture owns their placement.
      if (env("MMLTK_CAPTURE_ORDINARY") != "1" &&
          !sys::capture_irq_route_matches(placement_.reserved, effective, effective))
        throw ToolError("xHCI interrupt execution overlaps the capture reservation");
      controls.collect(Device,
                       [&](json& facts) { facts["xhci_irqs"][std::to_string(irq)] = effective; });
    }
  }

  /// Validate the worker’s requested device and establish reversible device policy.
  void admit_device(const sys::CapturePlacementRequest& request, int thread) {
    // No queued packet can retain the streaming file. The monitor serializes
    // this scoped duplicate with admission sealing and the retirement reply.
    FileDescriptor transferred(
        static_cast<int>(::syscall(SYS_pidfd_getfd, thread, request.camera_fd, 0)));
    const int opened = transferred.get();
    if (opened < 0)
      throw std::system_error(errno, std::generic_category(),
                              "obtain authenticated capture descriptor");
    struct stat device{};
    if (::fstat(opened, &device) < 0 || !S_ISCHR(device.st_mode))
      throw ToolError("worker did not transfer an opened character device");
    const auto number = fs::path("/sys/dev/char") / (std::to_string(::major(device.st_rdev)) + ":" +
                                                     std::to_string(::minor(device.st_rdev)));
    const auto camera = fs::canonical(number);
    FileDescriptor video_identity(::open(camera.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    const bool direct = request.usb.direct();
    if (request.usb.kernel_session &&
        (!direct || request.role != sys::CaptureWorkerRole::Readiness ||
         env("MMLTK_CAPTURE_KERNEL_SESSION") != "1"))
      throw ToolError("USB DMA session was not selected for this supervised readiness owner");
    if (fs::canonical(camera / "subsystem").filename() != (direct ? "usb" : "video4linux"))
      throw ToolError("capture file subsystem differs from selected transport");
    auto usb = camera;
    while (usb != usb.root_path() && !fs::exists(usb / "idVendor"))
      usb = usb.parent_path();
    if (usb == usb.root_path())
      throw ToolError("capture device has no identifiable USB transport");
    auto pci = usb;
    while (pci != pci.root_path() &&
           !(fs::exists(pci / "driver") && fs::canonical(pci / "driver").filename() == "xhci_hcd"))
      pci = pci.parent_path();
    if (pci == pci.root_path())
      throw ToolError("capture device has no identifiable xHCI controller");
    std::string gpu(request.gpu_pci.data(),
                    strnlen(request.gpu_pci.data(), request.gpu_pci.size()));
    std::ranges::transform(gpu, gpu.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (!std::regex_match(gpu, std::regex("[0-9a-f]{4,8}:[0-9a-f]{2}:[0-9a-f]{2}\\.[0-7]")))
      throw ToolError("invalid selected GPU PCI identity");
    FileDescriptor usb_identity(::open(usb.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    const auto pin = [](int fd) {
      return fs::path("/proc/self/fd") / std::to_string(fd);
    };
    v4l2_capability capability{};
    // A disconnected open file cannot answer the live UVC QUERYCAP. Pin the
    // sysfs inode on both sides of that check before authorizing a control.
    usbdevfs_connectinfo connection{};
    const auto connected = [&] {
      return direct ? ::ioctl(opened, USBDEVFS_CONNECTINFO, &connection) == 0 &&
                          connection.devnum == std::stoul(read_kernel_value(usb / "devnum"))
                    : ::ioctl(opened, VIDIOC_QUERYCAP, &capability) == 0;
    };
    if (video_identity.get() < 0 || usb_identity.get() < 0 || !connected() ||
        !fs::equivalent(number, pin(video_identity.get())) ||
        !fs::equivalent(usb, pin(usb_identity.get())))
      throw ToolError("opened capture interface disappeared or was replaced");
    if (!gpu_.empty()) {
      if (direct != direct_ || function_.kernel_session != request.usb.kernel_session ||
          (direct &&
           (function_.control != request.usb.control || function_.stream != request.usb.stream)) ||
          ::syscall(SYS_kcmp, ::getpid(), ::getpid(), KCMP_FILE, static_cast<unsigned long>(opened),
                    static_cast<unsigned long>(camera_.get())) != 0 ||
          gpu_ != gpu || !fs::equivalent(pin(usb_identity_.get()), pin(usb_identity.get())) ||
          !fs::equivalent(pin(video_identity_.get()), pin(video_identity.get())))
        throw ToolError("capture worker device ownership differs");
      return;
    }
    admit_interrupts(pci);
    camera_ = std::move(transferred);
    usb_identity_ = std::move(usb_identity);
    video_identity_ = std::move(video_identity);
    gpu_ = gpu;
    direct_ = direct;
    if (direct)
      prepare_video(request, thread, usb);
    controls.collect(Device, [&](json& facts) {
      if (direct) {
        facts["usb_control_interface"] = function_.control;
        facts["usb_stream_interface"] = function_.stream;
      }
      facts["controller"] = pci.filename().string();
      facts["uvc_completion"] =
          request.usb.kernel_session ? "supervised xHCI DMA-BUF completion"
          : direct
              ? "usbfs bulk request reaped by readiness worker"
              : "kernel uvcvideo deferred work; individual workqueue execution CPU unavailable";
      facts["gpu_pci"] = gpu;
      facts["usb_device"] = usb.filename().string();
      facts["gpu_application_clocks_mhz"] = nullptr;
    });
    if (env("MMLTK_CAPTURE_ORDINARY") == "1")
      return;
    controls.set(Device, pin(usb_identity_.get()) / "power/control", "on", [&] {
      if (!connected() || !fs::equivalent(number, pin(video_identity_.get())))
        throw ToolError("opened capture device lost during power admission");
    });
    controls.collect(Device, [&](json& facts) {
      facts["usb_power"] = read_kernel_value(usb / "power/control");
    });
    gpu_uuid_ = query("uuid");
    if (!gpu_uuid_.starts_with("GPU-")) {
      controls.collect(Device, [](json& facts) {
        facts["gpu_controls_unavailable"] = "selected GPU UUID unavailable";
      });
      gpu_uuid_.clear();
      return;
    }
    const auto previous = query("persistence_mode");
    controls.collect(Device, [&](json& facts) { facts["prior_gpu_persistence"] = previous; });
    if (previous == "Enabled" || previous == "Disabled") {
      if (previous == "Disabled")
        apply_gpu(
            {"-pm", "1"}, persistence_changed_, [&] { return query("persistence_mode"); }, previous,
            "Enabled");
      if (query("persistence_mode") != "Enabled")
        throw ToolError("GPU persistence mode readback failed");
      controls.collect(Device, [&](json& facts) {
        facts["gpu_persistence"] = "Enabled";
        if (persistence_changed_)
          facts["gpu_controls"]["persistence"] = {{"before", previous}, {"applied", "Enabled"}};
      });
    } else
      controls.collect(Device, [](json& facts) { facts["gpu_persistence"] = nullptr; });
    prior_clocks_ = number_pair(query("clocks.applications.memory,clocks.applications.graphics"));
    controls.collect(
        Device, [&](json& facts) { facts["prior_gpu_application_clocks_mhz"] = prior_clocks_; });
    if (!prior_clocks_.empty()) {
      const auto result =
          smi({"--query-supported-clocks=memory,graphics", "--format=csv,noheader,nounits"});
      std::istringstream lines(result.out);
      std::pair<unsigned, unsigned> maximum{};
      for (std::string row; result.exit_code == 0 && std::getline(lines, row);) {
        const auto value = number_pair(row);
        if (!value.empty())
          maximum = std::max(
              maximum,
              std::pair{static_cast<unsigned>(std::stoul(value)),
                        static_cast<unsigned>(std::stoul(value.substr(value.find(',') + 1)))});
      }
      if (maximum.first) {
        desired_clocks_ = std::to_string(maximum.first) + "," + std::to_string(maximum.second);
        if (desired_clocks_ != prior_clocks_)
          apply_gpu(
              {"-ac", desired_clocks_}, clocks_changed_,
              [&] {
                return number_pair(
                    query("clocks.applications.memory,clocks.applications.graphics"));
              },
              prior_clocks_, desired_clocks_);
        if (number_pair(query("clocks.applications.memory,clocks.applications.graphics")) !=
            desired_clocks_)
          throw ToolError("GPU applications clock readback failed");
        controls.collect(Device, [&](json& facts) {
          facts["gpu_application_clocks_mhz"] = desired_clocks_;
          if (clocks_changed_)
            facts["gpu_controls"]["application_clocks"] = {{"before", prior_clocks_},
                                                           {"applied", desired_clocks_}};
        });
      }
    }
    controls.collect(Device, [](json& facts) {
      facts["gpu_locked_clock_range"] = "no restorable configured range readback";
    });
  }

  /// Complete direct readiness handoff and return any required session descriptor.
  common::io::ScopedFd ready_device(const sys::CapturePlacementRequest& request) {
    if (!direct_ || request.role != sys::CaptureWorkerRole::Readiness)
      return {};
    if (function_.kernel_session != request.usb.kernel_session ||
        request.usb.control != function_.control || request.usb.stream != function_.stream)
      throw ToolError("capture function changed before Ready");
    common::io::ScopedFd session;
    if (function_.kernel_session) {
      session.reset(::open(USB_VRAM_NODE, O_RDWR | O_CLOEXEC | O_NOFOLLOW));
      if (session.get() < 0)
        throw std::system_error(errno, std::generic_category(), "open supervised USB DMA producer");
      struct stat node{};
      if (::fstat(session.get(), &node) || !S_ISCHR(node.st_mode) ||
          read_kernel_value("/sys/class/misc/mmltk-usb-vram/dev") !=
              std::format("{}:{}", major(node.st_rdev), minor(node.st_rdev)))
        throw ToolError("USB DMA producer endpoint changed");
    }
    // Client closed its original V4L2 fd between Enter and Ready. Drop every
    // supervisor queue/selection reference before disconnecting the control.
    old_video_.clear();
    video_drivers_.check_open_nodes("/host/proc", old_nodes_);
    recovery_.reset(::open((fs::path("/proc/self/fd") / std::to_string(camera_.get())).c_str(),
                           O_RDWR | O_CLOEXEC));
    if (recovery_.get() < 0)
      throw std::system_error(errno, std::generic_category(),
                              "open independent USB recovery description");
    custody_.video_binding(binding_record_);
    video_drivers_.detach(
        [&] {
          usbdevfs_disconnect_claim ctrl{.interface = function_.control,
                                         .flags = USBDEVFS_DISCONNECT_CLAIM_IF_DRIVER,
                                         .driver = "uvcvideo"};
          if (::ioctl(camera_.get(), USBDEVFS_DISCONNECT_CLAIM, &ctrl) < 0)
            throw std::system_error(errno, std::generic_category(), "claim USB video control");
        },
        [&] {
          if (!function_.kernel_session)
            return claim_stream(camera_.get());
          const auto usb = fs::path("/proc/self/fd") / std::to_string(usb_identity_.get());
          usb_vram_binding binding{
            .abi = USB_VRAM_ABI,
            .bus = static_cast<unsigned>(std::stoul(read_kernel_value(usb / "busnum"))),
            .device = static_cast<unsigned>(std::stoul(read_kernel_value(usb / "devnum"))),
            .control = function_.control,
            .stream = function_.stream,
            .endpoint = 0,
            .reserved = 0,
            .gpu_pci = {}};
          if (gpu_.size() >= sizeof(binding.gpu_pci))
            throw ToolError("USB DMA device address too long");
          gpu_.copy(binding.gpu_pci, gpu_.size());
          if (::ioctl(session.get(), USB_VRAM_BIND, &binding) < 0)
            throw std::system_error(errno, std::generic_category(),
                                    "claim selected USB DMA interface");
          usbdevfs_connectinfo identity{};
          if (::ioctl(camera_.get(), USBDEVFS_CONNECTINFO, &identity) ||
              identity.devnum != binding.device)
            throw ToolError("USB device changed during DMA binding");
        },
        [&] { return selected_live(true); });
    return session;
  }

  /// Drop retained video and camera descriptors when the stream retires.
  void retire_stream() noexcept {
    old_video_.clear();
    camera_.reset();
  }

  /// Restore device settings and bindings while collecting independent cleanup failures.
  void release_device() {
    std::string errors;
    auto restore_one = [&](auto action) {
      try {
        action();
      } catch (const std::exception& error) {
        errors += error.what();
        errors += '\n';
      }
    };
    if (clocks_changed_)
      restore_one([&] {
        const auto observed =
            number_pair(query("clocks.applications.memory,clocks.applications.graphics"));
        if (observed == prior_clocks_)
          return;
        if (observed != desired_clocks_)
          throw ToolError("GPU application clocks ownership conflict");
        change({"-ac", prior_clocks_});
        if (number_pair(query("clocks.applications.memory,clocks.applications.graphics")) !=
            prior_clocks_)
          throw ToolError("GPU applications clocks restore failed");
      });
    if (persistence_changed_)
      restore_one([&] {
        const auto current = query("persistence_mode");
        if (current == "Disabled")
          return;
        if (current != "Enabled")
          throw ToolError("GPU persistence ownership conflict");
        change({"-pm", "0"});
        if (query("persistence_mode") != "Disabled")
          throw ToolError("GPU persistence restore failed");
      });
    video_drivers_.release([&](unsigned i) {
      if (camera_.get() < 0 || (i && function_.kernel_session))
        return;
      unsigned number = i ? function_.stream : function_.control;
      if (::ioctl(camera_.get(), USBDEVFS_RELEASEINTERFACE, &number) < 0 && errno != ENODEV &&
          errno != EINVAL)
        errors += "release USB video interface: " + std::generic_category().message(errno) + "\n";
    });
    retire_stream();
    restore_one([&] {
      video_drivers_.settle_old([&] {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        for (;;) {
          try {
            claim_stream(recovery_.get());
            break;
          } catch (const std::system_error& e) {
            if (e.code().value() != EBUSY || std::chrono::steady_clock::now() >= until)
              throw;
            // A foreign video or metadata handle can outlive the initial refusal.
            // Only a subsequent successful kernel claim authorizes a new UVC probe.
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
          }
        }
        unsigned stream = function_.stream;
        if (::ioctl(recovery_.get(), USBDEVFS_RELEASEINTERFACE, &stream) < 0)
          throw std::system_error(errno, std::generic_category(),
                                  "release recovery claim on old UVC streaming interface");
      });
      video_drivers_.restore(
          fs::path("/proc/self/fd") / std::to_string(usb_identity_.get()),
          [&](const fs::path& intf) {
            // Reprobe the same physical device through the retained USB file. A
            // container may see the driver's sysfs bind attribute but lack write access.
            usbdevfs_ioctl command{
              .ifno = std::stoi(read_kernel_value(intf / "bInterfaceNumber"), nullptr, 16),
              .ioctl_code = USBDEVFS_CONNECT,
              .data = nullptr};
            if (::ioctl(recovery_.get(), USBDEVFS_IOCTL, &command) < 0) {
              if (errno != ENOTTY && errno != EOPNOTSUPP)
                throw std::system_error(errno, std::generic_category(),
                                        "reconnect USB video interface");
              sys::write_kernel_value("/sys/bus/usb/drivers/uvcvideo/bind",
                                      intf.filename().string());
            }
          });
      if (recovery_.get() >= 0) {
        if (!selected_live(false))
          throw ToolError("selected V4L2 source unavailable after UVC restoration");
        custody_.video_binding({});
      }
      binding_record_.clear();
      recovery_.reset();
    });
    restore_one([&] { controls.restore(Device); });
    clocks_changed_ = false;
    persistence_changed_ = false;
    gpu_uuid_.clear();
    gpu_.clear();
    prior_clocks_.clear();
    desired_clocks_.clear();
    if (video_drivers_.pending() || recovery_.get() >= 0)
      throw sys::CaptureRestorationError(errors);
    usb_identity_.reset();
    video_identity_.reset();
    selected_instance_.reset();
    old_nodes_.clear();
    direct_ = false;
    if (!errors.empty())
      throw sys::CaptureRestorationError(errors);
  }

  /// Unwind outstanding capture policy across device and run lifetimes.
  void restore() {
    std::string failures;
    try {
      release_device();
    } catch (const std::exception& error) {
      failures = error.what();
    }
    try {
      controls.restore(Run);
    } catch (const std::exception& error) {
      failures += std::string("\n") + error.what();
    }
    if (!failures.empty())
      throw sys::CaptureRestorationError(failures);
  }

private:
  // Restoration is armed for every previously bound video interface before
  // the first disconnect, since disconnecting the VC can also unbind the VS.
  /// Pin video device identities and prepare recovery before direct capture.
  void prepare_video(const sys::CapturePlacementRequest& request, int thread, const fs::path& usb) {
    if (!supported_card(usb) || request.usb.control == request.usb.stream)
      throw ToolError("unsupported direct video function");
    FileDescriptor selected(
        static_cast<int>(::syscall(SYS_pidfd_getfd, thread, request.usb.selected_video_fd, 0)));
    struct stat info{};
    v4l2_capability capability{};
    if (selected.get() < 0 || ::fstat(selected.get(), &info) < 0 || !S_ISCHR(info.st_mode) ||
        ::ioctl(selected.get(), VIDIOC_QUERYCAP, &capability) < 0)
      throw ToolError("selected V4L2 file is no longer available");
    const auto video =
        fs::canonical(fs::path("/sys/dev/char") / (std::to_string(major(info.st_rdev)) + ":" +
                                                   std::to_string(minor(info.st_rdev))));
    const auto cfg = read_kernel_value(usb / "bConfigurationValue");
    const std::array<unsigned, 2> numbers{request.usb.control, request.usb.stream};
    std::array<fs::path, 2> interfaces;
    for (std::size_t i = 0; i < numbers.size(); ++i) {
      auto intf = usb / (usb.filename().string() + ":" + cfg + "." + std::to_string(numbers[i]));
      if (fs::canonical(intf).parent_path() != usb ||
          read_kernel_value(intf / "bInterfaceClass") != "0e" ||
          read_kernel_value(intf / "bInterfaceSubClass") != (i ? "02" : "01"))
        throw ToolError("selected USB video interfaces are not exclusively uvcvideo");
      interfaces[i] = intf;
    }
    if (fs::canonical(video / "device") != interfaces[0] &&
        fs::canonical(video / "device") != interfaces[1])
      throw ToolError("selected V4L2 file and USB video function differ");
    selected_name_ = video.filename();
    selected_instance_.reset(::open(video.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    if (selected_instance_.get() < 0)
      throw std::system_error(errno, std::generic_category(),
                              "pin selected V4L2 instance before takeover");
    old_nodes_ = {info.st_rdev};
    function_ = request.usb;
    video_drivers_.prepare(interfaces);
    binding_record_ = usb.string() + " devnum=" + read_kernel_value(usb / "devnum") + " uvcvideo " +
                      interfaces[0].filename().string() + " " + interfaces[1].filename().string();
    // Reserve independent metadata queues on this function before changing any
    // binding. The later plain VS claim also detects passive or raced opens.
    for (const auto& entry : fs::directory_iterator("/sys/class/video4linux")) {
      const auto sibling = fs::canonical(entry.path());
      if (sibling == video)
        continue;
      auto parent = fs::canonical(sibling / "device");
      if (parent != interfaces[0] && parent != interfaces[1])
        continue;
      const auto path = fs::path("/dev") / entry.path().filename();
      FileDescriptor meta(::open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
      struct stat node{};
      v4l2_capability caps{};
      if (meta.get() < 0 || ::fstat(meta.get(), &node) < 0 || !S_ISCHR(node.st_mode) ||
          fs::canonical(fs::path("/sys/dev/char") / (std::to_string(major(node.st_rdev)) + ":" +
                                                     std::to_string(minor(node.st_rdev)))) !=
              sibling ||
          ::ioctl(meta.get(), VIDIOC_QUERYCAP, &caps) < 0 ||
          !(caps.device_caps & V4L2_CAP_META_CAPTURE))
        throw ToolError("cannot exclusively admit selected UVC metadata node");
      v4l2_requestbuffers buffers{};
      buffers.count = 1;
      buffers.type = V4L2_BUF_TYPE_META_CAPTURE;
      buffers.memory = V4L2_MEMORY_MMAP;
      if (::ioctl(meta.get(), VIDIOC_REQBUFS, &buffers) < 0)
        throw std::system_error(errno, std::generic_category(),
                                "reserve selected camera metadata queue");
      old_nodes_.push_back(node.st_rdev);
      old_video_.push_back(std::move(meta));
    }
    old_video_.push_back(std::move(selected));
  }

  /// Verify the selected node still represents the expected camera instance.
  bool selected_live(bool original) const {
    std::error_code error;
    const auto sys = fs::path("/sys/class/video4linux") / selected_name_;
    const auto pinned = [](int fd) {
      return fs::path("/proc/self/fd") / std::to_string(fd);
    };
    if (original && !fs::equivalent(sys, pinned(selected_instance_.get()), error))
      return false;
    FileDescriptor fd(
        ::open((fs::path("/dev") / selected_name_).c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC));
    struct stat info{};
    v4l2_capability caps{};
    if (fd.get() < 0 || ::fstat(fd.get(), &info) < 0 || info.st_rdev != old_nodes_.front() ||
        ::ioctl(fd.get(), VIDIOC_QUERYCAP, &caps) < 0 ||
        !(caps.device_caps & V4L2_CAP_VIDEO_CAPTURE))
      return false;
    const auto number = fs::path("/sys/dev/char") / (std::to_string(major(info.st_rdev)) + ":" +
                                                     std::to_string(minor(info.st_rdev)));
    const auto intf = fs::canonical(sys / "device", error);
    return !error && fs::equivalent(number, sys, error) &&
           fs::equivalent(intf.parent_path(), pinned(usb_identity_.get()), error) &&
           (!original || fs::equivalent(sys, pinned(selected_instance_.get()), error));
  }

  /// Claim the streaming interface after the prior UVC owner releases it.
  void claim_stream(int fd) {
    unsigned number = function_.stream;
    if (::ioctl(fd, USBDEVFS_CLAIMINTERFACE, &number) < 0)
      throw std::system_error(
          errno, std::generic_category(),
          "claim streaming interface released by last old UVC video/metadata owner");
  }

  /// Retain the original video node basename for later identity checks.
  fs::path selected_name_;
  /// Pin the selected instance across device path changes.
  FileDescriptor selected_instance_;
  /// Record original video device numbers for open-file checks.
  std::vector<dev_t> old_nodes_;
  /// Keep original video descriptors alive during the ownership transition.
  std::vector<FileDescriptor> old_video_;
  /// Preserve an independent descriptor for recovering device ownership.
  FileDescriptor recovery_;
  /// Track claims and pending driver restoration for both USB interfaces.
  CaptureVideoDriverCustody video_drivers_;
  /// Retain the admitted camera function and kernel session requirement.
  sys::CaptureUsbFunction function_{};
  /// Distinguish direct USB capture from ordinary video ownership.
  bool direct_{};
  /// Own reversible kernel settings and optional host observations.
  CaptureHostControls controls;

  /// Run a targeted NVIDIA control command with a five-second timeout.
  ProcessResult smi(std::vector<std::string> arguments) const {
    arguments.insert(arguments.begin(),
                     {"/usr/bin/nvidia-smi", "-i", gpu_uuid_.empty() ? gpu_ : gpu_uuid_});
    RunOptions options{};
    options.timeout = std::chrono::seconds(5);
    return tools::capture(arguments, options);
  }

  /// Read unitless GPU fields or return empty on command failure.
  std::string query(const std::string& fields) const {
    const auto result = smi({"--query-gpu=" + fields, "--format=csv,noheader,nounits"});
    return result.exit_code ? std::string{} : trim(result.out);
  }

  /// Track possible partial GPU changes and require successful readback.
  template <class Observe>
  void apply_gpu(const std::vector<std::string>& arguments, bool& owned, Observe observe,
                 const std::string& previous, const std::string& desired) {
    const auto result = smi(arguments);
    // NVIDIA reports unsupported operations, bad arguments and permission
    // refusals synchronously. Interrupted commands may already have applied.
    owned = result.exit_code == 0 || result.timed_out || result.signal != 0 || result.cancelled ||
            result.exit_code == 255;
    if (result.exec_errno)
      owned = false;
    if (owned) {
      const auto current = observe();
      if (current == previous)
        owned = false;
      if (result.exit_code == 0 && current != desired)
        throw ToolError("capture GPU control readback failed");
    }
    if (result.exit_code)
      throw ToolError("capture GPU control failed: " + trim(result.err + result.out));
  }

  /// Apply a GPU control command and throw on unsuccessful completion.
  void change(const std::vector<std::string>& arguments) const {
    const auto result = smi(arguments);
    if (result.exit_code)
      throw ToolError("capture GPU control failed: " + trim(result.err + result.out));
  }

  /// Hold the CPU reservation governing capture placement checks.
  sys::CaptureCorePlacement placement_;
  /// Borrow the active capture run for durable recovery information.
  CaptureRun& custody_;
  /// Retain the USB binding description needed for recovery.
  std::string binding_record_;
  /// Identify the selected GPU before its UUID becomes available.
  std::string gpu_;
  /// Target subsequent control commands by stable GPU identity.
  std::string gpu_uuid_;
  /// Remember the original clock pair for conditional restoration.
  std::string prior_clocks_;
  /// Record the requested clock pair to detect intervening changes.
  std::string desired_clocks_;
  /// Hold the camera descriptor through stream retirement.
  FileDescriptor camera_;
  /// Pin the USB device against path reuse.
  FileDescriptor usb_identity_;
  /// Retain video identity during admission and restoration.
  FileDescriptor video_identity_;
  /// Remember whether persistence mode may require rollback.
  bool persistence_changed_ = false;
  /// Remember whether application clock settings may require rollback.
  bool clocks_changed_ = false;
};
}  // namespace mmltk::tools::capture_rt
