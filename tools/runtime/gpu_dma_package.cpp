module;
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include "platform/gpu-dma/usb/usb_vram_uapi.h"
#include "src/common/system/dma_setup.h"
export module mmltk.tools.gpu_dma_package;
import std;
import mmltk.tools.cpp_digest;
import mmltk.tools.cpp_support;
export namespace mmltk::tools::dma {
using Action = common::system::DmaAction;
Action parse(std::string_view name) {
 const auto action = frameworks::reflection::try_enum_from_name<Action>(name);
 if (action && *action != Action::capture) return *action;
 throw ToolError("unknown --gpu-dma operation", 2);
}
json sources(const fs::path& root) {
 const auto lock = read_json(root / "platform/gpu-dma/sources.lock.json");
 if (lock.at("schema") != 2) throw ToolError("unsupported DMA package source format");
 FileHasher hash;
 for (const auto& [name, digest] : lock.at("input_sha256").items())
  if (digest != hash(root / name)) throw ToolError("GPU DMA source digest mismatch: " + name);
 return lock;
}
json candidate(const fs::path& root, bool preflight) {
 const auto lock = sources(root);
 json result{{"qualified", false}, {"raw_admitted", false}, {"prerequisites", json::array()}, {"enrolled", false}};
 if (preflight) {
  FileHasher hash;
  for (const auto& [name, digest] : lock.at("prerequisites").items()) {
   if (!fs::is_regular_file(name) || digest != hash(name)) throw ToolError("missing or different GPU DMA prerequisite: " + name);
   result["prerequisites"].push_back(name);
  }
 }
 const auto current = root / "build/gpu-dma/current";
 if (fs::is_regular_file(current)) {
  const auto directory = trim(read_text(current));
  if (!std::regex_match(directory, std::regex("[0-9a-f]{64}"))) throw ToolError("invalid GPU DMA package directory");
  const auto path = current.parent_path() / directory / "manifest.json";
  const auto record = read_json(path);
  FileHasher hash;
  for (const auto& [name, expected] : record.at("sources").items()) {
   if (name == "development" || name == "builder") continue;
   const fs::path relative(name);
   if (relative.is_absolute() || std::find(relative.begin(), relative.end(), fs::path("..")) != relative.end() || expected != hash(root / "platform/gpu-dma" / relative))
    throw ToolError("stale GPU DMA package source: " + name);
  }
  std::istringstream inventory(read_text(root / "platform/gpu-dma/package-files.txt"));
  std::size_t count = 2;
  for (std::string file; std::getline(inventory, file); ++count)
   if (!record.at("sources").contains(file)) throw ToolError("missing DMA source " + file);
  if (count != record.at("sources").size() || !record.at("sources").contains("builder") || !record.at("sources").contains("development")) throw ToolError("incomplete DMA source inventory");
  const auto& nccl = record.at("nccl");
  if (nccl.at("patch") != lock.at("input_sha256").at("platform/gpu-dma/patches/nccl-distributed.patch") || nccl.at("sources") != lock.at("distributed_sha256") ||
      nccl.at("sha256") == nccl.at("donor").at("sha256") || nccl != read_json(path.parent_path() / "development.json").at("nccl"))
   throw ToolError("stale distributed NCCL selection");
  result["nccl"] = nccl;
  result["manifest_sha256"] = hash(path);
 }
 return result;
}
// This enables projection to the supervisor only. Native capture still
// checks the current graphics session, producer proof and negotiated mode.
bool usb_supervision_available() {
 const fs::path live = "/run/mmltk-dma/verified.json", marker = "/var/lib/mmltk-dma/enrolled", manifest = "/usr/local/lib/mmltk-dma/manifest.json";
 for (const auto& path : {live, marker, manifest}) {
  struct stat info{};
  if (::lstat(path.c_str(), &info) || !S_ISREG(info.st_mode) || info.st_uid || (info.st_mode & 0022) || fs::canonical(path) != path) return false;
 }
 if (!fs::is_character_file(USB_VRAM_NODE)) return false;
 const auto receipt = read_json(live);
 const auto enrolled = trim(read_text(marker));
 if (receipt.at("action") != "verify" || receipt.at("boot") != trim(read_text("/proc/sys/kernel/random/boot_id")) || receipt.at("package") != enrolled || FileHasher{}(manifest) != enrolled ||
     !receipt.at("producers").contains("usb_vram"))
  return false;
 const auto& producer = receipt.at("producers").at("usb_vram");
 return producer.at("abi") == USB_VRAM_ABI && producer == read_json(manifest).at("producers").at("usb_vram") && producer.at("note") == FileHasher{}("/sys/module/usb_vram/notes/.note.gnu.build-id");
}
json request(Action action, const fs::path& root, std::function<int()> fixture = {}) {
 const auto base = fs::path("/var/lib/mmltk-dma");
 const auto metadata = base / "enrolled";
 const bool bootstrap = action == Action::preflight || action == Action::status;
 if (!fs::exists(metadata)) {
  if (bootstrap) return candidate(root, action == Action::preflight);
  throw ToolError("GPU DMA package is not enrolled");
 }
 if (action == Action::build || (action == Action::qualify && !fixture) || action == Action::enroll) throw ToolError("not a setup action");
 const auto enrolled = trim(read_text(metadata));
 if (action != Action::restore && action != Action::status) {
  const auto current = candidate(root, action == Action::preflight);
  if (!current.contains("manifest_sha256") || current.at("manifest_sha256") != enrolled) throw ToolError("built and enrolled GPU DMA packages differ");
 }
 return common::system::transact_dma_setup({.action = action, .package = enrolled, .session = {}, .selection = {}, .fixture = std::move(fixture)});
}
}  // namespace mmltk::tools::dma
