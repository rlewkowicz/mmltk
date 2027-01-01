// RF-DETR upright preprocessing follows the pinned deployment reader. See NOTICE.
#include "calibration_image.h"
#include "backend/data/image_decoder.h"
#include "backend/media/codec_resources.h"
#include "backend/models/rfdetr/augmentation/gpu_augment_types.h"
#include "common/math/checked_arithmetic.h"
#include "common/types/utf8.h"
extern "C" {
#include <libavutil/pixfmt.h>
}
#include <cstdlib>
#include <webp/demux.h>
#include <unistd.h>
#include <zlib.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mmltk::backend::models::rfdetr::precision {
namespace {
/// Borrows encoded image or metadata bytes during calibration decode.
using Bytes = std::span<const std::uint8_t>;

/// Exposes bytes as text without copying or requiring null termination.
std::string_view view(Bytes bytes) {
  return {reinterpret_cast<const char*>(bytes.data()), bytes.size()};
}

/// Combines up to four caller-provided bytes in the selected order, requiring the entire requested
/// prefix to be present.
std::uint32_t word(Bytes bytes, unsigned count, bool little) {
  std::uint32_t value = 0;
  for (unsigned i = 0; i < count; ++i)
    value = (value << 8) | bytes[little ? count - 1 - i : i];
  return value;
}

/// Looks for TIFF orientation after stripping optional EXIF prefixes.
std::optional<unsigned> exif(Bytes bytes) {
  while (view(bytes).starts_with(std::string_view("Exif\0\0", 6)))
    bytes = bytes.subspan(6);
  if (bytes.empty())
    return {};
  if (bytes.size() < 8)
    return 1;
  const bool little = view(bytes).starts_with("II");
  if ((!little && !view(bytes).starts_with("MM")) || word(bytes.subspan(2), 2, little) != 42)
    return 1;
  const auto offset = word(bytes.subspan(4), 4, little);
  if (offset > bytes.size() - 2)
    return {};
  bytes = bytes.subspan(offset);
  const auto count = word(bytes, 2, little);
  bytes = bytes.subspan(2);
  for (unsigned i = 0; i < count && bytes.size() >= 12; ++i, bytes = bytes.subspan(12))
    if (word(bytes, 2, little) == 0x112 && word(bytes.subspan(4), 4, little) == 1) {
      const auto type = word(bytes.subspan(2), 2, little);
      if (type == 3)
        return word(bytes.subspan(8), 2, little);
      if (type == 4)
        return word(bytes.subspan(8), 4, little);
      return 1;
    }
  return {};
}

/// Recognizes a one-digit TIFF orientation in XMP attribute or element form.
std::optional<unsigned> xmp(std::string_view text) {
  constexpr std::string_view tag = "tiff:Orientation";
  while (true) {
    const auto start = text.find(tag);
    if (start == text.npos)
      return {};
    text.remove_prefix(start + tag.size());
    const auto prefix = text.starts_with("=\"") ? 2U : text.starts_with('>') ? 1U : 0U;
    if (prefix && text.size() > prefix && text[prefix] >= '0' && text[prefix] <= '9')
      return text[prefix] - '0';
  }
}

/// Tracks competing orientation sources across PNG chunk boundaries.
struct PngOrientation {
  /// Orientation from an opening EXIF chunk.
  std::optional<unsigned> opening_exif;
  /// Orientation decoded from a raw EXIF text profile.
  std::optional<unsigned> raw_exif;
  /// Orientation found in the primary XML packet.
  std::optional<unsigned> opening_xmp;
  /// Orientation candidate when primary XML is absent.
  std::optional<unsigned> fallback_xmp;
  /// Late EXIF candidate considered only without an opening EXIF chunk.
  std::optional<unsigned> trailing_exif;
  /// Distinguishes a present opening EXIF chunk from missing metadata.
  bool has_opening_exif = false;
  /// Controls whether the primary XML packet takes precedence over fallback XMP.
  bool has_xml = false;

  /// Prefers opening EXIF or its raw fallback over XMP, then tries eligible trailing EXIF before
  /// assuming upright pixels.
  unsigned turn() const {
    auto opened = has_opening_exif ? opening_exif : raw_exif;
    if (opened)
      return *opened;
    const auto xmp = has_xml ? opening_xmp : fallback_xmp;
    if (xmp)
      return *xmp;
    return has_opening_exif ? 1 : trailing_exif.value_or(1);
  }
};

/// Extracts supported EXIF and XMP payloads from PNG text chunks, including compressed forms.
void png_text(std::string_view kind, Bytes bytes, PngOrientation& result) {
  const auto separator = view(bytes).find('\0');
  if (separator == std::string_view::npos)
    return;
  const auto key = view(bytes.first(separator));
  if (key != "XML:com.adobe.xmp" && key != "xmp" && key != "exif" && key != "Raw profile type exif")
    return;
  bytes = bytes.subspan(separator + 1);
  bool compressed = kind == "zTXt";
  bool valid_text = true;
  if (compressed) {
    if (bytes.empty() || bytes.front() != 0)
      return;
    bytes = bytes.subspan(1);
  } else if (kind == "iTXt") {
    if (bytes.size() < 2 || (bytes[0] != 0 && bytes[1] != 0))
      return;
    compressed = bytes[0] != 0;
    bytes = bytes.subspan(2);
    for (int i = 0; i < 2; ++i) {
      auto end = view(bytes).find('\0');
      if (end == std::string_view::npos)
        return;
      valid_text &= common::types::valid_utf8(view(bytes.first(end)));
      bytes = bytes.subspan(end + 1);
    }
  }
  std::vector<std::uint8_t> inflated;
  if (compressed) {
    uLongf size = 1U << 20;  // Pillow's decompressed text chunk bound.
    inflated.resize(size);
    if (uncompress(inflated.data(), &size, bytes.data(), bytes.size()) != Z_OK)
      return;
    bytes = Bytes(inflated).first(size);
  }
  if (kind == "iTXt") {
    if (key == "XML:com.adobe.xmp")
      result.fallback_xmp = xmp(view(bytes));
    if (!valid_text || !common::types::valid_utf8(view(bytes)))
      return;
  }
  if (key == "XML:com.adobe.xmp") {
    result.has_xml = !bytes.empty();
    result.opening_xmp = xmp(view(bytes));
    return;
  }
  if (key == "xmp") {
    // Pillow applies its bytes pattern to the fallback key. A nonempty text
    // value in that slot raises, which the upstream opening reader treats as upright.
    result.fallback_xmp = bytes.empty() ? std::optional<unsigned>{} : 1U;
    return;
  }
  if (key == "exif") {
    result.has_opening_exif = true;
    result.opening_exif = kind == "tEXt"  ? exif(bytes)
                          : bytes.empty() ? std::optional<unsigned>{}
                                          : 1U;
    return;
  }
  result.raw_exif = 1;  // An invalid hex EXIF profile raises during Pillow's opening metadata read.
  // ImageMagick's raw profile starts with an empty line, type, length, then hex.
  for (int i = 0; i < 3; ++i) {
    const auto end = view(bytes).find('\n');
    if (end == std::string_view::npos) {
      result.raw_exif.reset();
      return;
    }
    bytes = bytes.subspan(end + 1);
  }
  std::vector<std::uint8_t> profile;
  int high = -1;
  for (auto c : bytes) {
    if (c == '\n')
      continue;  // removed by Pillow's split/join before fromhex()
    if (c == '\r' || c == ' ' || c == '\t' || c == '\f' || c == '\v') {
      if (high >= 0)
        return;
      continue;
    }
    const int digit = c >= '0' && c <= '9'                 ? c - '0'
                      : (c | 32) >= 'a' && (c | 32) <= 'f' ? (c | 32) - 'a' + 10
                                                           : -1;
    if (digit < 0)
      return;
    if (high < 0)
      high = digit;
    else {
      profile.push_back(static_cast<std::uint8_t>(high * 16 + digit));
      high = -1;
    }
  }
  if (high < 0)
    result.raw_exif = exif(profile);
}

/// Reads container-specific orientation metadata before converting pixels to upright coordinates.
unsigned orientation(Bytes bytes) {
  std::optional<unsigned> block, text;
  if (data::has_png_image_signature(bytes)) {
    bytes = bytes.subspan(8);
    bool data_started = false, first_frame = false, animated = false;
    unsigned frames = 0;
    PngOrientation metadata;
    while (bytes.size() >= 12) {
      const auto length = word(bytes, 4, false);
      if (length > bytes.size() - 12)
        break;
      const auto kind = view(bytes.subspan(4, 4));
      if (kind == "IEND")
        break;
      auto payload = bytes.subspan(8, length);
      if (kind == "fcTL" && !data_started)
        first_frame = true;
      if (kind == "acTL" && length == 8)
        frames = word(payload, 4, false);
      if (kind == "IDAT") {
        data_started = true;
        animated = frames > 1 || (frames == 1 && !first_frame);
      }
      if (kind == "eXIf") {
        if (!data_started) {
          metadata.has_opening_exif = true;
          metadata.opening_exif = exif(payload);
        } else if (!animated && !metadata.trailing_exif)
          metadata.trailing_exif =
              exif(payload.first(std::min<std::size_t>(length, 1U << 20))).value_or(1);
      } else if (!data_started && (kind == "iTXt" || kind == "tEXt" || kind == "zTXt"))
        png_text(kind, payload, metadata);
      bytes = bytes.subspan(12 + static_cast<std::size_t>(length));
    }
    block = metadata.turn();
  } else if (bytes.size() > 12 && view(bytes).starts_with("RIFF") &&
             view(bytes.subspan(8)).starts_with("WEBP")) {
    bytes = bytes.subspan(12);
    while (bytes.size() >= 8) {
      const auto length = word(bytes.subspan(4), 4, true);
      const auto padded = static_cast<std::size_t>(length) + (length & 1);
      if (padded > bytes.size() - 8)
        break;
      if (view(bytes).starts_with("EXIF"))
        block = exif(bytes.subspan(8, length));
      if (view(bytes).starts_with("XMP "))
        text = xmp(view(bytes.subspan(8, length)));
      bytes = bytes.subspan(8 + padded);
    }
  } else if (bytes.size() > 2 && bytes[0] == 255 && bytes[1] == 216) {
    bytes = bytes.subspan(2);
    Bytes first_exif;
    std::vector<std::uint8_t> joined;
    while (bytes.size() >= 4 && bytes[0] == 255) {
      if (bytes[1] == 255) {
        bytes = bytes.subspan(1);
        continue;
      }
      if (bytes[1] == 0xda || bytes[1] == 0xd9)
        break;
      const auto length = word(bytes.subspan(2), 2, false);
      if (length < 2 || length > bytes.size() - 2)
        break;
      if (bytes[1] == 0xe1) {
        auto data = bytes.subspan(4, length - 2);
        if (view(data).starts_with(std::string_view("Exif\0\0", 6))) {
          if (first_exif.empty())
            first_exif = data;
          else {
            if (joined.empty())
              joined.assign(first_exif.begin(), first_exif.end());
            joined.insert(joined.end(), data.begin() + 6, data.end());
          }
        } else {
          constexpr char xmp_prefix[] = "http://ns.adobe.com/xap/1.0/";
          if (view(data).starts_with(std::string_view(xmp_prefix, sizeof(xmp_prefix))))
            text = xmp(view(data.subspan(sizeof(xmp_prefix))));
        }
      }
      bytes = bytes.subspan(2 + length);
    }
    block = exif(joined.empty() ? first_exif : Bytes(joined));
  }
  auto value = block.value_or(text.value_or(1));
  return value >= 1 && value <= 8 ? value : 1;
}

/// Recognizes supported bitmap information header lengths.
bool dib_size(std::uint32_t size) {
  switch (size) {
    case 12:
    case 40:
    case 52:
    case 56:
    case 64:
    case 108:
    case 124:
      return true;
    default:
      return false;
  }
}

/// Borrows a bounded BMP field, rejecting truncated data.
Bytes bitmap_span(Bytes bytes, std::size_t offset, std::size_t count) {
  if (offset > bytes.size() || count > bytes.size() - offset)
    throw std::invalid_argument("truncated calibration BMP");
  return bytes.subspan(offset, count);
}

/// Expands encoded and absolute palette runs while tracking row and flattened output coordinates
/// separately.
void bitmap_rle(Bytes file, std::size_t position, std::size_t width, bool nibble,
                std::span<std::uint8_t> indices) {
  std::size_t written = 0, x = 0;
  auto fill = [&](std::size_t count, std::uint8_t value) {
    count = std::min(count, indices.size() - written);
    std::fill_n(indices.data() + written, count, value);
    written += count;
  };
  while (written < indices.size() && file.size() - position >= 2) {
    const auto run = file[position++], value = file[position++];
    if (run) {
      const auto count = std::min<std::size_t>(run, width - std::min(x, width));
      if (nibble) {
        for (std::size_t i = 0; i < count && written < indices.size(); ++i)
          indices[written++] = (i % 2 ? value : value >> 4) & 15;
      } else
        fill(count, value);
      x += count;
    } else if (value == 0) {
      fill((width - written % width) % width, 0);
      x = 0;
    } else if (value == 1)
      break;
    else if (value == 2) {
      const auto coords = bitmap_span(file, position, 4);
      position += 4;
      // The pinned reader consumes the first pair, then applies the second.
      fill(coords[2] + width * coords[3], 0);
      x = written % width;
    } else {
      const std::size_t count = nibble ? value / 2 : value;
      const auto data = file.subspan(position, std::min(count, file.size() - position));
      for (auto index : data) {
        if (nibble && written < indices.size())
          indices[written++] = index >> 4;
        if (written < indices.size())
          indices[written++] = nibble ? index & 15 : index;
      }
      if (data.size() < count)
        break;
      x += value;
      position += count;
      if (position % 2 && position < file.size())
        ++position;
    }
  }
  if (written != indices.size())
    throw std::invalid_argument("incomplete calibration BMP RLE raster");
}

/// Channel masks describing packed bitmap pixels.
using BitmapMasks = std::array<std::uint32_t, 4>;
/// Red, green and blue masks for ordinary byte-ordered BGR pixels.
constexpr BitmapMasks bgr8{0xff0000, 0xff00, 0xff, 0};

/// Checks a 32-bit bitmap mask layout against supported byte arrangements.
bool supported_bmp32(const BitmapMasks& masks) {
  constexpr std::array allowed{bgr8,
                               BitmapMasks{0xff000000, 0xff0000, 0xff00, 0},
                               BitmapMasks{0xff000000, 0xff00, 0xff, 0},
                               BitmapMasks{0xff000000, 0xff0000, 0xff00, 0xff},
                               BitmapMasks{0xff, 0xff00, 0xff0000, 0xff000000},
                               BitmapMasks{0xff0000, 0xff00, 0xff, 0xff000000},
                               BitmapMasks{0xff000000, 0xff00, 0xff, 0xff0000},
                               BitmapMasks{}};
  return std::ranges::find(allowed, masks) != allowed.end();
}

/// Three-component color for a decoded palette entry.
using BitmapColor = std::array<std::uint8_t, 3>;
/// Indexed lookup storage for bitmap colors.
using BitmapPalette = std::array<BitmapColor, 256>;

/// Reads the bitmap color table using the declared entry layout.
unsigned read_bitmap_palette(Bytes bytes, unsigned entry, std::uint32_t colors, unsigned bits,
                             bool rle, BitmapPalette& palette) {
  bool gray = true;
  for (std::uint32_t i = 0; i < colors; ++i) {
    const auto at = i * entry;
    if (at + 3 > bytes.size()) {
      gray = false;
      break;
    }
    const BitmapColor color{bytes[at + 2], bytes[at + 1], bytes[at]};
    if (i < palette.size() && at + entry <= bytes.size())
      palette[i] = color;
    const auto value = static_cast<std::uint8_t>(colors == 2 && i == 1 ? 255 : i);
    gray &= color == BitmapColor{value, value, value};
  }
  if (gray) {
    const auto raw_bits = colors == 2 ? 1U : 8U;
    if (rle && raw_bits == 1)
      throw std::invalid_argument("unsupported monochrome calibration BMP RLE");
    for (unsigned i = 0; i < palette.size(); ++i)
      palette[i].fill(raw_bits == 1 && i == 1 ? 255 : static_cast<std::uint8_t>(i));
    return raw_bits;
  }
  if (bytes.size() / entry > palette.size())
    throw std::invalid_argument("oversized calibration BMP palette");
  return bits;
}

/// Decodes a BMP or DIB into top-down RGB bytes and reports the raster dimensions.
void decode_bitmap(Bytes file, std::vector<std::byte>& scratch, std::vector<std::uint8_t>& rgb,
                   std::uint32_t& width, std::uint32_t& height) {
  const bool wrapped = view(file).starts_with("BM");
  const std::size_t base = wrapped ? 14 : 0;
  const auto header_size = word(bitmap_span(file, base, 4), 4, true);
  if (!dib_size(header_size))
    throw std::invalid_argument("unsupported calibration BMP header");
  const auto header = bitmap_span(file, base, header_size);
  const bool core = header_size == 12;
  width = word(header.subspan(4), core ? 2 : 4, true);
  const auto stored_height = word(header.subspan(core ? 6 : 8), core ? 2 : 4, true);
  const bool top_down = !core && header[11] == 255;
  height = top_down ? 0U - stored_height : stored_height;
  const auto count =
      common::math::checked_multiply(std::size_t(width), height, "BMP pixel count overflow");
  // Image.open's default hard pixel limit applies to the reference directory reader.
  if (!count || count > 2 * (1024U * 1024 * 1024 / 4 / 3))
    throw std::invalid_argument("invalid calibration BMP dimensions");
  const auto bits = word(header.subspan(core ? 10 : 14), 2, true);
  if (bits != 1 && bits != 4 && bits != 8 && bits != 16 && bits != 24 && bits != 32)
    throw std::invalid_argument("unsupported calibration BMP pixel depth");
  const auto compression = core ? 0 : word(header.subspan(16), 4, true);
  std::size_t data_start = base + header_size;
  std::size_t offset = wrapped ? word(file.subspan(10), 4, true) : 0;
  BitmapMasks masks = bgr8;
  bool green6 = false;
  if (compression == 3) {
    const auto fields = bitmap_span(file, base + 40, header_size >= 56 ? 16 : 12);
    if (header_size == 40)
      data_start += 12;
    masks = {};
    for (std::size_t i = 0; i < fields.size() / 4; ++i)
      masks[i] = word(fields.subspan(i * 4), 4, true);
    if (bits != 32)
      masks[3] = 0;  // The 16/24-bit reader checks just RGB masks.
    if (bits == 16) {
      green6 = masks == BitmapMasks{0xf800, 0x7e0, 0x1f, 0};
      if (!green6 && masks != BitmapMasks{0x7c00, 0x3e0, 0x1f, 0})
        throw std::invalid_argument("unsupported 16-bit calibration BMP layout");
    } else if ((bits != 24 || masks != bgr8) && (bits != 32 || !supported_bmp32(masks)))
      throw std::invalid_argument("unsupported calibration BMP bitfields");
    if (masks == BitmapMasks{})
      masks = bgr8;
  } else if (compression > 2)
    throw std::invalid_argument("unsupported calibration BMP compression");
  const bool rle = compression == 1 || compression == 2;
  if (rle && bits > 8)
    throw std::invalid_argument("unsupported true-color calibration BMP RLE");
  BitmapPalette palette{};
  std::uint32_t raw_bits = bits;
  if (bits <= 8) {
    auto colors = core ? 0 : word(header.subspan(32), 4, true);
    if (!colors)
      colors = 1U << bits;
    if (colors > 65536)
      throw std::invalid_argument("invalid calibration BMP palette size");
    const unsigned entry = core ? 3 : 4;
    const auto bytes =
        file.subspan(data_start, std::min<std::size_t>(entry * colors, file.size() - data_start));
    raw_bits = read_bitmap_palette(bytes, entry, colors, bits, rle, palette);
    if (wrapped && offset == base + header_size)
      offset += 4 * colors;
    data_start += bytes.size();
  }
  if (!offset)
    offset = data_start;
  bitmap_span(file, offset, 0);
  std::size_t stride = ((std::size_t(width) * bits + 31) / 32) * 4;
  Bytes raster;
  if (rle) {
    scratch.resize(count);
    std::span indices(reinterpret_cast<std::uint8_t*>(scratch.data()), count);
    bitmap_rle(file, offset, width, compression == 2, indices);
    raw_bits = 8;
    stride = width;
    raster = indices;
  } else {
    const auto row = (std::size_t(width) * raw_bits + 7) / 8;
    const auto needed = (height - 1) * stride + row;
    const auto available = file.size() - offset;
    if (row > stride && needed > available) {
      // A linear low-bit palette selects Pillow's memory-mapped L raw mode:
      // byte samples start at each original packed stride. The file must hold
      // every packed scanline; extend only its final mapping tail with zeros.
      const auto page = static_cast<std::size_t>(::getpagesize());
      const auto tail = (page - file.size() % page) % page;
      if (available < height * stride || needed - available > tail)
        throw std::invalid_argument("truncated calibration BMP scanlines");
      scratch.resize(needed);
      std::memcpy(scratch.data(), file.data() + offset, available);
      std::fill(scratch.begin() + available, scratch.end(), std::byte{});
      raster = {reinterpret_cast<const std::uint8_t*>(scratch.data()), needed};
    } else
      raster = bitmap_span(file, offset, needed);
  }
  std::array<unsigned, 3> band{};
  if (bits >= 24)
    for (unsigned c = 0; c < 3; ++c)
      band[c] = std::countr_zero(masks[c]) / 8;
  rgb.resize(common::math::checked_multiply(count, 3, "BMP RGB size overflow"));
  for (std::size_t y = 0; y < height; ++y) {
    const auto* row = raster.data() + y * stride;
    auto* out = rgb.data() + (top_down ? y : height - 1 - y) * width * 3;
    for (std::size_t x = 0; x < width; ++x, out += 3) {
      if (raw_bits <= 8) {
        const auto bit = x * raw_bits;
        const auto index = (row[bit / 8] >> (8 - raw_bits - bit % 8)) & ((1U << raw_bits) - 1);
        std::ranges::copy(palette[index], out);
      } else if (raw_bits == 16) {
        const auto value = unsigned(row[x * 2]) + (unsigned(row[x * 2 + 1]) << 8);
        const unsigned green = green6 ? 63 : 31;
        out[0] = static_cast<std::uint8_t>(((value >> (green6 ? 11 : 10)) & 31) * 255 / 31);
        out[1] = static_cast<std::uint8_t>(((value >> 5) & green) * 255 / green);
        out[2] = static_cast<std::uint8_t>((value & 31) * 255 / 31);
      } else {
        const auto* src = row + x * (raw_bits / 8);
        for (unsigned c = 0; c < 3; ++c)
          out[c] = src[band[c]];
      }
    }
  }
}

/// Converts a 16-bit grayscale PNG to three equal RGB channels by dividing each sample by 257.
void decode_gray16_png(Bytes encoded, std::vector<std::uint8_t>& rgb, std::uint32_t& width,
                       std::uint32_t& height) {
  const auto* codec = avcodec_find_decoder(AV_CODEC_ID_PNG);
  if (!codec)
    throw std::runtime_error("missing FFmpeg calibration image decoder");
  auto [context, decoded, packet] = media::codec::Resources{codec};
  if (!context || !decoded || !packet)
    throw std::bad_alloc();
  context->thread_count = 1;
  constexpr auto operation = "FFmpeg calibration image decoder";
  media::require_media(avcodec_open2(context.get(), codec, nullptr), operation);
  media::require_media(
      av_new_packet(packet.get(), common::math::checked_cast<int>(encoded.size(),
                                                                  "calibration packet too large")),
      operation);
  std::memcpy(packet->data, encoded.data(), encoded.size());
  media::require_media(avcodec_send_packet(context.get(), packet.get()), operation);
  media::require_media(avcodec_receive_frame(context.get(), decoded.get()), operation);
  const auto& frame = *decoded;
  if (frame.width <= 0 || frame.height <= 0 || !frame.data[0])
    throw std::runtime_error("invalid decoded calibration image");
  width = frame.width;
  height = frame.height;
  const bool alpha = frame.format == AV_PIX_FMT_YA16BE || frame.format == AV_PIX_FMT_YA16LE;
  const bool little = frame.format == AV_PIX_FMT_GRAY16LE || frame.format == AV_PIX_FMT_YA16LE;
  const bool gray16 =
      frame.format == AV_PIX_FMT_GRAY16LE || frame.format == AV_PIX_FMT_GRAY16BE || alpha;
  if (!gray16)
    throw std::runtime_error("unexpected FFmpeg calibration pixel layout");
  const auto pitch = std::int64_t(frame.linesize[0]);
  if (std::abs(pitch) < std::int64_t(width) * (alpha ? 4 : 2))
    throw std::runtime_error("invalid calibration scanline stride");
  const auto count = common::math::checked_multiply(std::size_t(width), height,
                                                    "calibration pixel count overflow");
  rgb.resize(common::math::checked_multiply(count, 3, "calibration RGB size overflow"));
  for (std::uint32_t y = 0; y < height; ++y) {
    const auto* row = frame.data[0] + y * pitch;
    auto* out = rgb.data() + std::size_t(y) * width * 3;
    for (std::uint32_t x = 0; x < width; ++x, out += 3) {
      const auto* sample = row + std::size_t(x) * (alpha ? 4 : 2);
      std::fill_n(out, 3, word({sample, 2}, 2, little) / 257);
    }
  }
}
}  // namespace

void CalibrationImageDecoder::read(Bytes encoded, int channels, std::uint32_t width,
                                   std::uint32_t height, std::span<float> output) {
  /// Checks pixel and channel extent products before growing decode buffers.
  using common::math::checked_multiply;
  /// Image resampling types used to stretch upright pixels into model planes.
  namespace rs = imaging::resample;
  std::uint32_t sw, sh;
  Bytes rgb;
  const auto turn = orientation(encoded);
  if (encoded.size() > 12 && view(encoded).starts_with("RIFF") &&
      view(encoded.subspan(8)).starts_with("WEBP")) {
    WebPData data{encoded.data(), encoded.size()};
    const std::unique_ptr<WebPAnimDecoder, decltype(&WebPAnimDecoderDelete)> decoder(
        WebPAnimDecoderNew(&data, nullptr), WebPAnimDecoderDelete);
    WebPAnimInfo info{};
    std::uint8_t* rgba = nullptr;
    int timestamp = 0;
    if (!decoder || !WebPAnimDecoderGetInfo(decoder.get(), &info) ||
        !WebPAnimDecoderGetNext(decoder.get(), &rgba, &timestamp))
      throw std::runtime_error("invalid WebP calibration image");
    sw = info.canvas_width;
    sh = info.canvas_height;
    const auto pixels = checked_multiply(std::size_t(sw), sh, "WebP pixel count overflow");
    decoded_.resize(checked_multiply(pixels, 3, "WebP RGB size overflow"));
    for (std::size_t i = 0; i < pixels; ++i)
      std::memcpy(decoded_.data() + 3 * i, rgba + 4 * i, 3);
    rgb = decoded_;
  } else {
    const bool gray16 = data::has_png_image_signature(encoded) && encoded.size() > 25 &&
                        encoded[24] == 16 && encoded[25] == 0;
    const bool bitmap = view(encoded).starts_with("BM") ||
                        (encoded.size() >= 4 && dib_size(word(encoded, 4, true)));
    if (bitmap) {
      decode_bitmap(encoded, workspace_, decoded_, sw, sh);
      rgb = decoded_;
    } else if (gray16) {
      decode_gray16_png(encoded, decoded_, sw, sh);
      rgb = decoded_;
    } else {
      const bool jpeg = encoded.size() >= 2 && encoded[0] == 255 && encoded[1] == 216;
      const auto codec =
          jpeg ? data::ImageCodecSelection::PngOrTurboJpeg : data::ImageCodecSelection::Stb;
      const auto header =
          decoder_.read_header(encoded, codec, data::JpegCmykInterpretation::Inverted);
      sw = header.width;
      sh = header.height;
      workspace_.resize(decoder_.plan(header).bytes());
      rgb = decoder_.decode_rgb(encoded, header, workspace_);
    }
  }
  const bool swap = turn >= 5;
  const auto uw = swap ? sh : sw, uh = swap ? sw : sh;
  if (turn != 1 || channels == 1) {
    upright_.resize(rgb.size());
    for (std::uint32_t y = 0; y < uh; ++y)
      for (std::uint32_t x = 0; x < uw; ++x) {
        auto sx = swap ? y : x, sy = swap ? x : y;
        if (turn == 2 || turn == 3 || turn == 7 || turn == 8)
          sx = sw - 1 - sx;
        if (turn == 3 || turn == 4 || turn == 6 || turn == 7)
          sy = sh - 1 - sy;
        auto* source = rgb.data() + 3 * (std::size_t(sy) * sw + sx);
        auto* destination = upright_.data() + 3 * (std::size_t(y) * uw + x);
        if (channels == 1)
          std::fill_n(destination, 3,
                      (19595U * source[0] + 38470U * source[1] + 7471U * source[2] + 32768U) >> 16);
        else
          std::memcpy(destination, source, 3);
      }
    rgb = upright_;
  }
  const std::size_t plane = std::size_t(width) * height;
  std::span<float> canvas = output;
  if (channels == 1) {
    gray_.resize(checked_multiply(plane, 3, "grayscale resize overflow"));
    canvas = gray_;
  }
  resize_.resize_to_planar(
      {rgb.data(), {uw, uh, 3 * std::size_t(uw), 0, rgb.size(), rs::RgbPixelFormat::RGB8}},
      {canvas.data(),
       {width, height, sizeof(float) * width, sizeof(float) * plane, canvas.size_bytes(),
        rs::RgbPixelFormat::PlanarUnitSrgbF32}},
      rs::ImageResizeMode::Stretch);
  for (int c = 0; c < channels; ++c)
    for (std::size_t i = 0; i < plane; ++i)
      output[c * plane + i] = (canvas[c * plane + i] - kModelRgbMean[c]) / kModelRgbStd[c];
}
}  // namespace mmltk::backend::models::rfdetr::precision
