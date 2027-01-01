module;
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include "usb/usb_vram_uapi.h"
#include "common/system/dma_setup.h"
/// Validate DMA package provenance and select supported host operations.
export module mmltk.tools.gpu_dma_package;
import std;
import mmltk.tools.cpp_digest;
import mmltk.tools.cpp_support;

/// Share package and enrollment decisions with the host wrapper.
export namespace mmltk::tools::dma {
/// Use the system’s canonical DMA action identifiers.
using Action = common::system::DmaAction;

/// Resolve a public action and reject internal capture requests.
Action parse(std::string_view name) {
  const auto action = frameworks::reflection::try_enum_from_name<Action>(name);
  if (action && *action != Action::capture)
    return *action;
  throw ToolError("unknown --gpu-dma operation", 2);
}

/// Verify locked source hashes before using package metadata.
json sources(const fs::path& root) {
  const auto lock = read_json(root / "platform/gpu-dma/sources.lock.json");
  if (lock.at("schema") != 2)
    throw ToolError("unsupported DMA package source format");
  FileHasher hash;
  for (const auto& [name, digest] : lock.at("input_sha256").items())
    if (digest != hash(root / name))
      throw ToolError("GPU DMA source digest mismatch: " + name);
  return lock;
}

/// Recognize supported Ubuntu and Fedora hosts or fail.
std::string host_platform() {
  for (const auto& line : lines(read_text("/etc/os-release"))) {
    if (line == "ID=ubuntu" || line == "ID=\"ubuntu\"")
      return "ubuntu";
    if (line == "ID=fedora" || line == "ID=\"fedora\"")
      return "fedora";
  }
  throw ToolError("GPU DMA packaging requires Ubuntu or Fedora");
}

/// Pair the host platform with validated NVIDIA PCI and UUID identities.
nlohmann::json deployment() {
  const fs::path gpus = "/proc/driver/nvidia/gpus";
  nlohmann::json devices = nlohmann::json::object();
  if (fs::is_directory(gpus)) {
    const std::regex address(R"([0-9a-f]{4}:[0-9a-f]{2}:[0-9a-f]{2}\.[0-7])");
    const std::regex uuid(R"(GPU UUID:\s+(GPU-[0-9a-f-]{36}))");
    for (const auto& gpu : fs::directory_iterator(gpus)) {
      const auto bdf = gpu.path().filename().string();
      const auto pci = fs::path("/sys/bus/pci/devices") / bdf;
      const auto information = read_text(gpu.path() / "information");
      std::smatch match;
      if (!std::regex_match(bdf, address) || trim(read_text(pci / "vendor")) != "0x10de" ||
          !trim(read_text(pci / "class")).starts_with("0x03") ||
          !std::regex_search(information, match, uuid))
        throw ToolError("invalid NVIDIA GPU identity: " + bdf);
      devices[bdf] = {{"device", trim(read_text(pci / "device"))}, {"uuid", match[1].str()}};
    }
  }
  return {{"platform", host_platform()}, {"devices", devices}};
}

/// Inspect the built package against current deployment and source identities.
json candidate(const fs::path& root, bool preflight) {
  const nlohmann::json lock = sources(root);
  const auto target = deployment();
  const bool ubuntu = target.at("platform") == "ubuntu";
  json result{{"qualified", false},
              {"raw_admitted", false},
              {"prerequisites", json::array()},
              {"enrolled", false},
              {"deployment", target}};
  const auto current = root / "build/gpu-dma/current";
  fs::path path;
  nlohmann::json record;
  if (fs::is_regular_file(current)) {
    const auto directory = trim(read_text(current));
    if (!std::regex_match(directory, std::regex("[0-9a-f]{64}")))
      throw ToolError("invalid GPU DMA package directory");
    path = current.parent_path() / directory / "manifest.json";
    record = read_json(path);
  }
  const bool stock_build = record.contains("stock");
  const auto& exporter = lock.at("sources").at("exporter");
  const auto& version = (ubuntu ? lock.at("ubuntu").at("driver") : exporter)
                            .at("version")
                            .get_ref<const std::string&>();
  const auto driver_version = ubuntu ? version.substr(0, version.find('-')) : version;
  if (preflight && target.at("devices").empty())
    throw ToolError("no NVIDIA GPU bound to the host driver");
  if (preflight && ubuntu) {
    const auto& pin = lock.at("ubuntu");
    const auto config = "/boot/config-" + pin.at("release").get<std::string>();
    if (pin.at("config_sha256") != FileHasher{}(config))
      throw ToolError("stock Ubuntu configuration differs from the selected DMA sources");
    // The host helper verifies the predecessor's live kernel and module before a driver transition.
    if (driver_version != trim(read_text("/sys/module/nvidia/version")) &&
        !(fs::is_regular_file("/var/lib/mmltk-dma/enrolled") &&
          read_text("/proc/cmdline").contains("mmltk_dma=")))
      throw ToolError("loaded NVIDIA version differs from the selected DMA sources");
    result["prerequisites"] = json::array({config, pin.at("modules"), pin.at("driver")});
  } else if (preflight && !stock_build) {
    FileHasher hash;
    for (const auto& [name, digest] : lock.at("prerequisites").items()) {
      if (!fs::is_regular_file(name) || digest != hash(name))
        throw ToolError("missing or different GPU DMA prerequisite: " + name);
      result["prerequisites"].push_back(name);
    }
  }
  if (!path.empty()) {
    FileHasher hash;
    const auto binding = path.parent_path() / "deployment.json";
    if ((stock_build && ubuntu) || !record.at("sources").contains("deployment") ||
        record.at("sources").at("deployment") != hash(binding) ||
        read_text(binding) != target.dump())
      throw ToolError("GPU DMA package belongs to another platform or GPU inventory");
    const auto expected_version =
        stock_build ? record.at("stock").at("driver").at("version").get<std::string>()
                    : driver_version;
    const auto release = lock.at("sources").at("linux-dmabuf").at("release").get<std::string>() +
                         (ubuntu ? "-nv" + driver_version : "");
    if (record.at("driver").at("version") != expected_version ||
        record.at("driver").at("abi") != exporter.at("abi") ||
        (!stock_build && record.at("release") != release) ||
        record.at("files").at("deployment.json") != record.at("sources").at("deployment"))
      throw ToolError("GPU DMA package has inconsistent driver, kernel or deployment provenance");
    const auto& devices = target.at("devices");
    std::vector<std::string> addresses;
    for (auto gpu = devices.begin(); gpu != devices.end(); ++gpu)
      addresses.push_back(gpu.key());
    const nlohmann::json unlock = read_json(root / "platform/gpu-dma/gpu-unlock.lock.json");
    const auto pci = unlock.at("pci").get<std::string>();
    const bool selected =
        devices.contains(pci) && devices.at(pci).at("device") == unlock.at("device");
    if (addresses.empty() || record.at("driver").at("pci") != nlohmann::json(addresses) ||
        record.contains("unlock") != selected ||
        (selected && (record.at("unlock").at("pci") != pci ||
                      record.at("unlock").at("device") != unlock.at("device"))))
      throw ToolError("GPU DMA exporter or unlock targets differ from the selected hardware");
    for (const auto& [name, expected] : record.at("sources").items()) {
      if (name == "development" || name == "builder" || name == "deployment")
        continue;
      if (name == "stock") {
        if (!stock_build || expected != hash(path.parent_path() / "stock.json"))
          throw ToolError("changed Fedora stock build inputs");
        continue;
      }
      const fs::path relative(name);
      if (relative.is_absolute() ||
          std::find(relative.begin(), relative.end(), fs::path("..")) != relative.end() ||
          expected != hash(root / "platform/gpu-dma" / relative))
        throw ToolError("stale GPU DMA package source: " + name);
    }
    std::istringstream inventory(read_text(root / "platform/gpu-dma/package-files.txt"));
    std::size_t count = stock_build ? 4 : 3;
    for (std::string file; std::getline(inventory, file); ++count)
      if (!record.at("sources").contains(file))
        throw ToolError("missing DMA source " + file);
    if (count != record.at("sources").size() || !record.at("sources").contains("builder") ||
        !record.at("sources").contains("development"))
      throw ToolError("incomplete DMA source inventory");
    const auto& nccl = record.at("nccl");
    if (nccl.at("patch") !=
        lock.at("input_sha256").at("platform/gpu-dma/patches/nccl-distributed.patch"))
      throw ToolError("stale distributed NCCL patch identity");
    if (nccl.at("sources") != lock.at("distributed_sha256"))
      throw ToolError("stale distributed NCCL source identities");
    if (nccl.at("sha256") == nccl.at("donor").at("sha256"))
      throw ToolError("distributed NCCL still selects the donor library");
    const nlohmann::json development = read_json(path.parent_path() / "development.json");
    if (nccl != development.at("nccl"))
      throw ToolError("distributed NCCL differs from the development payload");
    result["nccl"] = nccl;
    result["manifest_sha256"] = hash(path);
  }
  return result;
}

/// Require both the USB VRAM device node and module version. The supervisor checks hardware custody
/// and negotiates the mode.
bool usb_supervision_available() {
  std::error_code error;
  return fs::is_character_file(USB_VRAM_NODE, error) &&
         fs::exists("/sys/module/usb_vram/version", error);
}

/// Dispatch enrolled setup actions and allow status or preflight before enrollment.
json request(Action action, const fs::path& root, std::function<int()> fixture = {}) {
  const auto base = fs::path("/var/lib/mmltk-dma");
  const auto metadata = base / "enrolled";
  const bool bootstrap = action == Action::preflight || action == Action::status;
  if (!fs::exists(metadata)) {
    if (bootstrap)
      return candidate(root, action == Action::preflight);
    throw ToolError("GPU DMA package is not enrolled");
  }
  if (action == Action::build || (action == Action::qualify && !fixture) ||
      action == Action::enroll)
    throw ToolError("not a setup action");
  const auto enrolled = trim(read_text(metadata));
  if (action != Action::restore && action != Action::status) {
    const auto current = candidate(root, action == Action::preflight);
    if (!current.contains("manifest_sha256") || current.at("manifest_sha256") != enrolled)
      throw ToolError("built and enrolled GPU DMA packages differ");
  }
  return common::system::transact_dma_setup({.action = action,
                                             .package = enrolled,
                                             .session = {},
                                             .selection = {},
                                             .fixture = std::move(fixture)});
}
}  // namespace mmltk::tools::dma
