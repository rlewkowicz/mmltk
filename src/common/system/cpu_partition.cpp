#include "cpu_partition.h"
#include "cpu_affinity.h"
#include "common/io/scoped_fd.h"
#include "common/types/container_utils.h"
#include <linux/magic.h>
#include <sys/statfs.h>
#include <unistd.h>
#include <fcntl.h>
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <ranges>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace mmltk::common::system {
/// Access host control paths and compare retained filesystem identities.
namespace fs = std::filesystem;

namespace {
/// Root of the host's unified cgroup hierarchy, excluded from ancestor edits.
const fs::path cgroup_root{"/sys/fs/cgroup"};

/// Reject an unmet placement or ownership invariant with the supplied diagnostic.
void check(bool ok, const std::string& message) {
  if (!ok)
    throw std::runtime_error(message);
}

/// Attach the current errno and operation label to a failed system call.
void syscall_check(bool ok, const std::string& label) {
  if (!ok)
    throw std::system_error(errno, std::generic_category(), label);
}

/// Report restoration failure to standard error during nonthrowing teardown.
void cleanup_error(const std::exception& error) noexcept {
  std::fprintf(stderr, "capture RT restoration: %s\n", error.what());
}

/// Test exact controller membership in a whitespace-delimited kernel response.
bool has_word(const std::string& words, const char* word) {
  std::istringstream input(words);
  std::string value;
  while (input >> value)
    if (value == word)
      return true;
  return false;
}
}  // namespace

std::filesystem::path capture_irq_directory() {
  return fs::is_directory(capture_irq_mount) ? fs::path{capture_irq_mount} : fs::path{"/proc/irq"};
}

std::vector<int> active_pci_irqs(const fs::path& device, const fs::path& descriptors) {
  std::vector<int> irqs;
  if (fs::is_directory(device / "msi_irqs"))
    for (const auto& item : fs::directory_iterator(device / "msi_irqs"))
      irqs.push_back(std::stoi(item.path().filename().string()));
  else if (fs::exists(device / "irq"))
    irqs.push_back(std::stoi(read_kernel_value(device / "irq")));
  check(!irqs.empty() && std::ranges::all_of(irqs, [](int irq) { return irq > 0; }),
        "PCI interrupt identity unavailable");
  // Allocated MSI vectors without a sysfs action have no proc affinity controls.
  std::erase_if(irqs, [&](int irq) {
    return read_kernel_value(descriptors / std::to_string(irq) / "actions").empty();
  });
  check(!irqs.empty(), "PCI device has no active interrupt handlers");
  std::ranges::sort(irqs);
  return irqs;
}

CaptureCorePlacement select_capture_cores(const NumaTopology& topology,
                                          const ExecutionPlacement& placement) {
  if (!topology.verified_core_classes)
    throw std::invalid_argument("hybrid topology lacks performance-core identity");
  if (placement.numa_node < 0 ||
      !std::ranges::contains(topology.permitted_nodes, placement.numa_node))
    throw std::invalid_argument("capture NUMA node is unavailable");
  std::map<std::pair<int, int>, std::vector<const CpuTopology*>> cores;
  for (const auto& cpu : topology.cpus) {
    if (cpu.cpu < 0 || cpu.package < 0 || cpu.core < 0)
      throw std::invalid_argument("capture physical topology is incomplete");
    cores[{cpu.package, cpu.core}].push_back(&cpu);
  }
  CaptureCorePlacement result{};
  result.node = placement.numa_node;
  std::size_t count = 0;
  for (const auto& siblings : cores | std::views::values | std::views::reverse) {
    if (!std::ranges::all_of(siblings, [&](const CpuTopology* fact) {
          return fact->node == placement.numa_node &&
                 std::ranges::contains(placement.cpus, fact->cpu) &&
                 std::ranges::contains(topology.permitted_cpus, fact->cpu) &&
                 (topology.performance_cpus.empty() ||
                  std::ranges::contains(topology.performance_cpus, fact->cpu));
        }))
      continue;
    result.workers[count++] = std::ranges::min(siblings | std::views::transform(&CpuTopology::cpu));
    for (const auto* sibling : siblings)
      result.reserved.push_back(sibling->cpu);
    if (count == result.workers.size())
      break;
  }
  if (count != result.workers.size())
    throw std::invalid_argument(
        "capture requires four complete eligible physical performance cores on one NUMA node");
  if (std::ranges::all_of(placement.cpus,
                          [&](int cpu) { return std::ranges::contains(result.reserved, cpu); }))
    throw std::invalid_argument("capture requires node-local housekeeping capacity");
  std::ranges::sort(result.reserved);
  return result;
}

void verify_online_capture_siblings(const CaptureCorePlacement& placement) {
  const std::filesystem::path root("/sys/devices/system/cpu");
  const auto online = parse_cpu_list(read_kernel_value(root / "online"));
  std::vector<int> observed;
  for (int cpu : placement.workers) {
    const auto siblings = parse_cpu_list(
        read_kernel_value(root / ("cpu" + std::to_string(cpu)) / "topology/thread_siblings_list"));
    if (!std::ranges::contains(online, cpu) || !std::ranges::contains(siblings, cpu))
      throw std::runtime_error("capture worker CPU went offline");
    for (int sibling : siblings)
      if (std::ranges::binary_search(online, sibling))
        observed.push_back(sibling);
  }
  std::ranges::sort(observed);
  if (observed != placement.reserved)
    throw std::runtime_error("online physical SMT membership differs from capture reservation");
}

bool capture_irq_route_matches(std::span<const int> reserved, std::string_view admitted,
                               std::string_view observed) {
  if (reserved.empty() || admitted.empty() || observed.empty())
    return false;
  try {
    const auto assigned = parse_cpu_list(std::string(admitted)),
               actual = parse_cpu_list(std::string(observed));
    return !actual.empty() && actual == assigned && std::ranges::none_of(actual, [&](int cpu) {
      return std::ranges::contains(reserved, cpu);
    });
  } catch (const std::exception&) {
    return false;
  }
}

std::string read_kernel_value(const fs::path& path) {
  std::ifstream file(path);
  if (!file)
    throw std::system_error(errno, std::generic_category(), "open " + path.string());
  std::string value{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  if (file.bad())
    throw std::runtime_error("read " + path.string());
  while (!value.empty() && (value.back() == '\n' || value.back() == ' ' || value.back() == '\t'))
    value.pop_back();
  return value;
}

namespace {
/// Write one newline-terminated control command and record any positive progress so partial changes
/// remain eligible for rollback.
void write_control(const fs::path& path, const std::string& value, bool& applied) {
  io::ScopedFd file(::open(path.c_str(), O_WRONLY | O_CLOEXEC));
  syscall_check(file.get() >= 0, "open " + path.string());
  struct statfs fsinfo{};
  syscall_check(::fstatfs(file.get(), &fsinfo) == 0, "identify control " + path.string());
  const auto command = value + '\n';
  ssize_t count;
  do {
    count = ::write(file.get(), command.data(), command.size());
  } while (count < 0 && errno == EINTR);
  applied = count > 0;
  syscall_check(count == static_cast<ssize_t>(command.size()), "write " + path.string());
  if (fsinfo.f_type != SYSFS_MAGIC && fsinfo.f_type != PROC_SUPER_MAGIC &&
      fsinfo.f_type != CGROUP2_SUPER_MAGIC)
    syscall_check(::ftruncate(file.get(), count) == 0, "truncate control " + path.string());
}
}  // namespace

void write_kernel_value(const fs::path& path, const std::string& value) {
  bool applied = false;
  write_control(path, value, applied);
}

fs::path unified_cgroup(int tid) {
  return unified_cgroup(fs::path("/proc") / std::to_string(tid));
}

fs::path unified_cgroup(const fs::path& task) {
  std::ifstream file(task / "cgroup");
  for (std::string line; std::getline(file, line);) {
    if (!line.starts_with("0::/"))
      continue;
    fs::path path = line.substr(3);
    for (const auto& item : path)
      check(item != "..", "inaccessible host cgroup namespace");
    return path == "/" ? cgroup_root : cgroup_root / path.relative_path();
  }
  throw std::runtime_error("thread has no visible unified cgroup: " + task.string());
}

const std::string* CaptureHostSettings::set(const fs::path& path, std::string desired,
                                            const std::function<void()>& verify_identity) {
  io::ScopedFd identity(::open(path.c_str(), O_PATH | O_CLOEXEC));
  syscall_check(identity.get() >= 0, "snapshot " + path.string());
  const auto pinned = fs::path("/proc/self/fd") / std::to_string(identity.get());
  // Container sysfs is read-only. Resolve only the already pinned policy
  // file through the existing host view, and retain its descriptor for undo.
  const auto canonical = fs::canonical(pinned);
  if (canonical.string().starts_with("/sys/devices/") && fs::exists("/host/sys/devices")) {
    const auto host = fs::path("/host") / canonical.relative_path();
    io::ScopedFd writable_view(::open(host.c_str(), O_PATH | O_CLOEXEC | O_NOFOLLOW));
    syscall_check(writable_view.get() >= 0, "pin host policy " + host.string());
    check(fs::equivalent(pinned, fs::path("/proc/self/fd") / std::to_string(writable_view.get())),
          "host policy identity changed");
    identity = std::move(writable_view);
  }
  const auto target = fs::path("/proc/self/fd") / std::to_string(identity.get());
  auto previous = read_kernel_value(target);
  if (verify_identity)
    verify_identity();
  if (previous == desired)
    return nullptr;
  entries_.push_back({path, std::move(identity), std::move(previous), std::move(desired)});
  const auto& entry = entries_.back();
  bool applied = false;
  try {
    write_control(target, entry.desired, applied);
  } catch (...) {
    if (!applied)
      entries_.pop_back();
    throw;
  }
  if (verify_identity)
    verify_identity();
  check(fs::equivalent(path, target) && read_kernel_value(target) == entry.desired,
        "host control readback differs: " + path.string());
  return &entry.previous;
}

void CaptureHostSettings::restore() {
  std::string errors;
  while (!entries_.empty()) {
    const auto entry = std::move(entries_.back());
    entries_.pop_back();
    try {
      const auto pinned = fs::path("/proc/self/fd") / std::to_string(entry.identity.get());
      check(fs::equivalent(entry.path, pinned),
            "host resource was replaced: " + entry.path.string());
      const auto current = read_kernel_value(pinned);
      if (current == entry.previous)
        continue;
      check(current == entry.desired, "ownership conflict at " + entry.path.string());
      write_kernel_value(pinned, entry.previous);
      check(read_kernel_value(pinned) == entry.previous,
            "restoration readback failed: " + entry.path.string());
    } catch (const std::exception& error) {
      errors += error.what();
      errors += '\n';
    }
  }
  check(errors.empty(), errors);
}

CaptureHostSettings::~CaptureHostSettings() {
  try {
    restore();
  } catch (const std::exception& error) {
    cleanup_error(error);
  }
}

CpuPartition::CpuPartition(const fs::path& domain, const CaptureCorePlacement& placement)
    : domain_(domain), path_(domain / "mmltk-capture"), placement_(placement) {
  struct statfs info{};
  check(::statfs(domain.c_str(), &info) == 0 && info.f_type == CGROUP2_SUPER_MAGIC &&
            domain != cgroup_root && domain == unified_cgroup(::gettid()),
        "capture requires its own container cgroup on host cgroup v2");
  check(read_kernel_value(domain / "cgroup.type") == "domain" &&
            read_kernel_value(domain / "cgroup.subtree_control").empty(),
        "capture requires an undelegated container domain leaf");
  const auto cpus = format_cpu_list(placement.reserved);
  try {
    check(std::ranges::none_of(fs::directory_iterator(domain),
                               [](const auto& item) { return item.is_directory(); }),
          "container already delegates cgroup children");
    check(fs::create_directory(path_), "capture partition is already owned");
    created_ = true;
    leaf_identity_.reset(::open(path_.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC));
    syscall_check(leaf_identity_.get() >= 0, "retain capture cgroup identity");
    auto set_leaf = [&](const std::string& file, const std::string& desired) {
      leaf_settings_.emplace_back(file, desired);
      bool applied = false;
      try {
        write_control(path_ / file, desired, applied);
      } catch (...) {
        if (!applied)
          leaf_settings_.pop_back();
        throw;
      }
      const auto observed = read_kernel_value(path_ / file);
      check(observed == desired, "capture leaf control readback failed: " + file + ", requested '" +
                                     desired + "', observed '" + observed + "'");
    };
    set_leaf("cgroup.type", "threaded");
    write_kernel_value(domain / "cgroup.subtree_control", "+cpuset +pids");
    enabled_controllers_ = true;
    // Administrative migration of existing TIDs is allowed. Fork/clone from
    // the worker leaf cannot introduce an unregistered RT child.
    set_leaf("pids.max", "0");
    std::vector<fs::path> ancestors;
    for (auto parent = domain; parent != cgroup_root; parent = parent.parent_path()) {
      check(parent != parent.root_path(), "capture domain is outside cgroup v2");
      const auto state = read_kernel_value(parent / "cpuset.cpus.partition");
      if (state == "root") {
        check(parent == domain,
              "kernel cannot form a remote capture partition below another local partition");
        break;
      }
      check(state == "member", "unsupported ancestor partition: " + parent.string());
      ancestors.push_back(parent);
    }
    for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
      const auto control = *it / "cpuset.cpus.exclusive";
      const auto original = read_kernel_value(control);
      auto selected = original.empty() ? std::vector<int>{} : parse_cpu_list(original);
      selected.insert(selected.end(), placement.reserved.begin(), placement.reserved.end());
      mmltk::common::sort_unique(selected);
      ancestors_.set(control, format_cpu_list(selected));
    }
    set_leaf("cpuset.mems", std::to_string(placement.node));
    set_leaf("cpuset.cpus", cpus);
    set_leaf("cpuset.cpus.exclusive", cpus);
    set_leaf("cpuset.cpus.partition", "isolated");
    inspect();
  } catch (...) {
    try {
      restore();
    } catch (const std::exception& error) {
      if (created_)
        ancestors_.entries_.clear();
      throw CaptureRestorationError(error.what());
    }
    throw;
  }
}

fs::path CpuPartition::membership(const fs::path& task) const {
  return unified_cgroup(task);
}

void CpuPartition::inspect() const {
  inspect(path_, placement_);
}

void CpuPartition::inspect(const fs::path& leaf, const CaptureCorePlacement& placement) {
  const auto domain = leaf.parent_path();
  const auto& reserved = placement.reserved;
  const auto house = parse_cpu_list(read_kernel_value(domain / "cpuset.cpus.effective"));
  check(
      read_kernel_value(domain / "cgroup.type") == "domain threaded" &&
          read_kernel_value(leaf / "cgroup.type") == "threaded" &&
          read_kernel_value(leaf / "pids.max") == "0" &&
          read_kernel_value(leaf / "cpuset.cpus.partition") == "isolated" &&
          parse_cpu_list(read_kernel_value(leaf / "cpuset.cpus.effective")) == reserved &&
          parse_cpu_list(read_kernel_value(leaf / "cpuset.cpus.exclusive.effective")) == reserved &&
          parse_cpu_list(read_kernel_value(leaf / "cpuset.mems.effective")) ==
              std::vector<int>{placement.node} &&
          std::ranges::none_of(reserved,
                               [&](int cpu) { return std::ranges::contains(house, cpu); }),
      "capture partition lost exclusive CPU or memory placement");
}

std::array<io::ScopedFd, 2> CpuPartition::migration_files(const fs::path& task) const {
  inspect();
  check(unified_cgroup(task) == domain_,
        "worker is outside the application's threaded resource domain");
  std::array<io::ScopedFd, 2> result{
    io::ScopedFd(::open((path_ / "cgroup.threads").c_str(), O_WRONLY | O_CLOEXEC)),
    io::ScopedFd(::open((domain_ / "cgroup.threads").c_str(), O_WRONLY | O_CLOEXEC))};
  syscall_check(result[0].get() >= 0 && result[1].get() >= 0, "open worker migration controls");
  return result;
}

void CpuPartition::restore() {
  if (created_) {
    if (leaf_identity_.get() >= 0)
      check(fs::equivalent(path_, fs::path("/proc/self/fd") / std::to_string(leaf_identity_.get())),
            "capture cgroup identity changed");
    for (const auto& [file, expected] : leaf_settings_) {
      const auto observed = read_kernel_value(path_ / file);
      check(observed == expected ||
                (file == "cpuset.cpus.partition" && observed.starts_with(expected + " invalid")),
            "capture cgroup configuration changed externally: " + (path_ / file).string());
    }
    check(read_kernel_value(path_ / "cgroup.threads").empty(),
          "capture partition still owns live workers");
    // Removing our empty leaf releases its partition and exclusive set atomically.
    syscall_check(::rmdir(path_.c_str()) == 0, "release capture partition");
    created_ = false;
    leaf_identity_.reset();
  }
  if (enabled_controllers_) {
    check(std::ranges::none_of(fs::directory_iterator(domain_),
                               [](const auto& item) { return item.is_directory(); }),
          "container acquired a new delegated child");
    const auto controllers = read_kernel_value(domain_ / "cgroup.subtree_control");
    check(has_word(controllers, "cpuset") && has_word(controllers, "pids"),
          "container subtree controller ownership changed");
    write_kernel_value(domain_ / "cgroup.subtree_control", "-cpuset -pids");
    enabled_controllers_ = false;
  }
  ancestors_.restore();
}

CpuPartition::~CpuPartition() {
  try {
    restore();
  } catch (const std::exception& error) {
    // Another owner can now depend on this leaf. Withdrawing its ancestor
    // exclusivity would change that owner's live partition.
    if (created_)
      ancestors_.entries_.clear();
    cleanup_error(error);
  }
}
}  // namespace mmltk::common::system
