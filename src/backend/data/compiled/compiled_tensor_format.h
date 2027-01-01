#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <meta>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <vector>
#include "backend/data/catalog/class_catalog.h"
#include "backend/data/catalog/keypoint_schema.h"
#include "compiled_file_layout.h"
#include "compiled_format.h"
#include "compiled_format_limits.h"
#include "backend/data/mask_run.h"
#include "common/io/file_digest.h"
#include "common/math/checked_arithmetic.h"
#include "common/system/dma_storage.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::data::tensor {
/// Own a resizable buffer for serialized tensor records.
using Bytes = std::vector<std::uint8_t>;
/// Store a 16-byte dataset or member identifier.
using Uuid = std::array<std::uint8_t, 16>;
/// Carry a SHA-256 checksum over encoded bytes.
using Digest = common::io::Sha256Digest;
/// Identify a version 13 tensor member at its first eight bytes.
inline constexpr std::array<std::uint8_t, 8> magic{'M', 'M', 'L', 'T', 'K', '0', '1', '3'};
/// Select one entry in the ordered shard directory.
enum class Kind : std::uint32_t {
  /// Locate the serialized class vocabulary.
  Catalog = 1,
  /// Locate the table of source names and annotation counts.
  Sources,
  /// Locate the local image geometry and addressing records.
  Samples,
  /// Locate the descriptors of the numeric payload ranges.
  TargetIndex,
  /// Locate the image, numeric and shared semantic digests.
  Integrity,
  /// Locate aligned planes of floating-point pixels.
  Images,
  /// Locate variable-sized annotation columns and their row identities.
  Targets,
  /// Locate the shared keypoint metadata for the catalog.
  Semantics
};
/// Describe the element representation of a directory section.
enum class Type : std::uint16_t {
  /// Interpret the range as fixed-format serialized records.
  Record = 1,
  /// Interpret pixel values as single-precision numbers.
  Float32,
  /// Decode the numeric region using its annotation column layout.
  TargetColumns,
  /// Decode class-level keypoint transformations and skeletons.
  KeypointTable
};
/// Identify the partition in which a stable sample ID is meaningful.
enum class Split : std::uint16_t {
  /// Select the training partition.
  Train = 1,
  /// Select the validation partition.
  Val,
  /// Select the held-out test partition.
  Test
};
MMLTK_REFLECT_ENUM(Kind)
MMLTK_REFLECT_ENUM(Type)
MMLTK_REFLECT_ENUM(Split)

/// Describe a shard's identity, section directory, sample table and integrity evidence.
struct Header final {
  /// Mark this byte sequence as a tensor shard.
  std::array<std::uint8_t, 8> tag = magic;
  /// Choose the supported decoding rules for this member.
  std::uint32_t version = kTensorVersion;
  /// Give the encoded header length in bytes.
  std::uint32_t header_bytes = 256;
  /// Provide a fixed marker for detecting reversed byte order.
  std::uint32_t endian_tag = 0x01020304;
  /// Encode the image resize mode recorded by the coordinator.
  std::uint32_t flags{};
  /// Bind this member to the dataset UUID.
  Uuid object{};
  /// Distinguish this member from other shards of the object.
  Uuid shard{};
  /// Require the same publication generation as the coordinator.
  std::uint64_t generation{};
  /// Bound all byte offsets within this member.
  std::uint64_t object_bytes{};
  /// Locate the section directory from the start of the shard.
  std::uint64_t directory_offset = PAGE_SIZE;
  /// Count the directory's ordered section descriptors.
  std::uint32_t directory_count = 8;
  /// Step between directory entries in bytes.
  std::uint32_t directory_stride = 80;
  /// Locate the first local sample record.
  std::uint64_t sample_index_offset{};
  /// Count local rows including unpopulated ones.
  std::uint64_t sample_count{};
  /// Step between sample records in bytes.
  std::uint32_t sample_stride = 128;
  /// Specify the required byte boundary for aligned sections and payloads.
  std::uint32_t alignment = PAGE_SIZE;
  /// Bind the ordered class vocabulary to the coordinator.
  Digest catalog_sha256{};
  /// Cover the metadata region following the header.
  Digest metadata_sha256{};
  /// Check the encoded header with its own digest field cleared.
  Digest header_sha256{};
  /// Keep unused header bytes zero for canonical encoding.
  std::array<std::uint8_t, 48> reserved{};
};

/// Specify the encoding, bounds and integrity of one member section.
struct Section final {
  /// Select the table or payload occupying this directory entry.
  Kind kind{};
  /// Specify how readers interpret the stored elements.
  Type type = Type::Record;
  /// Reserve the section option bits as zero.
  std::uint16_t flags{};
  /// Locate the section in bytes relative to the member.
  std::uint64_t offset{};
  /// Measure the physical range including alignment gaps.
  std::uint64_t padded_bytes{};
  /// Count data bytes excluding padding.
  std::uint64_t useful_bytes{};
  /// Record the logical element count for this section.
  std::uint64_t count{};
  /// Give the byte spacing of fixed-width elements where applicable.
  std::uint64_t stride{};
  /// Check padded metadata directly or bind a payload to the integrity table digest.
  Digest sha256{};
};

/// Bind one split-local slot to its source, pixel layout and annotation index.
struct Sample final {
  /// Preserve the stable slot number within the split.
  std::uint64_t sample_id{};
  /// Locate the name field in the corresponding source record.
  std::uint64_t source_string_offset{};
  /// Count meaningful name bytes before the zero-filled tail.
  std::uint32_t source_string_bytes{};
  /// Identify the namespace of this sample ID.
  Split split{};
  /// Indicate whether the row has a populated image.
  std::uint16_t status{};
  /// Measure compiled image width in pixels.
  std::uint32_t width{};
  /// Measure compiled image height in pixels.
  std::uint32_t height{};
  /// Count the three stored color planes.
  std::uint16_t channels = 3;
  /// Identify the single-precision element representation.
  std::uint8_t dtype = static_cast<std::uint8_t>(Type::Float32);
  /// Select the supported planar storage convention.
  std::uint8_t layout = 1;
  /// Require the channel ordering defined by the tensor format.
  std::uint16_t channel_order = 1;
  /// Carry the required sample format marker independently of slot status.
  std::uint16_t flags = 1;
  /// Step between adjacent pixel rows in bytes.
  std::uint64_t row_stride{};
  /// Step between channel planes in bytes.
  std::uint64_t plane_stride{};
  /// Locate the start of this sample's image within the shard.
  std::uint64_t image_offset{};
  /// Count the bytes occupied by actual pixel values.
  std::uint64_t image_useful_bytes{};
  /// Reserve the full aligned image transfer length.
  std::uint64_t image_padded_bytes{};
  /// Locate this row's descriptor in the target index.
  std::uint64_t target_index_offset{};
  /// Require a single target descriptor for a populated sample.
  std::uint32_t target_index_count{};
  /// Locate the image digest immediately before the numeric digest.
  std::uint32_t integrity_index{};
  /// Retain source width in pixels for coordinate recovery.
  std::uint32_t original_width{};
  /// Retain source height in pixels for coordinate recovery.
  std::uint32_t original_height{};
  /// Require the unused sample tail to contain zeroes.
  std::array<std::uint8_t, 24> reserved{};
};

/// Locate the numeric identity and variable-size annotation bytes of a row.
struct Target final {
  /// Identify the supported numeric target representation.
  std::uint32_t kind = 1;
  /// Keep unused target option bits cleared.
  std::uint32_t flags{};
  /// Locate the first numeric byte relative to this shard.
  std::uint64_t offset{};
  /// Measure the useful numeric payload in bytes including its identity.
  std::uint64_t count{};
  /// Measure the full aligned numeric transfer in bytes.
  std::uint64_t padded_bytes{};
};

/// Resolve a stable slot to a member and local sample row.
struct Locator final {
  /// Identify the slot relative to its partition.
  std::uint64_t sample_id{};
  /// Index the member holding the row.
  std::uint32_t shard{};
  /// Disambiguate repeated IDs in separate partitions.
  Split split{};
  /// Mirror the row's occupancy for cross-checking.
  std::uint16_t status{};
  /// Index the sample table within the selected member.
  std::uint64_t row{};
  /// Compare all location and identity fields including occupancy.
  bool operator==(const Locator&) const = default;
};

/// Describe the original annotations in the index and in the GPU-visible numeric identity.
struct Source final {
  /// Retain the external image identifier when supplied.
  std::uint64_t image_id{};
  /// Count the run-length pairs used to encode instance masks.
  std::uint32_t runs{};
  /// Count packed keypoints in the annotation columns.
  std::uint32_t joints{};
  /// Count labeled objects in this sample.
  std::uint16_t instances{};
  /// Identify the source annotation convention.
  AnnotationSource annotation{};
  /// Distinguish a supplied zero image ID from a missing identifier.
  std::uint8_t has_image_id{};
  /// Measure the encoded labels without the numeric identity prefix.
  std::uint32_t label_bytes{};
};

/// Prefix the numeric slab with facts that tie it to the selected image.
struct NumericIdentity final {
  /// Copy the indexed source identity and annotation dimensions.
  Source source{};
  /// Bind the slab to its stable split-local slot.
  std::uint64_t sample_id{};
  /// Record the pre-resize image width in pixels.
  std::uint32_t original_width{};
  /// Record the pre-resize image height in pixels.
  std::uint32_t original_height{};
};

/// Locate one foreground class's entries within the shared semantic byte table.
struct ClassJoints final {
  /// Index the class in catalog order.
  std::uint32_t foreground{};
  /// Count the joint indices in the horizontal reflection mapping.
  std::uint32_t flip_count{};
  /// Count the links in this class's skeleton.
  std::uint32_t edge_count{};
  /// Locate the reflection mapping by byte offset in the table.
  std::uint32_t first_flip{};
  /// Locate the first skeleton edge by byte offset.
  std::uint32_t first_edge{};
  /// Locate the joint sigma values by byte offset.
  std::uint32_t first_sigma{};
};
MMLTK_REFLECT_FIELDS(Header)
MMLTK_REFLECT_FIELDS(Section)
MMLTK_REFLECT_FIELDS(Sample)
MMLTK_REFLECT_FIELDS(Target)
MMLTK_REFLECT_FIELDS(Locator)
MMLTK_REFLECT_FIELDS(Source)
MMLTK_REFLECT_FIELDS(NumericIdentity)
MMLTK_REFLECT_FIELDS(ClassJoints)

/// Calculate the serialized width recursively from member values without native padding or enum
/// promotion.
template <class T>
consteval std::size_t width() {
  if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>)
    return sizeof(T);
  else if constexpr (requires { std::tuple_size<T>::value; })
    return std::tuple_size_v<T> * width<typename T::value_type>();
  else {
    std::size_t result = 0;
    template for (constexpr auto field :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^T, std::meta::access_context::current()))) {
      result += width<typename[:std::meta::type_of(field):]>();
    }
    return result;
  }
}

static_assert(width<Header>() == 256 && width<Section>() == 80 && width<Sample>() == 128 &&
              width<Target>() == 32 && width<Locator>() == 24);
static_assert(width<ClassJoints>() == 24 && width<Source>() == 24 &&
              width<NumericIdentity>() == 40 && width<PackedInstance>() == 60 &&
              width<RLEPair>() == 8 && width<PackedKeypoint>() == 12 &&
              width<PackedJointSpan>() == 8 && width<PackedJointHeader>() == 8);
static_assert(std::is_same_v<catalog::JointIndex, std::uint16_t> &&
              width<catalog::SkeletonEdge>() == 4);
static_assert(std::endian::native == std::endian::little && std::numeric_limits<float>::is_iec559 &&
              std::numeric_limits<double>::is_iec559);

/// Find a reflected field's encoded byte offset at compile time while checking its scalar type.
template <class Record, class Scalar>
consteval std::size_t encoded_offset(std::meta::info member) {
  std::size_t offset = 0;
  template for (constexpr auto field :
                std::define_static_array(std::meta::nonstatic_data_members_of(
                    ^^Record, std::meta::access_context::current()))) {
    /// Resolve each field's declared type for width and type checks.
    using Value = typename[:std::meta::type_of(field):];
    if (member == field) {
      if constexpr (!std::is_same_v<Value, Scalar>)
        throw "unexpected encoded field type";
      return offset;
    }
    offset += width<Value>();
  }
  throw "missing encoded field";
}

/// Provide readers with offsets, strides and limits derived from the semantic wire records.
inline constexpr SemanticLayout semantic_layout{
  .prefix = width<std::uint32_t>(),
  .class_stride = width<ClassJoints>(),
  .foreground = encoded_offset<ClassJoints, std::uint32_t>(^^ClassJoints::foreground),
  .flip_count = encoded_offset<ClassJoints, std::uint32_t>(^^ClassJoints::flip_count),
  .edge_count = encoded_offset<ClassJoints, std::uint32_t>(^^ClassJoints::edge_count),
  .first_flip = encoded_offset<ClassJoints, std::uint32_t>(^^ClassJoints::first_flip),
  .first_edge = encoded_offset<ClassJoints, std::uint32_t>(^^ClassJoints::first_edge),
  .first_sigma = encoded_offset<ClassJoints, std::uint32_t>(^^ClassJoints::first_sigma),
  .flip_stride = width<catalog::JointIndex>(),
  .edge_stride = width<catalog::SkeletonEdge>(),
  .edge_first =
      encoded_offset<catalog::SkeletonEdge, catalog::JointIndex>(^^catalog::SkeletonEdge::first),
  .edge_second =
      encoded_offset<catalog::SkeletonEdge, catalog::JointIndex>(^^catalog::SkeletonEdge::second),
  .sigma_stride = width<double>(),
  .joint_limit = catalog::kKeypointsPerClassCapacity,
  .edge_limit = catalog::kSkeletonEdgeCapacity};

/// Write one value in little-endian field order or throw if the destination is too short.
template <class T>
void project(std::span<std::uint8_t> out, const T& value) {
  if (out.size() < width<T>())
    throw std::out_of_range("short tensor encoding");
  if constexpr (std::is_integral_v<T>) {
    /// Preserve the integral bit pattern when extracting individual bytes.
    using U = std::make_unsigned_t<T>;
    const auto bits = std::bit_cast<U>(value);
    for (std::size_t i = 0; i != sizeof(T); ++i)
      out[i] = static_cast<std::uint8_t>(bits >> (i * 8));
  } else if constexpr (std::is_enum_v<T>) {
    project(out, static_cast<std::underlying_type_t<T>>(value));
  } else if constexpr (std::is_floating_point_v<T>) {
    project(out,
            std::bit_cast<std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>>(value));
  } else if constexpr (requires { std::tuple_size<T>::value; }) {
    for (auto item : value) {
      project(out, item);
      out = out.subspan(width<decltype(item)>());
    }
  } else {
    template for (constexpr auto field :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^T, std::meta::access_context::current()))) {
      const auto item = value.[:field:];
      project(out, item);
      out = out.subspan(width<std::remove_cv_t<decltype(item)>>());
    }
  }
}

/// Reconstruct a value from a complete encoded prefix, rejecting short input.
template <class T>
[[nodiscard]] T decode(std::span<const std::uint8_t> input) {
  if (input.size() < width<T>())
    throw std::out_of_range("short tensor record");
  T result{};
  if constexpr (std::is_integral_v<T>) {
    std::make_unsigned_t<T> bits{};
    for (std::size_t i = 0; i != sizeof(T); ++i)
      bits = static_cast<decltype(bits)>(bits | (static_cast<decltype(bits)>(input[i]) << (i * 8)));
    return std::bit_cast<T>(bits);
  } else if constexpr (std::is_enum_v<T>) {
    return static_cast<T>(decode<std::underlying_type_t<T>>(input));
  } else if constexpr (std::is_floating_point_v<T>) {
    return std::bit_cast<T>(
        decode<std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>>(input));
  } else if constexpr (requires { std::tuple_size<T>::value; }) {
    for (auto& item : result) {
      item = decode<typename T::value_type>(input);
      input = input.subspan(width<typename T::value_type>());
    }
  } else {
    template for (constexpr auto field :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^T, std::meta::access_context::current()))) {
      /// Select the destination field type for recursive decoding.
      using Member = typename[:std::meta::type_of(field):];
      result.[:field:] = decode<Member>(input);
      input = input.subspan(width<Member>());
    }
  }
  return result;
}

/// Extend the buffer by one checked record width and serialize into the new tail.
template <class T>
void append(Bytes& bytes, const T& record) {
  const auto offset = bytes.size();
  bytes.resize(common::math::checked_add(offset, width<T>(), "tensor record overflow"));
  project(std::span(bytes).subspan(offset), record);
}

/// Allocate a fresh identifier for a tensor object or shard.
[[nodiscard]] Uuid new_uuid();
/// Format the stored UUID bytes for use in paths and diagnostics.
using common::system::uuid_text;
/// Resolve a supported partition name or reject unknown input.
[[nodiscard]] Split split_id(std::string_view);
/// Return the canonical name of a recognized split.
[[nodiscard]] std::string split_name(Split);
/// Hash the encoded header with the self-referential checksum cleared.
[[nodiscard]] Digest header_digest(Header);
/// Serialize keypoint mappings, skeletons and sigmas in catalog order.
[[nodiscard]] Bytes encode_semantics(const catalog::ClassCatalog&);
/// Encode a numeric identity and annotation columns into the supplied aligned range.
void encode_targets(const NumericIdentity&, const ImageAnnotations&, std::size_t alignment,
                    std::span<std::uint8_t>);
/// Return an exclusive byte end after checking the extent against its limit.
[[nodiscard]] std::size_t extent_end(std::uint64_t offset, std::uint64_t bytes,
                                     std::uint64_t limit);
/// Convert a recognized section kind to its zero-based directory index.
[[nodiscard]] std::size_t section_index(Kind);
/// Validate the annotation footprint and include the numeric identity in the byte count.
[[nodiscard]] std::uint64_t target_bytes(const Source&);
}  // namespace mmltk::backend::data::tensor
