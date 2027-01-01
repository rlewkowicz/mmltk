#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace mmltk::backend::data {
/// Test for the PNG byte signature without consuming input.
[[nodiscard]] bool has_png_image_signature(std::span<const std::uint8_t>) noexcept;
/// Identify the admitted encoding and decoder route for an image.
enum class ImageEncoding : std::uint8_t {
  /// Decode a JPEG with the reusable TurboJPEG handle.
  Jpeg,
  /// Process a PNG identified by its signature through the STB path.
  Png,
  /// Use general STB decoding for the admitted image.
  Stb
};
/// Choose how encoded input is classified before decoding. The PNG-or-TurboJPEG policy dispatches
/// PNG signatures to stb and other bytes to TurboJPEG.
enum class ImageCodecSelection : std::uint8_t {
  /// Inspect and decode the supported input with STB.
  Stb,
  /// Use STB for a PNG signature and TurboJPEG for other input.
  PngOrTurboJpeg
};
/// Choose the color convention for four-component JPEG samples.
enum class JpegCmykInterpretation : std::uint8_t {
  /// Treat YCCK and Adobe-marked CMYK as inverted using header evidence.
  FromHeader,
  /// Force the inverted component convention for CMYK conversion.
  Inverted
};

/// Record the checked dimensions and codec facts that must accompany encoded bytes into decoding.
struct ImageHeader {
  /// Give the admitted source width in pixels.
  std::uint32_t width = 0;
  /// Give the admitted source height in pixels.
  std::uint32_t height = 0;
  /// Preserve the JPEG color space for choosing the conversion path.
  int colorspace = 0;
  /// Indicate whether conversion should interpret inverted CMYK components.
  bool inverted_cmyk = false;
  /// Remember the selected decoding route for this input.
  ImageEncoding encoding = ImageEncoding::Jpeg;
  /// Carry the codec-specific byte requirement determined during inspection.
  std::size_t decoder_bytes = 0;
  /// Return the checked size of the actual three-channel RGB result in bytes.
  [[nodiscard]] std::size_t rgb_bytes() const;
  /// Compare dimensions, color interpretation, encoding and workspace facts.
  bool operator==(const ImageHeader&) const = default;
};

/// Separate caller-supplied storage from codec-managed memory costs.
struct ImageDecodePlan {
  /// Reserve a separate packed RGB result for JPEG decoding.
  std::size_t output_bytes = 0;
  /// Reserve intermediate four-component pixels when color conversion requires them.
  std::size_t cmyk_bytes = 0;
  /// Reserve the STB workspace including its returned RGB pixels.
  std::size_t stb_bytes = 0;
  /// Budget library-managed allocations outside the supplied byte range. TurboJPEG needs four
  /// padded coefficient planes plus row and control storage outside the RGB or CMYK arena.
  std::size_t opaque_bytes = 0;
  /// Sum only the required caller-provided workspace with overflow checking.
  [[nodiscard]] std::size_t bytes() const;
};

/// Signal a rejected image or a failed codec operation.
class ImageDecodeError : public std::runtime_error {
public:
  /// Keep the underlying reason for the decode failure.
  using std::runtime_error::runtime_error;
};

/// Inspect and decode images using reusable per-owner codec state.
class ImageDecoder final {
public:
  /// Start without a TurboJPEG handle and allocate it on first use.
  ImageDecoder() noexcept = default;
  /// Destroy the codec handle if it was acquired.
  ~ImageDecoder();
  /// Prevent sharing a mutable decoder handle by copying.
  ImageDecoder(const ImageDecoder&) = delete;
  /// Prevent overwriting an owned codec handle through copy assignment.
  ImageDecoder& operator=(const ImageDecoder&) = delete;
  /// Read the header with the selected codec and color convention and check supplied nonzero
  /// expected dimensions.
  [[nodiscard]] ImageHeader read_header(
      std::span<const std::uint8_t> encoded, ImageCodecSelection codec,
      JpegCmykInterpretation cmyk = JpegCmykInterpretation::FromHeader,
      std::uint32_t expected_width = 0, std::uint32_t expected_height = 0);
  /// Calculate RGB, intermediate and library storage from the admitted header.
  [[nodiscard]] static ImageDecodePlan plan(const ImageHeader&);
  /// Decode the encoded image matching the supplied header and return pixels borrowed from the
  /// caller's workspace.
  [[nodiscard]] std::span<const std::uint8_t> decode_rgb(std::span<const std::uint8_t> encoded,
                                                         const ImageHeader&,
                                                         std::span<std::byte> workspace);
  /// Decode a camera JPEG into an exact-size packed BGR buffer, returning false on invalid
  /// geometry, CMYK, YCCK or codec rejection. Discard the output on failure.
  [[nodiscard]] bool decode_jpeg_bgr(std::span<const std::uint8_t> encoded, std::uint32_t width,
                                     std::uint32_t height, std::span<std::uint8_t> pixels);

private:
  /// Initialize the reusable JPEG decompressor if necessary or report failure.
  void ensure_jpeg_handle();
  /// Own the opaque JPEG decoder across successive frames.
  void* handle_ = nullptr;
};
}  // namespace mmltk::backend::data
