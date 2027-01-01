#pragma once  // backend.data private implementation boundary
#include "image_decoder.h"
#include "common/system/numa_memory.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <utility>
#include <span>
#include <stdexcept>

namespace mmltk::backend::data::benchmark_internal {
/// Identifies the codec selected from encoded benchmark input.
using BenchmarkImageEncoding = ImageEncoding;
/// Carries decoded geometry and codec facts needed to plan RGB conversion.
using BenchmarkImageHeader = ImageHeader;
/// Checks JPEG or PNG boundary markers from content independently of the stable JPEG cache suffix.
[[nodiscard]] bool has_complete_image_markers(std::span<const std::uint8_t> encoded) noexcept;

/// Reports a benchmark header or RGB decoder failure to the acquisition owner.
class BenchmarkImageError : public std::runtime_error {
public:
  /// Preserves the decoder's explanation of the rejected input.
  using std::runtime_error::runtime_error;
};

/// Uses content-selected PNG or JPEG decoding with caller-provided RGB workspace.
class BenchmarkImageDecoder {
public:
  /// Creates a decoder without admitting any image data.
  BenchmarkImageDecoder() noexcept = default;
  /// Prevents copying task-local codec state.
  BenchmarkImageDecoder(const BenchmarkImageDecoder&) = delete;
  /// Prevents replacing decoder state by copy assignment.
  BenchmarkImageDecoder& operator=(const BenchmarkImageDecoder&) = delete;
  /// Releases codec resources owned by this decoder.
  ~BenchmarkImageDecoder() = default;
  /// Reads geometry from encoded content and checks any supplied nonzero expected pixel dimensions.
  [[nodiscard]] BenchmarkImageHeader read_header(std::span<const std::uint8_t> encoded,
                                                 std::uint32_t expected_width = 0U,
                                                 std::uint32_t expected_height = 0U);
  /// Decodes using the matching header and returns RGB bytes borrowing the caller's planned
  /// workspace.
  [[nodiscard]] std::span<const std::uint8_t> decode_rgb(std::span<const std::uint8_t>,
                                                         const BenchmarkImageHeader&,
                                                         std::span<std::byte>);

  /// Computes the conversion layout and required workspace bytes for an admitted header.
  [[nodiscard]] static ImageDecodePlan plan(const BenchmarkImageHeader& header) {
    return ImageDecoder::plan(header);
  }

private:
  /// Owns mutable codec state reused for header inspection and RGB conversion.
  ImageDecoder decoder_;
};

/// Identifies an unusable image for rejection or cache repair.
class InvalidImageError : public std::runtime_error {
public:
  /// Carries the validation diagnostic associated with the unusable input.
  using std::runtime_error::runtime_error;
};

/// Associates a source image with optional geometry expectations for validation.
struct ImageDecodeProbe {
  /// Identifies the source record whose encoded image should be checked.
  std::uint64_t image_id = 0U;
  /// Requests a matching horizontal pixel count when nonzero.
  std::uint32_t expected_width = 0U;
  /// Requests a matching vertical pixel count when nonzero.
  std::uint32_t expected_height = 0U;
};

/// Supports header-only admission and full decode checks with reusable locked workspace.
class BenchmarkImageValidator {
public:
  /// Borrows the last header accepted by the explicit header-reading operation.
  [[nodiscard]] const BenchmarkImageHeader& admitted_header() const noexcept { return header_; }

  /// Retains an admitted header and returns pixel width and height or reports invalid input.
  [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> read_header(
      const std::span<const std::uint8_t> encoded, const std::uint32_t expected_width = 0U,
      const std::uint32_t expected_height = 0U);
  /// Performs a full RGB decode with optional dimension checks and reports undecodable images.
  void validate_decodable(const std::span<const std::uint8_t> encoded,
                          const std::uint32_t expected_width = 0U,
                          const std::uint32_t expected_height = 0U);
  /// Maps a nonempty cached file and validates its full decode, propagating file access failures.
  void validate_decodable_file(const std::filesystem::path& path,
                               const std::uint32_t expected_width = 0U,
                               const std::uint32_t expected_height = 0U);

private:
  /// Stores the header from the most recent successful header check.
  BenchmarkImageHeader header_;
  /// Reuses codec state between validation requests.
  BenchmarkImageDecoder decoder_;
  /// Owns lazily allocated page-locked scratch sized for full RGB validation.
  std::unique_ptr<mmltk::common::system::NumaMemory> workspace_;
};
}  // namespace mmltk::backend::data::benchmark_internal
