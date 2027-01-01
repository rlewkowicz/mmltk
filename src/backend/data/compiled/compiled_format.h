#pragma once
#include "common/types/cuda_qualifiers.h"
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include "backend/data/catalog/keypoint_visibility.h"
#include "backend/data/mask_run.h"
#include "backend/imaging/resample/image_resize.h"
#include "compiled_format_limits.h"

namespace mmltk::backend::data {

/// Signature shared by self-contained and projected split headers.
inline constexpr uint64_t MAGIC = 0x46415354'4C445232ULL;

/// Split format with local planar float RGB and local annotations.
inline constexpr uint32_t FORMAT_VERSION = 12;

/// Split format with local annotations and externally bound Tensor13 pixels.
inline constexpr std::uint32_t kProjectionVersion = 14;

/// Binds a projected split to its source. This record follows the ordered catalog.
struct ProjectionBinding final {
  /// Absolute, NUL-terminated source path. Preserve the split symlink when resolving it.
  std::array<char, 4096> source_path{};
  /// SHA-256 of the bound Tensor13 split identity. Recheck it before using source slots.
  std::array<std::uint8_t, 32> source_digest{};
};

static_assert(sizeof(ProjectionBinding) == 4128);
/// Byte alignment of projected data and dense pixel allocations.
inline constexpr size_t PAGE_SIZE = 4096;

/// Byte alignment of the self-contained payload region.
inline constexpr size_t HUGE_PAGE_SIZE = size_t{2} * 1024 * 1024;

/// Finite continuous coordinate in compiled pixels.
using PackedCoordinate = float;

/// Marks a supplied mask even when resizing leaves no foreground runs.
inline constexpr std::uint8_t kAnnotationMask = 1U;

/// Marks a crowd region that can absorb repeated matches during evaluation.
inline constexpr std::uint8_t kAnnotationCrowd = 2U;

/// Preserves the source ignore flag separately from crowd membership.
inline constexpr std::uint8_t kAnnotationIgnore = 4U;

/// Distinguishes a supplied annotation ID of zero from an absent ID.
inline constexpr std::uint8_t kAnnotationId = 8U;

/// Marks a source category ID whose encoding depends on the image's annotation source.
inline constexpr std::uint8_t kAnnotationCategory = 16U;

/// Earlier COCONut extents are unknown. The ordinal orders only the known extent.
inline constexpr std::uint8_t kAnnotationOrdinalIncomplete = 32U;

/// Allowed instance flag bits. Writers must clear every other bit.
inline constexpr std::uint8_t kAnnotationFlags = kAnnotationMask | kAnnotationCrowd |
                                                 kAnnotationIgnore | kAnnotationId |
                                                 kAnnotationCategory | kAnnotationOrdinalIncomplete;

/// One continuous box and its source identities, stored in instance order.
/// The packed array precedes the sample's eight-byte-aligned run region.
struct __attribute__((packed)) PackedInstance {
  /// Dense zero-based foreground index into the split catalog.
  uint8_t class_id;
  /// Presence bits distinguish an absent ID from zero and a missing mask from an empty one.
  uint8_t flags;
  /// Finite left edge in compiled pixels.
  PackedCoordinate bbox_x1;
  /// Finite top edge in compiled pixels.
  PackedCoordinate bbox_y1;
  /// Finite right edge in compiled pixels, strictly greater than bbox_x1.
  PackedCoordinate bbox_x2;
  /// Finite bottom edge in compiled pixels, strictly greater than bbox_y1.
  PackedCoordinate bbox_y2;
  /// Byte displacement from this sample's run region to its first owned run.
  uint64_t mask_rle_offset;
  /// Number of consecutive RLE pairs. A present mask may have no surviving runs.
  uint16_t mask_rle_pairs;
  /// Supplied or reconstructed area in source pixel units before resizing.
  double original_area = 0.0;
  /// Original annotation ID, zero-filled when absent.
  std::uint64_t annotation_id = 0;
  /// Numeric source category or encoded Open Images MID, interpreted using image provenance.
  std::uint64_t source_category_id = 0;
  /// Source ordering within the known extent. Check completeness before comparing extents.
  std::uint64_t source_ordinal = 0;

  /// True when the ordinal includes the complete prefix of preceding annotations.
  [[nodiscard]] bool has_complete_source_ordinal() const noexcept {
    return (flags & kAnnotationOrdinalIncomplete) == 0U;
  }

  /// True when the source supplied an annotation ID, including an explicit zero.
  [[nodiscard]] bool has_annotation_id() const noexcept { return (flags & kAnnotationId) != 0U; }

  /// True when the source category can be recovered independently of the dense class.
  [[nodiscard]] bool has_source_category() const noexcept {
    return (flags & kAnnotationCategory) != 0U;
  }

  /// True when a mask was supplied, including a present mask with no foreground pixels.
  [[nodiscard]] bool has_mask() const noexcept { return (flags & kAnnotationMask) != 0U; }

  /// True for a crowd region excluded from positive training targets.
  [[nodiscard]] bool is_crowd() const noexcept { return (flags & kAnnotationCrowd) != 0U; }

  /// Preserved source ignore flag, independent of crowd and evaluation area rules.
  [[nodiscard]] bool raw_ignore() const noexcept { return (flags & kAnnotationIgnore) != 0U; }
};

/// Origin of the annotations, independent of mask availability.
enum class AnnotationSource : std::uint8_t {
  /// Directory or other source without a benchmark-specific category encoding.
  Generic = 0,
  /// COCO annotations with numeric category IDs.
  Coco = 1,
  /// Objects365 annotations with numeric category IDs.
  Objects365 = 2,
  /// Open Images annotations with reversibly encoded category MIDs.
  OpenImages = 3,
  /// COCONut labels joined to physical COCO image identities.
  CoconutCoco = 4,
  /// COCONut labels joined to Objects365 version 1 images.
  CoconutObjects365V1 = 5,
  /// COCONut labels joined to Objects365 version 2 images.
  CoconutObjects365V2 = 6
};

/// Pack the one to eight lowercase letters, digits or underscores after `/m/`
/// into the low bytes in little-endian order. Reject unrepresentable MIDs.
inline std::uint64_t encode_open_images_category(std::string_view mid) {
  if (!mid.starts_with("/m/") || mid.size() <= 3U || mid.size() > 11U)
    throw std::runtime_error("Open Images category MID is not representable");
  std::uint64_t encoded = 0U;
  for (std::size_t index = 3U; index < mid.size(); ++index) {
    const char value = mid[index];
    if (!((value >= '0' && value <= '9') || (value >= 'a' && value <= 'z') || value == '_'))
      throw std::runtime_error("invalid Open Images category MID");
    encoded |= static_cast<std::uint64_t>(static_cast<unsigned char>(value)) << ((index - 3U) * 8U);
  }
  return encoded;
}

/// Check that a packed MID is nonzero and every significant byte is an allowed character.
[[nodiscard]] inline bool valid_open_images_category(std::uint64_t encoded) noexcept {
  if (encoded == 0U)
    return false;
  while (encoded != 0U) {
    const auto value = static_cast<unsigned char>(encoded & 255U);
    if (!((value >= '0' && value <= '9') || (value >= 'a' && value <= 'z') || value == '_'))
      return false;
    encoded >>= 8U;
  }
  return true;
}

/// Restore the `/m/` prefix and identifier. Reject invalid bytes and empty encodings.
inline std::string decode_open_images_category(std::uint64_t encoded) {
  if (!valid_open_images_category(encoded))
    throw std::runtime_error("invalid encoded Open Images category MID");
  std::string mid = "/m/";
  while (encoded != 0U) {
    mid.push_back(static_cast<char>(encoded & 255U));
    encoded >>= 8U;
  }
  return mid;
}

static_assert(sizeof(PackedInstance) == 60);

/// One contiguous span per instance in the optional joint section.
struct PackedJointSpan {
  /// Zero-based index of the first joint record in this sample.
  std::uint32_t offset = 0;
  /// Joint count for this instance's class schema.
  std::uint16_t count = 0;
  /// Must be zero for this section version.
  std::uint16_t reserved = 0;
};

/// One joint in schema order. The visibility state distinguishes absent and occluded joints.
struct PackedKeypoint {
  /// Finite horizontal coordinate in compiled pixels, zero for an unannotated joint.
  float x = 0;
  /// Finite vertical coordinate in compiled pixels, zero for an unannotated joint.
  float y = 0;
  /// Source annotation state after geometry and visibility checks.
  catalog::KeypointVisibility visibility = catalog::KeypointVisibility::Unannotated;
  /// Padding bytes written as zero.
  std::array<std::uint8_t, 3> reserved{};
};

static_assert(std::is_standard_layout_v<PackedKeypoint> &&
              std::is_trivially_copyable_v<PackedKeypoint>);
static_assert(sizeof(PackedKeypoint) == 12 && alignof(PackedKeypoint) == alignof(float));
static_assert(offsetof(PackedKeypoint, x) == 0 && offsetof(PackedKeypoint, y) == 4 &&
              offsetof(PackedKeypoint, visibility) == 8 && offsetof(PackedKeypoint, reserved) == 9);

/// Optional section after mask runs. The header precedes all instance spans,
/// then the joint array. Round the complete annotation payload up to eight bytes.
struct PackedJointHeader {
  /// Joint encoding version, independent of split format version.
  std::uint32_t version = 1;
  /// Positive total number of joint records. Omit the section when no joints exist.
  std::uint32_t count = 0;
};

static_assert(sizeof(PackedJointSpan) == 8 && sizeof(PackedJointHeader) == 8);

/// Offsets and strides of the encoded tensor class table for CUDA consumers.
/// Native reflection computes this descriptor in memory.
struct SemanticLayout final {
  /// Bytes occupied by the class count before the first row.
  std::uint8_t prefix{};
  /// Byte distance between consecutive class rows.
  std::uint8_t class_stride{};
  /// Byte offset of the dense foreground index within a class row.
  std::uint8_t foreground{};
  /// Byte offset of the horizontal flip count within a row, one entry per joint.
  std::uint8_t flip_count{};
  /// Byte offset of the skeleton edge count within a class row.
  std::uint8_t edge_count{};
  /// Row byte offset of the field locating the flip array relative to the table base.
  std::uint8_t first_flip{};
  /// Row byte offset of the field locating the skeleton edges relative to the table base.
  std::uint8_t first_edge{};
  /// Row byte offset of the field locating the aligned OKS sigmas relative to the table base.
  std::uint8_t first_sigma{};
  /// Encoded bytes per horizontal flip partner index.
  std::uint8_t flip_stride{};
  /// Encoded bytes per skeleton edge.
  std::uint8_t edge_stride{};
  /// Byte offset of the first endpoint's joint index within an edge.
  std::uint8_t edge_first{};
  /// Byte offset of the second endpoint's joint index within an edge.
  std::uint8_t edge_second{};
  /// Encoded bytes per OKS sigma, also the alignment of the sigma array.
  std::uint8_t sigma_stride{};
  /// Maximum number of joints accepted in one class schema.
  std::uint16_t joint_limit{};
  /// Maximum number of skeleton edges accepted in one class schema.
  std::uint16_t edge_limit{};

  /// Return the byte displacement of a class row from the table base.
  MMLTK_HOST_DEVICE constexpr std::uint64_t class_offset(std::uint32_t index) const noexcept {
    return prefix + std::uint64_t{index} * class_stride;
  }
};

/// Physical slot availability, independent of whether any objects are labeled.
enum class ImageStatus : std::uint8_t {
  /// Hole with no published pixels or labels.
  Inactive = 0,
  /// Usable image, including an image containing only background.
  Eligible = 1
};

/// One physical slot in the flat index. Source IDs and logical positions can differ.
struct __attribute__((packed)) ImageEntry {
  /// Number of packed instances at the start of the annotation payload.
  uint16_t num_instances = 0;
  /// Controls whether loaders may sample this slot.
  ImageStatus status = ImageStatus::Inactive;
  /// Distinguishes an explicit source ID of zero from an unavailable ID.
  std::uint8_t has_source_image_id = 0;
  /// Used payload bytes including alignment, mask runs and the optional joint section.
  uint32_t label_bytes = 0;
  /// Total run count across all instance masks in this sample.
  uint32_t num_runs = 0;
  /// Source pixel width used to reconstruct resize geometry.
  uint32_t original_width = 0;
  /// Source pixel height used to reconstruct resize geometry.
  uint32_t original_height = 0;
  /// Determines the interpretation of source identities on this image.
  AnnotationSource source = AnnotationSource::Generic;
  /// Padding bytes written as zero.
  std::array<std::uint8_t, 3> _reserved{};
  /// Physical source image ID, zero-filled when absent. COCONut row IDs remain external.
  std::uint64_t source_image_id = 0;
  /// Absolute byte address of local RGB, or a source slot number for projected data.
  std::uint64_t pixel_offset = 0;
  /// Absolute byte address of the local annotation payload, zero when empty.
  std::uint64_t label_offset = 0;

  /// True when this physical slot belongs to the sample population.
  [[nodiscard]] bool eligible() const noexcept { return status == ImageStatus::Eligible; }
};

static_assert(sizeof(ImageEntry) == 48);

/// Optional source category with its original representation.
struct SourceCategoryIdentity {
  /// Discriminator for interpreting the stored category payload.
  enum class Kind : std::uint8_t {
    /// The source supplied no category identity.
    Missing,
    /// Use the payload directly as a numeric source category.
    Numeric,
    /// Decode the payload as an Open Images MID.
    OpenImagesMid
  };
  /// Representation selected from the image source and presence flag.
  Kind kind = Kind::Missing;
  /// Original integer or packed identifier, zero-filled when missing.
  std::uint64_t value = 0;
};

/// Recover the source representation without converting through the dense foreground class.
[[nodiscard]] inline SourceCategoryIdentity source_category_identity(
    const ImageEntry& image, const PackedInstance& annotation) noexcept {
  if (!annotation.has_source_category())
    return {};
  return {image.source == AnnotationSource::OpenImages ? SourceCategoryIdentity::Kind::OpenImagesMid
                                                       : SourceCategoryIdentity::Kind::Numeric,
          annotation.source_category_id};
}

/// Packed split preamble. An optional ordered catalog follows immediately, then
/// any projection binding, aligned payloads and a flat index at the end of the file.
struct __attribute__((packed)) FileHeader {
  /// Compiled split signature checked before interpreting the remaining fields.
  uint64_t magic;
  /// Selects local pixels or a projection bound to an external split.
  uint32_t version;
  /// Count of eligible images, including background examples.
  uint32_t num_images;
  /// Length of the physical image index, including inactive holes.
  uint32_t num_slots;
  /// Width of the compiled canvas in pixels.
  uint32_t image_width;
  /// Height of the compiled canvas in pixels.
  uint32_t image_height;
  /// Number of planes per image, three for RGB.
  uint32_t channels;
  /// Number of populated entries in the dense foreground name table.
  uint32_t num_classes;
  /// Absolute byte address of the first image entry after all payloads.
  uint64_t index_offset;
  /// First payload byte after padding to the alignment required by the split version.
  uint64_t data_offset;
  /// Expected byte length including the complete physical index.
  uint64_t total_file_size;
  /// Logical bytes per image, one float per pixel in each channel plane.
  uint64_t image_stride;
  /// NUL-terminated names in dense class order. Embedded catalog names must agree.
  std::array<std::array<char, 32>, MAX_CLASSES> class_names{};
  /// Largest instance count among eligible slots.
  uint32_t max_instances_per_image;
  /// Geometry used with each image's original dimensions to recover scale and padding.
  mmltk::backend::imaging::resample::ImageResizeMode resize_mode =
      mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
  /// Largest eligible aligned annotation payload in bytes. Background-only data uses zero.
  uint32_t max_label_bytes = 0;
  /// One for a reflected CBOR catalog. Zero with zero length derives classes from names.
  std::uint32_t catalog_version = 0;
  /// Encoded byte length of the ordered catalog, including any joint schemas.
  std::uint32_t catalog_bytes = 0;
  /// Reserved bytes written as zero.
  std::array<uint8_t, 43> _reserved{};
};

/// Usable bytes per class name, excluding the trailing NUL.
inline constexpr std::size_t COMPILED_CLASS_NAME_CAPACITY = FileHeader{}.class_names[0].size() - 1U;
static_assert(sizeof(FileHeader) == 8320, "Compiled header identity layout changed");
}  // namespace mmltk::backend::data
