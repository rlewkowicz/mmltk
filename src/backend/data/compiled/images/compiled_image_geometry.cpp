#include "compiled/compiled_image_geometry.h"
#include "pch_std.h"
#include "compiled/compiled_file_utils.h"

namespace mmltk::backend::data {
std::optional<CompiledImageGeometryRead> read_compiled_image_geometry(
    const std::filesystem::path& path) {
  if (path.empty())
    return std::nullopt;
  auto input = CompiledFile::try_open(path);
  if (!input) {
    if (input.error() == std::errc::no_such_file_or_directory ||
        input.error() == std::errc::not_a_directory)
      return std::nullopt;
    if (input.error() == std::errc::no_such_device)
      throw std::runtime_error("Compiled dataset is not a readable regular file: " + path.string());
    throw std::system_error(input.error(), "open compiled dataset " + path.string());
  }
  const auto header = input->header();
  if (!input->object())
    (void)validate_compiled_file_sections(header, input->snapshot().bytes);
  input->require_unchanged();
  return CompiledImageGeometryRead{{{header.image_width, header.image_height}, header.resize_mode},
                                   input->snapshot()};
}
}  // namespace mmltk::backend::data
