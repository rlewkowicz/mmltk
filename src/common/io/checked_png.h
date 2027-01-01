#pragma once
#include <cstdio>
#include <cstdint>
#include <cstddef>

namespace mmltk::common::io {
/// Reject empty images, channel counts outside one through four, short rows and unsafe encoder
/// arithmetic. A zero byte stride selects tightly packed rows.
void validate_png_extent(std::size_t width, std::size_t height, std::size_t channels,
                         std::size_t stride, const char* path);
/// Estimate peak encoder scratch bytes for a tightly packed image at the current compression
/// setting, rejecting unsupported extents.
[[nodiscard]] std::size_t png_encode_workspace_bytes(std::uint32_t width, std::uint32_t height,
                                                     unsigned channels);
/// Take ownership of the stream even on failure. Return the nonzero encoder result after close or
/// throw on validation, encoding or I/O failure.
int write_png_stream(std::FILE*, const char* path, int width, int height, int channels,
                     const void* pixels, int stride);
/// Validate the extent before opening the path for truncation, then write and close the PNG or
/// throw. A failed write may leave a partial file.
int write_png_file(const char* path, int width, int height, int channels, const void* pixels,
                   int stride);
}  // namespace mmltk::common::io
