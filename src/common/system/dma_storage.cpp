#include "dma_storage.h"
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <linux/magic.h>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <utility>
#include "common/io/scoped_fd.h"

namespace mmltk::common::system {
/// Resolve canonical storage and controller paths when validating a projected storage layout.
namespace fs = std::filesystem;

std::optional<FilesystemUuid> filesystem_uuid(int descriptor) noexcept {
  /// Kernel reply containing the filesystem identifier and the number of bytes returned.
  struct Identity {
    /// Reported UUID length in bytes, required to match the entire destination array.
    std::uint8_t length{};
    /// Raw identifier returned for the filesystem containing the open descriptor.
    FilesystemUuid bytes{};
  } id;

  if (::ioctl(descriptor, _IOR(0x15, 0, Identity), &id) || id.length != id.bytes.size() ||
      id.bytes == FilesystemUuid{})
    return {};
  return id.bytes;
}

std::string uuid_text(const FilesystemUuid& id) {
  std::string out;
  out.reserve(36);
  for (std::size_t i = 0; i < id.size(); ++i) {
    if (i == 4 || i == 6 || i == 8 || i == 10)
      out.push_back('-');
    std::format_to(std::back_inserter(out), "{:02x}", id[i]);
  }
  return out;
}

NvmeBlock nvme_block(std::uint64_t device) {
  auto node = fs::canonical(std::format("/sys/dev/block/{}:{}", major(device), minor(device)));
  const auto block = fs::exists(node / "partition") ? node.parent_path() : node;
  auto controller = block.parent_path();
  const auto bus = controller.parent_path();
  const auto function = bus.parent_path();
  auto pci = function.filename().string();
  if (bus.filename() != "nvme" || !controller.filename().native().starts_with("nvme") ||
      !block.filename().native().starts_with(controller.filename().string() + "n") ||
      fs::canonical(fs::path("/sys/bus/pci/devices") / pci) != function)
    throw std::runtime_error("regular tensor requires an identified physical NVMe controller");
  return {std::move(node), std::move(controller), std::move(pci)};
}

DmaStorage inspect_dma_storage(const fs::path& source, bool application) {
  std::ifstream stream(source);
  if (!stream)
    throw std::runtime_error("Storage profile unavailable: " + source.string());
  const auto profile = nlohmann::json::parse(stream);
  const auto& devices = profile.at("devices");
  if (profile.at("schema") != 2 || !devices.is_array() || devices.empty() ||
      devices.size() > dma_profile_drive_limit ||
      !profile.at("default_shards").is_number_unsigned() ||
      profile.at("default_shards") != devices.size() ||
      !profile.at("test_budget_bytes").is_number_unsigned())
    throw std::runtime_error("Incomplete storage profile");
  DmaStorage result{.test_budget_bytes = profile.at("test_budget_bytes").get<std::uint64_t>()};
  std::set<FilesystemUuid> volumes;
  std::set<fs::path> controllers;
  for (const auto& drive : devices) {
    const fs::path name = drive.at("compile_directory").get<std::string>();
    if (!name.is_absolute() || name == name.root_path() || name.native().contains('\0') ||
        name.native() != name.lexically_normal().native() || name == "/dev" ||
        name.native().starts_with("/dev/"))
      throw std::runtime_error("Invalid storage directory");
    const auto target = "/host" + name.string();
    const auto directory = application ? fs::path(target) : name;
    if (directory != fs::canonical(directory) || ::access(directory.c_str(), R_OK | W_OK | X_OK))
      throw std::runtime_error("Missing, aliased or unwritable tensor directory " +
                               directory.string());
    io::ScopedFd file(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    struct stat identity{};
    struct statfs filesystem{};
    struct statvfs usage{};
    if (file.get() < 0 || ::fstat(file.get(), &identity) || ::fstatfs(file.get(), &filesystem) ||
        filesystem.f_type != EXT4_SUPER_MAGIC || ::fstatvfs(file.get(), &usage) ||
        (usage.f_flag & ST_RDONLY) || !usage.f_frsize ||
        usage.f_bavail > std::numeric_limits<std::uint64_t>::max() / usage.f_frsize ||
        usage.f_frsize * usage.f_bavail <= DmaStorage::working_margin)
      throw std::runtime_error("Expected writable ext4 tensor storage with free space at " +
                               directory.string());
    const auto uuid = filesystem_uuid(file.get());
    if (!uuid || !volumes.insert(*uuid).second)
      throw std::runtime_error("Missing or duplicate tensor filesystem UUID at " +
                               directory.string());
    const auto observed = uuid_text(*uuid);
    if (drive.at("filesystem_uuid") != observed)
      throw std::runtime_error("Incorrect tensor filesystem at " + directory.string());
    const auto block = nvme_block(identity.st_dev);
    std::string serial;
    if (!std::getline(std::ifstream(block.controller / "serial"), serial))
      throw std::runtime_error("Missing NVMe serial at " + directory.string());
    serial.erase(serial.find_last_not_of(" \t\r") + 1);
    if (!controllers.insert(block.controller).second || serial.empty() ||
        drive.at("serial") != serial)
      throw std::runtime_error("Missing, incorrect or duplicate NVMe controller at " +
                               directory.string());
    result.volumes.push_back({target, observed, usage.f_frsize * usage.f_bavail, identity.st_dev});
  }
  return result;
}

DmaStorage projected_dma_storage() {
  const auto* layout = std::getenv("MMLTK_DMA_STORAGE_LAYOUT");
  if (!layout || !*layout)
    throw std::runtime_error("Storage profile not projected by wrapper");
  return inspect_dma_storage(layout, true);
}
}  // namespace mmltk::common::system
