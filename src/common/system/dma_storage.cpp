#include "src/common/system/dma_storage.h"
#include <cstddef>
#include <fcntl.h>
#include <filesystem>
#include <format>
#include <fstream>
#include <nlohmann/json.hpp>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>
#include "src/common/io/scoped_fd.h"
namespace mmltk::common::system {
std::vector<DmaVolume> inspect_dma_storage(const std::filesystem::path& source, bool application) {
 namespace fs = std::filesystem;
 std::ifstream stream(source);
 if (!stream) throw std::runtime_error("Storage profile unavailable");
 const auto profile = nlohmann::json::parse(stream);
 std::vector<DmaVolume> results;
 std::set<dev_t> volumes;
 for (const auto& drive : profile.at("devices")) {
  const fs::path name = drive.at("compile_directory").get<std::string>();
  if (!name.is_absolute() || name == name.root_path() || name.string().starts_with("/dev/")) throw std::runtime_error("Invalid storage directory");
  const auto target = "/host" + name.string();
  const auto directory = application ? fs::path(target) : name;
  if (directory != fs::canonical(directory) || ::access(directory.c_str(), R_OK | W_OK | X_OK)) throw std::runtime_error("Missing, aliased or unwritable tensor directory " + directory.string());
  io::ScopedFd file(::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  struct {
   unsigned char size, bytes[16];
  } uuid{};
  struct stat identity{};
  struct statvfs usage{};
  if (file.get() < 0 || ::fstat(file.get(), &identity) || ::fstatvfs(file.get(), &usage) || ::ioctl(file.get(), _IOR(0x15, 0, decltype(uuid)), &uuid) || uuid.size != 16 ||
      !volumes.insert(identity.st_dev).second)
   throw std::runtime_error("missing or duplicate tensor volume " + directory.string());
  std::string observed;
  for (unsigned i = 0; i < 16; ++i) {
   if (i == 4 || i == 6 || i == 8 || i == 10) observed += '-';
   observed += std::format("{:02x}", uuid.bytes[i]);
  }
  if (drive.at("filesystem_uuid") != observed) throw std::runtime_error("incorrect tensor filesystem at " + directory.string());
  results.push_back({target, observed, usage.f_frsize * usage.f_bavail});
 }
 if (results.empty() || results.size() != profile.at("default_shards").get<std::size_t>()) throw std::runtime_error("Incomplete storage profile");
 return results;
}
}  // namespace mmltk::common::system
