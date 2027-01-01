#include "image_decoder.h"
#include "common/io/file_memory.h"
#include "benchmark_image_decoder.h"
#include "pch_std.h"
#include "common/system/numa_topology.h"

namespace mmltk::backend::data::benchmark_internal {
bool has_complete_image_markers(const std::span<const std::uint8_t> encoded) noexcept {
  if (has_png_image_signature(encoded)) {
    constexpr std::array<std::uint8_t, 12> end_chunk{0U,  0U,  0U,    0U,    'I',   'E',
                                                     'N', 'D', 0xAEU, 0x42U, 0x60U, 0x82U};
    return encoded.size() >= 57U && std::ranges::equal(encoded.last(end_chunk.size()), end_chunk);
  }
  if (encoded.size() < 4U || encoded[0] != 0xFFU || encoded[1] != 0xD8U) {
    return false;
  }
  std::size_t end = encoded.size();
  while (end > 2U && encoded[end - 1U] == 0xFFU) {
    --end;
  }
  return end >= 4U && encoded[end - 2U] == 0xFFU && encoded[end - 1U] == 0xD9U;
}

BenchmarkImageHeader BenchmarkImageDecoder::read_header(std::span<const std::uint8_t> encoded,
                                                        std::uint32_t width, std::uint32_t height) {
  try {
    return decoder_.read_header(encoded, ImageCodecSelection::PngOrTurboJpeg,
                                JpegCmykInterpretation::FromHeader, width, height);
  } catch (const ImageDecodeError& error) {
    throw BenchmarkImageError(error.what());
  }
}

std::span<const std::uint8_t> BenchmarkImageDecoder::decode_rgb(
    std::span<const std::uint8_t> encoded, const BenchmarkImageHeader& header,
    std::span<std::byte> workspace) {
  try {
    return decoder_.decode_rgb(encoded, header, workspace);
  } catch (const ImageDecodeError& error) {
    throw BenchmarkImageError(error.what());
  }
}

std::pair<std::uint32_t, std::uint32_t> BenchmarkImageValidator::read_header(
    const std::span<const std::uint8_t> encoded, const std::uint32_t expected_width,
    const std::uint32_t expected_height) {
  try {
    header_ = decoder_.read_header(encoded, expected_width, expected_height);
    return {header_.width, header_.height};
  } catch (const BenchmarkImageError& error) {
    throw InvalidImageError(error.what());
  }
}

void BenchmarkImageValidator::validate_decodable(const std::span<const std::uint8_t> encoded,
                                                 const std::uint32_t expected_width,
                                                 const std::uint32_t expected_height) {
  try {
    const BenchmarkImageHeader header =
        decoder_.read_header(encoded, expected_width, expected_height);
    if (!workspace_)
      workspace_ = std::make_unique<mmltk::common::system::NumaMemory>(
          mmltk::common::system::NumaTopology::Capture().permitted_nodes.front(),
          mmltk::common::system::NumaMemory::Lock::Pages);
    workspace_->ensure_bytes(BenchmarkImageDecoder::plan(header).bytes());
    (void)decoder_.decode_rgb(
        encoded, header,
        {static_cast<std::byte*>(workspace_->data()), workspace_->capacity_bytes()});
  } catch (const BenchmarkImageError& error) {
    throw InvalidImageError(std::string("cannot fully decode benchmark image: ") + error.what());
  }
}

void BenchmarkImageValidator::validate_decodable_file(const std::filesystem::path& path,
                                                      const std::uint32_t expected_width,
                                                      const std::uint32_t expected_height) {
  const auto file = common::io::FileHandle::open_readonly(path.native());
  const auto bytes = file.size();
  if (bytes == 0)
    throw InvalidImageError("cached benchmark image is empty");
  common::io::MappedByteRegion mapping;
  mapping.map_private_readonly(file.get(), bytes, "cannot map cached benchmark image",
                               path.native());
  validate_decodable({static_cast<const std::uint8_t*>(mapping.address()), bytes}, expected_width,
                     expected_height);
}
}  // namespace mmltk::backend::data::benchmark_internal
