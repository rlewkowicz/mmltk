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
#include "src/backend/data/catalog/class_catalog.h"
#include "src/backend/data/catalog/keypoint_schema.h"
#include "src/backend/data/compiled/compiled_file_layout.h"
#include "src/backend/data/compiled/compiled_format.h"
#include "src/backend/data/compiled/compiled_format_limits.h"
#include "src/backend/data/mask_run.h"
#include "src/common/io/file_digest.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/common/system/dma_storage.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::data::tensor {
using Bytes = std::vector<std::uint8_t>;
using Uuid = std::array<std::uint8_t, 16>;
using Digest = common::io::Sha256Digest;
inline constexpr std::array<std::uint8_t, 8> magic{'M', 'M', 'L', 'T', 'K', '0', '1', '3'};
enum class Kind : std::uint32_t { Catalog = 1, Sources, Samples, TargetIndex, Integrity, Images, Targets, Semantics };
enum class Type : std::uint16_t { Record = 1, Float32, TargetColumns, KeypointTable };
enum class Split : std::uint16_t { Train = 1, Val, Test };
MMLTK_REFLECT_ENUM(Kind)
MMLTK_REFLECT_ENUM(Type)
MMLTK_REFLECT_ENUM(Split)
struct Header final {
 std::array<std::uint8_t, 8> tag = magic;
 std::uint32_t version = kTensorVersion, header_bytes = 256, endian_tag = 0x01020304, flags{};
 Uuid object{}, shard{};
 std::uint64_t generation{}, object_bytes{}, directory_offset = PAGE_SIZE;
 std::uint32_t directory_count = 8, directory_stride = 80;
 std::uint64_t sample_index_offset{}, sample_count{};
 std::uint32_t sample_stride = 128, alignment = PAGE_SIZE;
 Digest catalog_sha256{}, metadata_sha256{}, header_sha256{};
 std::array<std::uint8_t, 48> reserved{};
};
struct Section final {
 Kind kind{};
 Type type = Type::Record;
 std::uint16_t flags{};
 std::uint64_t offset{}, padded_bytes{}, useful_bytes{}, count{}, stride{};
 Digest sha256{};
};
struct Sample final {
 std::uint64_t sample_id{}, source_string_offset{};
 std::uint32_t source_string_bytes{};
 Split split{};
 std::uint16_t status{};
 std::uint32_t width{}, height{};
 std::uint16_t channels = 3;
 std::uint8_t dtype = static_cast<std::uint8_t>(Type::Float32), layout = 1;
 std::uint16_t channel_order = 1, flags = 1;
 std::uint64_t row_stride{}, plane_stride{}, image_offset{}, image_useful_bytes{}, image_padded_bytes{}, target_index_offset{};
 std::uint32_t target_index_count{}, integrity_index{};
 std::uint32_t original_width{}, original_height{};
 std::array<std::uint8_t, 24> reserved{};
};
struct Target final {
 std::uint32_t kind = 1, flags{};
 std::uint64_t offset{}, count{}, padded_bytes{};
};
struct Locator final {
 std::uint64_t sample_id{};
 std::uint32_t shard{};
 Split split{};
 std::uint16_t status{};
 std::uint64_t row{};
 bool operator==(const Locator&) const = default;
};
// Index control facts. Only the copy in the numeric slab is a GPU input.
struct Source final {
 std::uint64_t image_id{};
 std::uint32_t runs{}, joints{};
 std::uint16_t instances{};
 AnnotationSource annotation{};
 std::uint8_t has_image_id{};
 std::uint32_t label_bytes{};
};
struct NumericIdentity final {
 Source source{};
 std::uint64_t sample_id{};
 std::uint32_t original_width{}, original_height{};
};
struct ClassJoints final {
 std::uint32_t foreground{}, flip_count{}, edge_count{}, first_flip{}, first_edge{}, first_sigma{};
};
MMLTK_REFLECT_FIELDS(Header)
MMLTK_REFLECT_FIELDS(Section)
MMLTK_REFLECT_FIELDS(Sample)
MMLTK_REFLECT_FIELDS(Target)
MMLTK_REFLECT_FIELDS(Locator)
MMLTK_REFLECT_FIELDS(Source)
MMLTK_REFLECT_FIELDS(NumericIdentity)
MMLTK_REFLECT_FIELDS(ClassJoints)
// Project members, including packed legacy annotations, by value. No native
// alignment, enum promotion or object representation enters a wire record.
template <class T>
consteval std::size_t width() {
 if constexpr (std::is_arithmetic_v<T> || std::is_enum_v<T>)
  return sizeof(T);
 else if constexpr (requires { std::tuple_size<T>::value; })
  return std::tuple_size_v<T> * width<typename T::value_type>();
 else {
  std::size_t result = 0;
  template for (constexpr auto field : std::define_static_array(std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()))) {
   result += width<typename[:std::meta::type_of(field):]>();
  }
  return result;
 }
}
static_assert(width<Header>() == 256 && width<Section>() == 80 && width<Sample>() == 128 && width<Target>() == 32 && width<Locator>() == 24);
static_assert(width<ClassJoints>() == 24 && width<Source>() == 24 && width<NumericIdentity>() == 40 && width<PackedInstance>() == 60 && width<RLEPair>() == 8 && width<PackedKeypoint>() == 12 &&
              width<PackedJointSpan>() == 8 && width<PackedJointHeader>() == 8);
static_assert(std::is_same_v<catalog::JointIndex, std::uint16_t> && width<catalog::SkeletonEdge>() == 4);
static_assert(std::endian::native == std::endian::little && std::numeric_limits<float>::is_iec559 && std::numeric_limits<double>::is_iec559);
template <class Record, class Scalar>
consteval std::size_t encoded_offset(std::meta::info member) {
 std::size_t offset = 0;
 template for (constexpr auto field : std::define_static_array(std::meta::nonstatic_data_members_of(^^Record, std::meta::access_context::current()))) {
  using Value = typename[:std::meta::type_of(field):];
  if (member == field) {
   if constexpr (!std::is_same_v<Value, Scalar>) throw "unexpected encoded field type";
   return offset;
  }
  offset += width<Value>();
 }
 throw "missing encoded field";
}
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
 .edge_first = encoded_offset<catalog::SkeletonEdge, catalog::JointIndex>(^^catalog::SkeletonEdge::first),
 .edge_second = encoded_offset<catalog::SkeletonEdge, catalog::JointIndex>(^^catalog::SkeletonEdge::second),
 .sigma_stride = width<double>(),
 .joint_limit = catalog::kKeypointsPerClassCapacity,
 .edge_limit = catalog::kSkeletonEdgeCapacity
};
template <class T>
void project(std::span<std::uint8_t> out, const T& value) {
 if (out.size() < width<T>()) throw std::out_of_range("short tensor encoding");
 if constexpr (std::is_integral_v<T>) {
  using U = std::make_unsigned_t<T>;
  const auto bits = std::bit_cast<U>(value);
  for (std::size_t i = 0; i != sizeof(T); ++i) out[i] = static_cast<std::uint8_t>(bits >> (i * 8));
 } else if constexpr (std::is_enum_v<T>) {
  project(out, static_cast<std::underlying_type_t<T>>(value));
 } else if constexpr (std::is_floating_point_v<T>) {
  project(out, std::bit_cast<std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>>(value));
 } else if constexpr (requires { std::tuple_size<T>::value; }) {
  for (auto item : value) {
   project(out, item);
   out = out.subspan(width<decltype(item)>());
  }
 } else {
  template for (constexpr auto field : std::define_static_array(std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()))) {
   const auto item = value.[:field:];
   project(out, item);
   out = out.subspan(width<std::remove_cv_t<decltype(item)>>());
  }
 }
}
template <class T>
[[nodiscard]] T decode(std::span<const std::uint8_t> input) {
 if (input.size() < width<T>()) throw std::out_of_range("short tensor record");
 T result{};
 if constexpr (std::is_integral_v<T>) {
  std::make_unsigned_t<T> bits{};
  for (std::size_t i = 0; i != sizeof(T); ++i) bits = static_cast<decltype(bits)>(bits | (static_cast<decltype(bits)>(input[i]) << (i * 8)));
  return std::bit_cast<T>(bits);
 } else if constexpr (std::is_enum_v<T>) {
  return static_cast<T>(decode<std::underlying_type_t<T>>(input));
 } else if constexpr (std::is_floating_point_v<T>) {
  return std::bit_cast<T>(decode<std::conditional_t<sizeof(T) == 4, std::uint32_t, std::uint64_t>>(input));
 } else if constexpr (requires { std::tuple_size<T>::value; }) {
  for (auto& item : result) {
   item = decode<typename T::value_type>(input);
   input = input.subspan(width<typename T::value_type>());
  }
 } else {
  template for (constexpr auto field : std::define_static_array(std::meta::nonstatic_data_members_of(^^T, std::meta::access_context::current()))) {
   using Member = typename[:std::meta::type_of(field):];
   result.[:field:] = decode<Member>(input);
   input = input.subspan(width<Member>());
  }
 }
 return result;
}
template <class T>
void append(Bytes& bytes, const T& record) {
 const auto offset = bytes.size();
 bytes.resize(common::math::checked_add(offset, width<T>(), "tensor record overflow"));
 project(std::span(bytes).subspan(offset), record);
}
[[nodiscard]] Uuid new_uuid();
using common::system::uuid_text;
[[nodiscard]] Split split_id(std::string_view);
[[nodiscard]] std::string split_name(Split);
[[nodiscard]] Digest header_digest(Header);
[[nodiscard]] Bytes encode_semantics(const catalog::ClassCatalog&);
void encode_targets(const NumericIdentity&, const ImageAnnotations&, std::size_t alignment, std::span<std::uint8_t>);
[[nodiscard]] std::size_t extent_end(std::uint64_t offset, std::uint64_t bytes, std::uint64_t limit);
[[nodiscard]] std::size_t section_index(Kind);
[[nodiscard]] std::uint64_t target_bytes(const Source&);
}  // namespace mmltk::backend::data::tensor
