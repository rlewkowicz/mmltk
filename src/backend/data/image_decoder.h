#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
namespace mmltk::backend::data {
[[nodiscard]] bool has_png_image_signature(std::span<const std::uint8_t>) noexcept;
enum class ImageEncoding : std::uint8_t { Jpeg, Png, Stb };
// PngOrTurboJpeg uses STB for the PNG signature and TurboJPEG otherwise.
enum class ImageCodecSelection : std::uint8_t { Stb, PngOrTurboJpeg };
// For four-component JPEG, FromHeader treats YCCK and Adobe CMYK as inverted.
enum class JpegCmykInterpretation : std::uint8_t { FromHeader, Inverted };
struct ImageHeader {
 std::uint32_t width = 0, height = 0;
 int colorspace = 0;
 bool inverted_cmyk = false;
 ImageEncoding encoding = ImageEncoding::Jpeg;
 std::size_t decoder_bytes = 0;
 // Actual decoded RGB extent, independent of the codec's supplied workspace.
 [[nodiscard]] std::size_t rgb_bytes() const;
 bool operator==(const ImageHeader&) const = default;
};
struct ImageDecodePlan {
 std::size_t output_bytes = 0, cmyk_bytes = 0, stb_bytes = 0, opaque_bytes = 0;
 // Caller-supplied workspace extent. opaque_bytes separately budgets codec-managed memory.
 [[nodiscard]] std::size_t bytes() const;
};
class ImageDecodeError : public std::runtime_error {
public:
 using std::runtime_error::runtime_error;
};
class ImageDecoder final {
public:
 // TurboJPEG operations acquire and reuse the handle on first use.
 ImageDecoder() noexcept = default;
 ~ImageDecoder();
 ImageDecoder(const ImageDecoder&) = delete;
 ImageDecoder& operator=(const ImageDecoder&) = delete;
 [[nodiscard]] ImageHeader read_header(std::span<const std::uint8_t> encoded, ImageCodecSelection codec, JpegCmykInterpretation cmyk = JpegCmykInterpretation::FromHeader,
  std::uint32_t expected_width = 0, std::uint32_t expected_height = 0);
 [[nodiscard]] static ImageDecodePlan plan(const ImageHeader&);
 // The returned RGB pixels borrow workspace. Supply the header admitted for encoded.
 [[nodiscard]] std::span<const std::uint8_t> decode_rgb(std::span<const std::uint8_t> encoded, const ImageHeader&, std::span<std::byte> workspace);
 // Decode one complete camera JPEG directly into its tightly packed BGR
 // destination. A rejected frame must never expose partially written pixels.
 [[nodiscard]] bool decode_jpeg_bgr(std::span<const std::uint8_t> encoded, std::uint32_t width, std::uint32_t height, std::span<std::uint8_t> pixels);

private:
 void ensure_jpeg_handle();
 void* handle_ = nullptr;
};
}  // namespace mmltk::backend::data
