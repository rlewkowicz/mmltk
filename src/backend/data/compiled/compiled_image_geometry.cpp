#include "src/backend/data/compiled/compiled_image_geometry.h"
#include <cerrno>
#include <array>
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include <fcntl.h>
#include <stdexcept>
#include <system_error>
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/common/io/file_memory.h"
namespace mmltk::backend::data {
std::optional<CompiledImageGeometryRead> read_compiled_image_geometry(const std::filesystem::path& path) {
 if (path.empty()) return std::nullopt;
 const common::io::FileHandle file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
 if (file.get() < 0) {
  const int error = errno;
  if (error == ENOENT || error == ENOTDIR) return std::nullopt;
  throw std::system_error(error, std::generic_category(), "open compiled dataset " + path.string());
 }
 const auto snapshot = [&] {
  try {
   return common::io::FileSnapshot::Read(file.get());
  } catch (const std::runtime_error&) { throw std::runtime_error("Compiled dataset is not a readable regular file: " + path.string()); }
 };
 const auto identity = snapshot();
 std::array<std::uint8_t, 8> prefix{};
 file.pread_all(prefix.data(), prefix.size(), 0);
 if (tensor::is_coordinator(prefix)) {
  auto object = tensor::Object::open(path);
  const auto& facts = object->manifest().control;
  if (object->snapshot() != identity) throw std::runtime_error("tensor coordinator changed during geometry inspection");
  return CompiledImageGeometryRead{{{facts.width, facts.height}, static_cast<imaging::resample::ImageResizeMode>(facts.resize)}, identity};
 }
 const auto header = read_compiled_header(file);
 (void)validate_compiled_file_sections(header, identity.bytes);
 if (snapshot() != identity || common::io::FileSnapshot::ReadIfRegular(path) != identity) throw std::runtime_error("Compiled dataset changed during geometry inspection: " + path.string());
 return CompiledImageGeometryRead{{{header.image_width, header.image_height}, header.resize_mode}, identity};
}
}  // namespace mmltk::backend::data
