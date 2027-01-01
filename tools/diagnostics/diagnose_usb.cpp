module;
#include <cerrno>
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>
/// Describe USB topology and current video state without starting a stream.
export module mmltk.tools.diagnose_usb;
import std;
import mmltk.tools.cpp_support;

namespace {
/// Traverse sysfs links and device attribute directories.
namespace fs = std::filesystem;
/// Read host USB topology through the diagnostic container’s sysfs mount.
const fs::path sys{"/host-sys"};

/// Read a device attribute for best-effort reporting.
std::string read(const fs::path& path) {
  std::ifstream input(path);
  std::array<char, 512> bytes{};
  if (!input.getline(bytes.data(), bytes.size()) && input.gcount() == 0)
    return {};
  std::string value(bytes.data());
  for (char& c : value)
    if (static_cast<unsigned char>(c) < 32)
      c = ' ';
  while (!value.empty() && value.back() == ' ')
    value.pop_back();
  return value;
}

/// Substitute a visible unavailable marker for absent attributes.
std::string shown(const std::string& value) {
  return value.empty() ? "unavailable" : value;
}

/// Resolve a device link without propagating filesystem lookup failures.
fs::path resolved(const fs::path& path) {
  std::error_code error;
  const auto result = fs::canonical(path, error);
  return error ? fs::path{} : result;
}

/// Return sorted directory entries with a bound of 4,096 paths.
std::vector<fs::path> entries(const fs::path& path) {
  std::vector<fs::path> result;
  std::error_code error;
  for (fs::directory_iterator it(path, error), end; !error && it != end && result.size() < 4096;
       it.increment(error))
    result.push_back(it->path());
  std::ranges::sort(result);
  return result;
}

/// Read negotiated USB speed in megabits per second or return zero.
double speed(const fs::path& path) {
  const auto value = read(path / "speed");
  double result = 0;
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), result);
  return parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size() ? result : 0;
}

/// Recover the bound kernel driver name from its sysfs link.
std::string driver(const fs::path& path) {
  return resolved(path / "driver").filename().string();
}

/// Inspect cached capability descriptors without waking the USB device.
void capabilities(const fs::path& path) {
  // Cached BOS descriptors only: no device requests, wakeups or stream probes.
  std::ifstream input(path / "bos_descriptors", std::ios::binary);
  std::array<unsigned char, 65536> bytes{};
  input.read(reinterpret_cast<char*>(bytes.data()), bytes.size());
  const auto size = static_cast<std::size_t>(input.gcount());
  const auto le = [&](std::size_t offset, unsigned count) {
    std::uint32_t value = 0;
    for (unsigned i = 0; i < count; ++i)
      value |= std::uint32_t{bytes[offset + i]} << (8 * i);
    return value;
  };
  if (size < 5 || bytes[0] < 5 || bytes[1] != 15 || le(2, 2) > size || le(2, 2) < bytes[0]) {
    std::cout << "  Advertised speed capabilities: unavailable (no readable valid cached BOS)\n";
    return;
  }
  bool found = false;
  const auto total = le(2, 2);
  for (std::size_t pos = bytes[0]; pos + 3 <= total;) {
    const auto length = bytes[pos];
    if (length < 3 || pos + length > total)
      break;
    if (bytes[pos + 1] == 16 && bytes[pos + 2] == 3 && length >= 10) {
      const auto supported = le(pos + 4, 2);
      constexpr std::array<double, 4> rates{1.5, 12, 480, 5000};
      std::cout << "  BOS supported USB rates (Mb/s):";
      for (unsigned i = 0; i < rates.size(); ++i)
        if (supported & (1u << i))
          std::cout << ' ' << rates[i];
      std::cout << '\n';
      found = true;
    }
    if (bytes[pos + 1] == 16 && bytes[pos + 2] == 10 && length >= 16) {
      const auto count = (le(pos + 4, 4) & 31) + 1;
      if (12 + count * 4 <= length) {
        std::array<double, 2> maximum{};
        constexpr std::array<double, 4> units{0.000001, 0.001, 1, 1000};
        for (unsigned i = 0; i < count; ++i) {
          const auto attribute = le(pos + 12 + i * 4, 4);
          const auto direction = (attribute >> 7) & 1;
          maximum[direction] =
              std::max(maximum[direction], ((attribute >> 16) & 255) * units[(attribute >> 4) & 3]);
        }
        std::cout << "  BOS maximum advertised rate per lane: RX " << maximum[0] << ", TX "
                  << maximum[1] << " Mb/s (not a per-outlet or aggregate-lane rating)\n";
        found = true;
      }
    }
    pos += length;
  }
  if (!found)
    std::cout << "  Advertised speed capabilities: no SuperSpeed rate in cached BOS\n";
}

/// Report available properties of a hub’s individual outlet.
void port_details(const fs::path& port) {
  const auto peer = resolved(port / "peer");
  const auto connected = resolved(port / "device");
  std::cout << "    " << port.filename().string() << "  type=" << shown(read(port / "connect_type"))
            << "  peer=" << (peer.empty() ? "none reported" : peer.filename().string())
            << "  outlet max=not exposed\n";
  if (!connected.empty())
    std::cout << "      connected: " << connected.filename().string() << "  "
              << shown(read(connected / "product")) << "  " << shown(read(connected / "speed"))
              << " Mb/s\n";
  const auto disabled = read(port / "disable");
  const auto state = read(port / "state");
  const auto location = read(port / "location");
  const auto connector = resolved(port / "connector");
  if (!disabled.empty() || !state.empty() || !location.empty() || !connector.empty())
    std::cout << "      disabled=" << shown(disabled) << " state=" << shown(state)
              << " firmware location=" << shown(location)
              << " connector=" << shown(connector.filename().string()) << '\n';
}

/// Enumerate hub ports and their reported companion relationships.
void hub_ports(const std::string& id, const fs::path& path) {
  std::cout << "\n  Hub " << id << "  " << shown(read(path / "product"))
            << "  ports=" << shown(read(path / "maxchild")) << '\n'
            << (id.starts_with("usb") ? "  Root bus reported maximum: " : "  Current hub uplink: ")
            << shown(read(path / "speed")) << " Mb/s\n";
  capabilities(path);
  std::size_t count = 0;
  for (const auto& interface : entries(path)) {
    if (read(interface / "bInterfaceClass") != "09")
      continue;
    for (const auto& port : entries(interface)) {
      if (!port.filename().string().starts_with(id + "-port"))
        continue;
      port_details(port);
      ++count;
    }
  }
  if (count == 0)
    std::cout << "    Individual port attributes unavailable\n";
}

/// Group interface discoveries under the physical USB device.
struct Device {
  /// Locate the device’s sysfs attributes and upstream topology.
  fs::path path;
  /// Collect associated video device nodes for selection and display.
  std::vector<std::string> video;
  /// Retain distinct kernel drivers bound to the device’s interfaces.
  std::set<std::string> drivers;
  /// Identify devices recognized as capture candidates.
  bool capture = false;
  /// Track video driver presence independently of discovered device nodes.
  bool video_driver = false;
};

/// Report shared devices, isolation groups and effective interrupt placement.
void controller_ownership(const fs::path& controller,
                          const std::map<std::string, Device>& devices) {
  const auto group = resolved(controller / "iommu_group");
  const auto irqs = entries(controller / "msi_irqs");
  bool effective = !irqs.empty();
  if (irqs.empty())
    std::cout << "  PCI MSI IRQ placement: unavailable\n";
  for (const auto& irq : irqs) {
    const auto number = irq.filename().string();
    const auto active = read(fs::path("/proc/irq") / number / "effective_affinity_list");
    effective &= !active.empty();
    std::cout << "  PCI IRQ " << number << " effective CPUs=" << shown(active) << " requested CPUs="
              << shown(read(fs::path("/proc/irq") / number / "smp_affinity_list")) << '\n';
  }
  std::cout << "  Active xHCI IRQ identity unverified. "
            << (effective
                    ? "Effective affinity entries alone cannot identify the live interrupt route."
                    : "One or more effective affinity endpoints are missing.")
            << '\n';
  std::cout << "  Controller IOMMU group: " << shown(group.filename().string()) << '\n';
  if (!group.empty()) {
    for (const auto& member : entries(group / "devices"))
      std::cout << "    " << member.filename().string()
                << " class=" << shown(read(member / "class")) << " driver=" << shown(driver(member))
                << '\n';
  }
  std::cout << "  USB devices sharing this PCI controller (including companion root buses):\n";
  const auto prefix = controller.string() + '/';
  for (const auto& [id, device] : devices) {
    if (!resolved(device.path).string().starts_with(prefix))
      continue;
    std::cout << "    " << id << "  " << shown(read(device.path / "product")) << "  ["
              << shown(read(device.path / "idVendor")) << ':'
              << shown(read(device.path / "idProduct")) << "]\n";
  }
  std::cout << "  VFIO would take this controller and all its USB ports from Linux; group "
               "visibility alone does not establish safe takeover.\n";
}

/// Render a packed video format identifier as four characters.
std::string fourcc(std::uint32_t value) {
  std::string result;
  for (unsigned i = 0; i < 4; ++i) {
    const auto c = (value >> (i * 8)) & 255;
    result.push_back(c >= 32 && c < 127 ? static_cast<char>(c) : '?');
  }
  return result;
}

/// Describe the USB interfaces associated with video delivery.
void video_interfaces(const fs::path& path) {
  std::cout
      << "  Scoped USB producer inventory only, no streaming or DMA qualification. Module version="
      << shown(read(sys / "module/usb_vram/version"))
      << " session device=" << shown(read(sys / "class/misc/mmltk-usb-vram/dev")) << '\n';
  for (const auto& interface : entries(path)) {
    if (read(interface / "bInterfaceClass") != "0e")
      continue;
    std::cout << "  Video interface " << interface.filename().string()
              << " subclass=" << shown(read(interface / "bInterfaceSubClass"))
              << " alternate=" << shown(read(interface / "bAlternateSetting"))
              << " driver=" << shown(driver(interface)) << '\n';
    for (const auto& endpoint : entries(interface)) {
      if (!endpoint.filename().string().starts_with("ep_"))
        continue;
      std::cout << "    " << endpoint.filename().string() << " "
                << shown(read(endpoint / "direction")) << " " << shown(read(endpoint / "type"))
                << " max packet=" << shown(read(endpoint / "wMaxPacketSize"))
                << " interval=" << shown(read(endpoint / "interval")) << '\n';
    }
  }
}

/// Read current video formats and input timings without reconfiguring capture.
void video_state(const std::string& node) {
  const auto path = fs::path{"/host-dev"} / fs::path{node}.filename();
  mmltk::tools::FileDescriptor handle(::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC));
  const int fd = handle.get();
  if (fd < 0) {
    std::cout << "  " << node << " current video format: unavailable ("
              << std::generic_category().message(errno) << ")\n";
    return;
  }
  v4l2_format format{};
  format.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
  if (::ioctl(fd, VIDIOC_G_FMT, &format) == 0) {
    std::cout << "  " << node << " current capture: " << fourcc(format.fmt.pix.pixelformat) << "  "
              << format.fmt.pix.width << 'x' << format.fmt.pix.height
              << " stride=" << format.fmt.pix.bytesperline << " bytes=" << format.fmt.pix.sizeimage
              << '\n';
    v4l2_streamparm parameters{};
    parameters.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (::ioctl(fd, VIDIOC_G_PARM, &parameters) == 0 &&
        parameters.parm.capture.timeperframe.numerator &&
        parameters.parm.capture.timeperframe.denominator) {
      const auto rate = parameters.parm.capture.timeperframe;
      std::cout << "    Negotiated capture delivery: " << rate.denominator << '/' << rate.numerator
                << " FPS (" << static_cast<double>(rate.denominator) / rate.numerator << " FPS, "
                << 1000.0 * rate.numerator / rate.denominator << " ms)\n";
    } else
      std::cout << "    Negotiated capture delivery rate: unavailable\n";
    v4l2_dv_timings timing{};
    if (::ioctl(fd, VIDIOC_QUERY_DV_TIMINGS, &timing) < 0) {
      std::cout << "    Input signal timing: unavailable ("
                << std::generic_category().message(errno) << ")\n";
    } else if (timing.type == V4L2_DV_BT_656_1120) {
      const auto& bt = timing.bt;
      std::cout << "    Input signal: " << bt.width << 'x' << bt.height
                << (bt.interlaced ? " interlaced" : " progressive")
                << " pixel clock=" << bt.pixelclock << " Hz\n";
      const double columns =
          static_cast<double>(bt.width) + bt.hfrontporch + bt.hsync + bt.hbackporch;
      const double rows =
          static_cast<double>(bt.height) + bt.vfrontporch + bt.vsync + bt.vbackporch;
      if (!bt.interlaced && columns > 0 && rows > 0 && bt.pixelclock > 0)
        std::cout << "    Input signal refresh: "
                  << static_cast<double>(bt.pixelclock) / (columns * rows) << " Hz\n";
    } else
      std::cout << "    Input signal timing: unrecognized type " << timing.type << '\n';
    std::cout << "    Capture delivery and input signal refresh do not establish distinct "
                 "console-rendered frames.\n";
  } else {
    const auto capture_error = errno;
    format = {};
    format.type = V4L2_BUF_TYPE_META_CAPTURE;
    if (::ioctl(fd, VIDIOC_G_FMT, &format) == 0)
      std::cout << "  " << node << " metadata: " << fourcc(format.fmt.meta.dataformat)
                << " buffer bytes=" << format.fmt.meta.buffersize << " (not streamed)\n";
    else
      std::cout << "  " << node << " current capture format: unavailable ("
                << std::generic_category().message(capture_error) << ")\n";
  }
}

/// Summarize one device’s identity, negotiated link and upstream sharing.
void describe(const std::string& id, const Device& device,
              const std::map<std::string, Device>& devices) {
  const auto& path = device.path;
  const auto rate = speed(path);
  std::cout << "\n"
            << id << "  " << shown(read(path / "manufacturer")) << " / "
            << shown(read(path / "product")) << "  [" << shown(read(path / "idVendor")) << ':'
            << shown(read(path / "idProduct")) << "]\n"
            << "  Negotiated link: " << shown(read(path / "speed")) << " Mb/s";
  if (rate >= 10000)
    std::cout << "  PASS: at least 10 Gbps";
  else if (rate > 0)
    std::cout << "  BELOW 10 Gbps";
  std::cout << "\n  USB descriptor revision: " << shown(read(path / "version"))
            << " (not a maximum-speed guarantee)\n  Video nodes:";
  for (const auto& video : device.video)
    std::cout << ' ' << video;
  if (device.video.empty())
    std::cout << " none";
  std::cout << "\n  Interface drivers:";
  for (const auto& name : device.drivers)
    std::cout << ' ' << name;
  if (device.drivers.empty())
    std::cout << " none observed";
  std::cout << "\n  Authorized: " << shown(read(path / "authorized"))
            << "; power control: " << shown(read(path / "power/control"))
            << "; runtime state: " << shown(read(path / "power/runtime_status")) << '\n';
  const auto port = resolved(path / "port");
  if (!port.empty()) {
    std::cout << "  Attached port:\n";
    port_details(port);
  }
  std::cout << "  Upstream path (device -> root):\n";
  bool slow_hub = false;
  fs::path controller;
  for (auto parent = resolved(path); !parent.empty() && parent != parent.root_path();
       parent = parent.parent_path()) {
    if (!read(parent / "idVendor").empty()) {
      const auto parent_rate = speed(parent);
      const auto name = parent.filename().string();
      std::cout << "    " << name << "  " << shown(read(parent / "product")) << "  "
                << shown(read(parent / "speed")) << " Mb/s\n";
      if (name != id && parent_rate > 0 && parent_rate < 10000)
        slow_hub = true;
    }
    const auto pci_class = read(parent / "class");
    if (pci_class.starts_with("0x0c03")) {
      controller = parent;
      break;
    }
  }
  if (!controller.empty()) {
    std::cout << "  Host controller: " << controller.filename().string()
              << " driver=" << shown(driver(controller))
              << " enable=" << shown(read(controller / "enable")) << '\n';
    const auto pci_rate = read(controller / "current_link_speed");
    if (!pci_rate.empty())
      std::cout << "  Controller PCIe uplink: " << pci_rate << " x"
                << shown(read(controller / "current_link_width")) << " (separate from USB link)\n";
    controller_ownership(controller, devices);
  } else
    std::cout << "  Host controller: unavailable\n";
  if (read(path / "authorized") == "0")
    std::cout << "  CHECK: Linux has not authorized this device.\n";
  if (device.capture && !device.video_driver)
    std::cout << "  CHECK: USB video interface has no bound video driver; an audio driver alone "
                 "does not provide video.\n";
  if (rate > 0 && rate < 10000) {
    if (slow_hub)
      std::cout << "  CHECK: an upstream hub/root is below 10 Gbps; this current route does not "
                   "establish a 10 Gbps path.\n";
    else
      std::cout << "  CHECK: no slower upstream link observed. Card capability, cable, adapter, "
                   "physical port or negotiation can still limit this link.\n";
    if (rate <= 480)
      std::cout << "  USB 2 connection: check the cable's SuperSpeed wiring and avoid USB 2 "
                   "hubs/adapters.\n";
  }
}
}  // namespace

/// Select USB devices or ports and print the requested read-only observations.
export int mmltk_tool_diagnose_usb(int argc, char** argv) {
  try {
    bool all = false;
    bool ports = false;
    bool video = false;
    std::string selected;
    for (int i = 1; i < argc; ++i) {
      const std::string arg = argv[i];
      if (arg == "--help" || arg == "-h") {
        std::cout << "Usage: ./mmltk --diagnose-usb [--all] [--ports] [--video] [--device "
                     "/dev/videoN|USB-PATH]\n"
                     "Default: USB video/capture devices (webcams may also appear).\n"
                     "--all lists every USB device; --device selects e.g. /dev/video0 or 2-1.\n"
                     "--ports lists every hub, its reported capabilities and ports with companion "
                     "mappings.\n"
                     "--video reads video endpoints, capture/delivery mode, metadata format and "
                     "input signal timings without changing or streaming the device.\n"
                     "Physical outlet maximums may be unavailable; root/hub capabilities do not "
                     "rate every outlet.\n"
                     "Read-only negotiated link, upstream hubs, controller sharing/IOMMU group, "
                     "kernel isolation markers and firmware identity.\n"
                     "No stream, reset, BIOS write, throughput benchmark or GUI restart.\n";
        return 0;
      }
      if (arg == "--all")
        all = true;
      else if (arg == "--ports")
        ports = true;
      else if (arg == "--video")
        video = true;
      else if (arg == "--device" && i + 1 < argc)
        selected = argv[++i];
      else
        throw std::runtime_error("unknown or incomplete option: " + arg);
    }
    const auto usb_entries = entries(sys / "bus/usb/devices");
    if (usb_entries.empty())
      throw std::runtime_error("USB sysfs unavailable or no USB devices enumerated");
    std::map<std::string, Device> devices;
    for (const auto& path : usb_entries)
      if (!read(path / "idVendor").empty())
        devices.emplace(path.filename().string(), Device{.path = path, .video = {}, .drivers = {}});
    for (const auto& path : usb_entries) {
      const auto name = path.filename().string();
      const auto colon = name.find(':');
      if (colon == std::string::npos)
        continue;
      const auto found = devices.find(name.substr(0, colon));
      if (found == devices.end())
        continue;
      auto& device = found->second;
      const auto name_driver = driver(path);
      if (!name_driver.empty())
        device.drivers.insert(name_driver);
      const bool video_interface =
          read(path / "bInterfaceClass") == "0e" || name_driver == "uvcvideo";
      device.capture |= video_interface;
      device.video_driver |= video_interface && !name_driver.empty();
    }
    for (const auto& video : entries(sys / "class/video4linux")) {
      for (auto parent = resolved(video / "device");
           !parent.empty() && parent != parent.root_path(); parent = parent.parent_path()) {
        if (read(parent / "idVendor").empty())
          continue;
        if (const auto found = devices.find(parent.filename().string()); found != devices.end()) {
          found->second.video.push_back("/dev/" + video.filename().string());
          found->second.capture = true;
          found->second.video_driver = true;
        }
        break;
      }
    }
    std::cout
        << "USB link diagnostic — target 10000 Mb/s (10 Gbps)\n"
           "USB 3.2 branding alone does not guarantee 10 Gbps. Values below are negotiated links, "
           "not video throughput.\n"
        << "Board: " << shown(read(sys / "class/dmi/id/board_vendor")) << " / "
        << shown(read(sys / "class/dmi/id/board_name"))
        << "\nBIOS: " << shown(read(sys / "class/dmi/id/bios_vendor")) << " / "
        << shown(read(sys / "class/dmi/id/bios_version")) << " / "
        << shown(read(sys / "class/dmi/id/bios_date"))
        << "\nKernel PREEMPT_RT marker: " << shown(read(sys / "kernel/realtime"))
        << " (1 means enabled; unavailable is not a negative result)"
        << "\nKernel isolated CPUs: " << shown(read(sys / "devices/system/cpu/isolated"))
        << "; nohz_full CPUs: " << shown(read(sys / "devices/system/cpu/nohz_full"))
        << "\nThese markers do not verify worker affinity, scheduling policy, cpusets or IRQ "
           "placement."
        << "\nUSB root buses (controller capability, not proof of an individual port/cable):\n";
    for (const auto& [id, device] : devices)
      if (id.starts_with("usb"))
        std::cout << "  " << id << "  " << shown(read(device.path / "product")) << "  "
                  << shown(read(device.path / "speed")) << " Mb/s\n";
    if (video) {
      std::cout << "Kernel release: " << shown(read("/proc/sys/kernel/osrelease"))
                << " RT runtime/period (us): "
                << shown(read("/proc/sys/kernel/sched_rt_runtime_us")) << "/"
                << shown(read("/proc/sys/kernel/sched_rt_period_us")) << '\n';
      for (const auto& cpu : entries(sys / "devices/system/cpu")) {
        const auto label = cpu.filename().string();
        if (label.size() < 4 || !label.starts_with("cpu") ||
            label.find_first_not_of("0123456789", 3) != std::string::npos)
          continue;
        const auto topo = cpu / "topology";
        std::cout << "  " << label << " package=" << shown(read(topo / "physical_package_id"))
                  << " core=" << shown(read(topo / "core_id"))
                  << " siblings=" << shown(read(topo / "thread_siblings_list"))
                  << " governor=" << shown(read(cpu / "cpufreq/scaling_governor")) << '\n';
      }
      std::cout << "Performance-core CPU mask: "
                << shown(read(sys / "bus/event_source/devices/cpu_core/cpus")) << '\n';
    }
    if (ports) {
      std::cout << "\nHubs and logical ports (USB 2/3 peers may share one physical outlet):\n"
                   "Per-outlet maximum speed is not exposed by standard USB port sysfs. Use the "
                   "board/hub manual for physical ratings.\n"
                   "Root maximums, advertised per-lane capabilities and negotiated uplinks are "
                   "distinct measurements.\n";
      for (const auto& [id, device] : devices)
        if (const auto children = read(device.path / "maxchild");
            !children.empty() && children != "0")
          hub_ports(id, device.path);
    }
    std::size_t count = 0;
    for (const auto& [id, device] : devices) {
      const bool matches =
          selected.empty()
              ? all || device.capture
              : id == selected || std::ranges::find(device.video, selected) != device.video.end();
      if (!matches)
        continue;
      describe(id, device, devices);
      if (video) {
        video_interfaces(device.path);
        for (const auto& node : device.video)
          video_state(node);
      }
      ++count;
    }
    std::cout << "\nBIOS settings: NOT directly readable/verified. A bound xhci_hcd driver and "
                 "enumerated SuperSpeed root show that Linux sees an enabled USB3 controller.\n"
                 "If that controller is missing, check USB/xHCI enablement and the port's "
                 "speed/mode in firmware and the motherboard manual.\n"
                 "Cable capability cannot be read reliably. To isolate it, use a known 10 Gbps "
                 "data cable, connect directly to a documented 10 Gbps port, then rerun.\n"
                 "Confirm the capture card itself supports 10 Gbps; compare another known 10 Gbps "
                 "device on the same cable/port.\n";
    if (count == 0 && (!ports || !selected.empty())) {
      std::cerr
          << "diagnose_usb: no matching USB video/capture device; try --all or --device USB-PATH\n";
      return 1;
    }
    return 0;
  } catch (const std::exception& error) {
    std::cerr << "diagnose_usb: " << error.what() << '\n';
    return 2;
  }
}
