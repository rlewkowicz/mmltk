#include "checked_png.h"
#include <stb_image_write.h>
#include <cerrno>
#include <algorithm>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>

namespace mmltk::common::io {
namespace {
/// Close an owned output stream automatically if validation or encoding unwinds.
using FileStream =
    std::unique_ptr<std::FILE, decltype([](std::FILE* file) noexcept { std::fclose(file); })>;

/// Carry the stream and its first write error across the encoder's nonthrowing callback boundary.
struct PngSink final {
  /// Borrow the open binary output stream until the encoder returns.
  std::FILE* file;
  /// First write failure as an errno value, with zero indicating no error so far.
  int error = 0;

  /// Append positive byte counts, recording a short write as EIO when no system error is available
  /// and ignoring later chunks after failure.
  static void Write(void* context, void* bytes, int count) noexcept {
    auto& sink = *static_cast<PngSink*>(context);
    if (sink.error != 0 || count <= 0)
      return;
    errno = 0;
    const auto written = std::fwrite(bytes, 1U, static_cast<std::size_t>(count), sink.file);
    if (written != static_cast<std::size_t>(count) || std::ferror(sink.file))
      sink.error = errno != 0 ? errno : EIO;
  }
};

/// Throw a system error identifying the failed I/O operation and destination path.
[[noreturn]] void png_io_failure(const char* operation, const char* path, int error) {
  throw std::system_error(error, std::generic_category(),
                          std::string(operation) + " rendered PNG: " + path);
}
}  // namespace

void validate_png_extent(std::size_t width, std::size_t height, std::size_t channels,
                         std::size_t stride, const char* path) {
  constexpr auto limit = static_cast<std::size_t>(std::numeric_limits<int>::max());
  const auto invalid = [&] {
    throw std::invalid_argument(std::string("unsupported rendered PNG extent: ") + path);
  };
  if (width == 0 || height == 0 || channels == 0 || channels > 4 || width > limit / channels ||
      height > limit)
    invalid();
  const auto row = width * channels;
  if (stride == 0)
    stride = row;
  // stb accumulates absolute signed-byte filter scores in int and addresses
  // rows with signed stride * row_index. Bound both before any allocation.
  if (row > limit / 128U || stride < row || stride > limit || height > limit / stride ||
      height > limit / (row + 1U))
    invalid();
  const auto filtered = (row + 1U) * height;
  // Bundled fixed Huffman deflate emits at most nine bits per input byte
  // (match codes cost less), plus framing/padding. Reserve PNG's 57 bytes and
  // leave half the signed range for stb's doubling stretchy-buffer capacity.
  const auto compressed_bound = filtered + (filtered + 7U) / 8U + 64U;
  if (compressed_bound + 57U > (limit - 1U) / 2U)
    invalid();
}

std::size_t png_encode_workspace_bytes(std::uint32_t width, std::uint32_t height,
                                       unsigned channels) {
  validate_png_extent(width, height, channels, 0, "PNG workspace");
  // The checked stb implementation holds a filtered image, a filter row, growing
  // deflate output (including old and new allocations), and the assembled PNG.
  const auto filtered = (std::size_t(width) * channels + 1) * height;
  constexpr std::size_t buckets = 16384;
  const auto quality = static_cast<std::size_t>(std::max(5, stbi_write_png_compression_level));
  // Each of stb's hash buckets keeps at most 2*quality pointers. Its growing
  // arrays can double, including a transient old allocation at replacement.
  const auto pointers = std::min(filtered, buckets * 2 * quality);
  return filtered * 8 + 6 * pointers * sizeof(void*) + buckets * 64 + 65536;
}

int write_png_stream(std::FILE* stream, const char* path, int width, int height, int channels,
                     const void* pixels, int stride) {
  // Own the stream immediately, including exceptional encoder exit. The callback
  // cannot throw through stb: report only after it has released encoded storage.
  FileStream file(stream);
  validate_png_extent(width, height, channels, stride, path);
  PngSink sink{file.get()};
  const int encoded =
      stbi_write_png_to_func(&PngSink::Write, &sink, width, height, channels, pixels, stride);
  const char* failed_operation = "write";
  int error = sink.error;
  if (error == 0) {
    errno = 0;
    if (std::fflush(file.get()) != 0) {
      error = errno != 0 ? errno : EIO;
      failed_operation = "flush";
    }
  }
  errno = 0;
  const int closed = std::fclose(file.release());
  if (closed != 0 && error == 0) {
    error = errno != 0 ? errno : EIO;
    failed_operation = "close";
  }
  if (error != 0)
    png_io_failure(failed_operation, path, error);
  if (encoded == 0)
    throw std::runtime_error(std::string("failed to encode rendered PNG: ") + path);
  return encoded;
}

int write_png_file(const char* path, int width, int height, int channels, const void* pixels,
                   int stride) {
  validate_png_extent(width, height, channels, stride, path);
  auto* file = std::fopen(path, "wb");
  if (!file)
    png_io_failure("open", path, errno);
  return write_png_stream(file, path, width, height, channels, pixels, stride);
}
}  // namespace mmltk::common::io
