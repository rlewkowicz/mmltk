#include "image_decoder.h"
#include "common/math/checked_arithmetic.h"
#include <stb_image.h>
#include <turbojpeg.h>
#include "pch_std.h"

namespace mmltk::backend::data {
/// Check image dimensions before narrowing to codec and layout field widths.
using mmltk::common::math::checked_cast;

[[nodiscard]] bool has_png_image_signature(const std::span<const std::uint8_t> encoded) noexcept {
  constexpr std::array<std::uint8_t, 8> signature{0x89U, 'P', 'N', 'G', 0x0DU, 0x0AU, 0x1AU, 0x0AU};
  return encoded.size() >= signature.size() &&
         std::ranges::equal(encoded.first(signature.size()), signature);
}

namespace {
/// Convert PNG decoder failures into image decoding diagnostics.
[[noreturn]] void png_error(const std::string_view action) {
  const char* reason = stbi_failure_reason();
  throw ImageDecodeError(std::string(action) + ": " + (reason ? reason : "PNG decoding failed"));
}

/// Compute decoded pixel storage with dimension and product bounds checks.
[[nodiscard]] std::size_t checked_pixel_bytes(const ImageHeader& header,
                                              const std::uint32_t channels) {
  if (!header.width || !header.height)
    throw ImageDecodeError("image workspace has no admitted dimensions");
  const std::uint64_t pixels = static_cast<std::uint64_t>(header.width) * header.height;
  if (pixels > std::numeric_limits<std::size_t>::max() / channels) {
    throw ImageDecodeError("benchmark image decoded buffer size overflow");
  }
  return static_cast<std::size_t>(pixels * channels);
}

/// Inspect JPEG metadata for the Adobe marker used to interpret four-channel color.
[[nodiscard]] bool has_adobe_app14(const std::span<const std::uint8_t> encoded) noexcept {
  if (encoded.size() < 4U || encoded[0] != 0xFFU || encoded[1] != 0xD8U) {
    return false;
  }
  std::size_t offset = 2U;
  while (offset < encoded.size()) {
    while (offset < encoded.size() && encoded[offset] == 0xFFU) {
      ++offset;
    }
    if (offset >= encoded.size()) {
      return false;
    }
    const std::uint8_t marker = encoded[offset++];
    if (marker == 0xDAU || marker == 0xD9U) {
      return false;
    }
    if (marker == 0x00U || marker == 0x01U || (marker >= 0xD0U && marker <= 0xD7U)) {
      continue;
    }
    if (offset + 2U > encoded.size()) {
      return false;
    }
    const std::size_t segment_bytes =
        (static_cast<std::size_t>(encoded[offset]) << 8U) | encoded[offset + 1U];
    if (segment_bytes < 2U || segment_bytes > encoded.size() - offset) {
      return false;
    }
    const std::size_t payload = offset + 2U;
    if (marker == 0xEEU && segment_bytes >= 14U &&
        std::equal(encoded.begin() + static_cast<std::ptrdiff_t>(payload),
                   encoded.begin() + static_cast<std::ptrdiff_t>(payload + 5U), "Adobe")) {
      return true;
    }
    offset += segment_bytes;
  }
  return false;
}

/// Convert four-component JPEG samples to RGB using the selected inversion convention.
void convert_cmyk_to_rgb(const std::span<const std::uint8_t> cmyk, const bool inverted,
                         const std::span<std::uint8_t> rgb) noexcept {
  const std::size_t pixels = rgb.size() / 3U;
  if (inverted) {
    for (std::size_t pixel = 0U; pixel < pixels; ++pixel) {
      // CLEANUP-IGNORE: The two offsets express source and destination pixel layout; the surrounding inverted and ordinary CMYK conversion arithmetic is different.
      const std::size_t source = pixel * 4U;
      const std::size_t destination = pixel * 3U;
      const std::uint32_t key = cmyk[source + 3U];
      rgb[destination] =
          static_cast<std::uint8_t>((static_cast<std::uint32_t>(cmyk[source]) * key + 127U) / 255U);
      rgb[destination + 1U] = static_cast<std::uint8_t>(
          (static_cast<std::uint32_t>(cmyk[source + 1U]) * key + 127U) / 255U);
      rgb[destination + 2U] = static_cast<std::uint8_t>(
          (static_cast<std::uint32_t>(cmyk[source + 2U]) * key + 127U) / 255U);
    }
    return;
  }
  for (std::size_t pixel = 0U; pixel < pixels; ++pixel) {
    // CLEANUP-IGNORE: The two offsets express source and destination pixel layout; the surrounding inverted and ordinary CMYK conversion arithmetic is different.
    const std::size_t source = pixel * 4U;
    const std::size_t destination = pixel * 3U;
    const std::uint32_t key = 255U - cmyk[source + 3U];
    rgb[destination] = static_cast<std::uint8_t>(((255U - cmyk[source]) * key + 127U) / 255U);
    rgb[destination + 1U] =
        static_cast<std::uint8_t>(((255U - cmyk[source + 1U]) * key + 127U) / 255U);
    rgb[destination + 2U] =
        static_cast<std::uint8_t>(((255U - cmyk[source + 2U]) * key + 127U) / 255U);
  }
}
}  // namespace

std::size_t ImageHeader::rgb_bytes() const {
  return checked_pixel_bytes(*this, 3);
}

void ImageDecoder::ensure_jpeg_handle() {
  if (handle_)
    return;
  handle_ = tjInitDecompress();
  if (!handle_)
    throw ImageDecodeError("cannot initialize benchmark TurboJPEG decoder");
}

ImageDecoder::~ImageDecoder() {
  if (handle_)
    (void)tjDestroy(handle_);
}

bool ImageDecoder::decode_jpeg_bgr(std::span<const std::uint8_t> encoded, std::uint32_t width,
                                   std::uint32_t height, std::span<std::uint8_t> pixels) {
  if (encoded.size() < 4 || encoded[0] != 0xff || encoded[1] != 0xd8 || !width || !height)
    return false;
  ensure_jpeg_handle();
  try {
    const auto header = read_header(encoded, ImageCodecSelection::PngOrTurboJpeg,
                                    JpegCmykInterpretation::FromHeader, width, height);
    if (header.encoding != ImageEncoding::Jpeg || header.colorspace == TJCS_CMYK ||
        header.colorspace == TJCS_YCCK || header.rgb_bytes() != pixels.size())
      return false;
    if (tjDecompress2(handle_, encoded.data(), encoded.size(), pixels.data(),
                      static_cast<int>(width), 0, static_cast<int>(height), TJPF_BGR,
                      TJFLAG_STOPONWARNING) == 0)
      return true;
  } catch (const ImageDecodeError&) {
    // A damaged header invalidates this frame just like a failed scan.
  }
  // STOPONWARNING can abort an incomplete scan with the decoder still in
  // progress. Never carry that state into the next independent camera frame.
  (void)tjDestroy(handle_);
  handle_ = nullptr;
  return false;
}

ImageHeader ImageDecoder::read_header(const std::span<const std::uint8_t> encoded,
                                      const ImageCodecSelection codec,
                                      const JpegCmykInterpretation cmyk,
                                      const std::uint32_t expected_width,
                                      const std::uint32_t expected_height) {
  if (encoded.empty()) {
    throw ImageDecodeError("benchmark image is empty");
  }
  int width = 0;
  int height = 0;
  int subsampling = 0;
  int colorspace = 0;
  const auto encoding = codec == ImageCodecSelection::Stb  ? ImageEncoding::Stb
                        : has_png_image_signature(encoded) ? ImageEncoding::Png
                                                           : ImageEncoding::Jpeg;
  if (encoding != ImageEncoding::Jpeg) {
    if (encoded.size() > INT_MAX) {
      throw ImageDecodeError("benchmark PNG size overflow");
    }
    int channels = 0;
    if (!stbi_info_from_memory(encoded.data(), static_cast<int>(encoded.size()), &width, &height,
                               &channels) ||
        width <= 0 || height <= 0)
      png_error("cannot read benchmark PNG header");
  } else {
    if (encoded.size() > std::numeric_limits<unsigned long>::max()) {
      throw ImageDecodeError("benchmark JPEG size overflow");
    }
    ensure_jpeg_handle();
    if (tjDecompressHeader3(handle_, encoded.data(), static_cast<unsigned long>(encoded.size()),
                            &width, &height, &subsampling, &colorspace) < 0 ||
        width <= 0 || height <= 0) {
      throw ImageDecodeError(std::string("cannot read benchmark JPEG header: ") +
                             tjGetErrorStr2(handle_));
    }
  }
  const std::uint32_t actual_width =
      checked_cast<std::uint32_t>(width, "benchmark image width overflow");
  const std::uint32_t actual_height =
      checked_cast<std::uint32_t>(height, "benchmark image height overflow");
  if ((expected_width != 0U && actual_width != expected_width) ||
      (expected_height != 0U && actual_height != expected_height)) {
    throw ImageDecodeError("benchmark image dimensions do not match annotations");
  }
  // STB inspection and planning share bounded local codec controls. A valid
  // header whose decode plan cannot be represented is a resource failure.
  const auto decoder_bytes =
      encoding == ImageEncoding::Jpeg
          ? 0
          : stbi_workspace_required(encoded.data(), static_cast<int>(encoded.size()), 3);
  if (encoding != ImageEncoding::Jpeg && !decoder_bytes)
    throw std::length_error("image decoder workspace size overflow");
  const bool inverted_cmyk =
      encoding == ImageEncoding::Jpeg &&
      (colorspace == TJCS_YCCK ||
       (colorspace == TJCS_CMYK &&
        (cmyk == JpegCmykInterpretation::Inverted || has_adobe_app14(encoded))));
  return {actual_width, actual_height, colorspace, inverted_cmyk, encoding, decoder_bytes};
}

std::size_t ImageDecodePlan::bytes() const {
  /// Check cumulative byte requirements for the caller's decode workspace.
  using mmltk::common::math::checked_add;
  return checked_add(checked_add(output_bytes, cmyk_bytes, "image workspace overflow"), stb_bytes,
                     "image workspace overflow");
}

ImageDecodePlan ImageDecoder::plan(const ImageHeader& header) {
  const auto rgb_bytes = header.rgb_bytes();
  if (header.encoding != ImageEncoding::Jpeg) {
    if (!header.decoder_bytes)
      throw ImageDecodeError("image decoder has no checked workspace plan");
    return {.stb_bytes = header.decoder_bytes};
  }
  /// Reject overflow while combining codec-specific working storage.
  using mmltk::common::math::checked_add;
  /// Check dimension products when budgeting a planned decoder allocation.
  using mmltk::common::math::checked_multiply;
  const auto width = (std::size_t(header.width) + 31) / 32 * 32;
  const auto height = (std::size_t(header.height) + 31) / 32 * 32;
  const auto coefficients =
      checked_multiply(checked_multiply(width, height, "JPEG coefficients overflow"),
                       4 * sizeof(short), "JPEG coefficients overflow");
  return {rgb_bytes,
          header.colorspace == TJCS_CMYK || header.colorspace == TJCS_YCCK
              ? checked_pixel_bytes(header, 4)
              : 0,
          0,
          checked_add(coefficients,
                      checked_add(checked_multiply(width, 16, "JPEG rows overflow"),
                                  std::size_t{65536}, "JPEG controls overflow"),
                      "JPEG workspace overflow")};
}

std::span<const std::uint8_t> ImageDecoder::decode_rgb(std::span<const std::uint8_t> encoded,
                                                       const ImageHeader& header,
                                                       std::span<std::byte> workspace) {
  const auto required = plan(header);
  if (workspace.size() < required.bytes())
    throw std::length_error("image decode exceeds supplied workspace");
  if (header.encoding != ImageEncoding::Jpeg) {
    if (encoded.size() > INT_MAX)
      throw ImageDecodeError("benchmark PNG size overflow");
    int width = 0, height = 0, channels = 0;
    auto* pixels = stbi_load_from_memory_workspace(encoded.data(), static_cast<int>(encoded.size()),
                                                   &width, &height, &channels, 3, workspace.data(),
                                                   required.stb_bytes);
    if (!pixels) {
      const auto* reason = stbi_failure_reason();
      if (reason && std::string_view(reason) == "workspace capacity")
        throw std::length_error("supplied decoder workspace exhausted");
      png_error("cannot decode benchmark PNG");
    }
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(width) != header.width ||
        static_cast<std::uint32_t>(height) != header.height)
      throw ImageDecodeError("decoded benchmark PNG dimensions do not match its header");
    return {pixels, header.rgb_bytes()};
  }
  if (encoded.size() > std::numeric_limits<unsigned long>::max())
    throw ImageDecodeError("benchmark JPEG size overflow");
  auto rgb = std::span(reinterpret_cast<std::uint8_t*>(workspace.data()), required.output_bytes);
  const auto bytes = static_cast<unsigned long>(encoded.size());
  const auto width = checked_cast<int>(header.width, "benchmark JPEG width overflow"),
             height = checked_cast<int>(header.height, "benchmark JPEG height overflow");
  ensure_jpeg_handle();
  if (!required.cmyk_bytes) {
    if (tjDecompress2(handle_, encoded.data(), bytes, rgb.data(), width, 0, height, TJPF_RGB, 0) <
        0)
      throw ImageDecodeError(std::string("cannot decode benchmark JPEG: ") +
                             tjGetErrorStr2(handle_));
  } else {
    auto cmyk = std::span(reinterpret_cast<std::uint8_t*>(workspace.data()) + required.output_bytes,
                          required.cmyk_bytes);
    if (tjDecompress2(handle_, encoded.data(), bytes, cmyk.data(), width, 0, height, TJPF_CMYK, 0) <
        0)
      throw ImageDecodeError(std::string("cannot decode benchmark CMYK JPEG: ") +
                             tjGetErrorStr2(handle_));
    convert_cmyk_to_rgb(cmyk, header.inverted_cmyk, rgb);
  }
  return rgb;
}
}  // namespace mmltk::backend::data
