#include "frameworks/reflection/reflected_declarations.h"
#include "frameworks/reflection/record_projection.h"
#include <algorithm>
#include <array>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <concepts>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <inplace_vector>
#include <limits>
#include <memory>
#include <sys/mman.h>
#include <unistd.h>
#include "common/types/utf8.h"
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>
#include "mmltk/frameworks/reflection/materializer.h"
#include "mmltk/frameworks/reflection/member_relation.h"
#include "frameworks/serialization/serialization.h"
#include "frameworks/serialization/reflected_json.h"
#include "reflected_cbor_test_types.h"
#include "test_support/error_expectation_test_utils.hpp"
#include "test_support/utf8_test_data.h"

namespace {
namespace cbor = mmltk::frameworks::serialization;
namespace reflect = mmltk::frameworks::reflection;
}  // namespace

namespace mmltk::frameworks::serialization::test {
// CLEANUP-IGNORE: This isolated serialization fixture mirrors an opaque private shape without depending on RF-DETR.
struct OpaqueFixtureProvider;

class[[= reflect::OpaqueRelationStorage{}]] OpaqueFixture final {
public:
  constexpr OpaqueFixture() noexcept = default;
  constexpr bool operator==(const OpaqueFixture&) const noexcept = default;

private:
  MMLTK_MAXIMUM(std::uint16_t, std::uint16_t{0x07ffU}) std::uint16_t mask = 0U;
  friend struct reflect::catalog_provider_relation<OpaqueFixtureProvider>;
};

struct OpaqueFixtureRow {
  std::uint16_t value = 0U;
};

struct OpaqueFixtureOwner {
  std::uint16_t value = 0U;
  OpaqueFixture overrides;
  bool operator==(const OpaqueFixtureOwner&) const = default;
};

struct BorrowedPair {
  MMLTK_MAX_BYTES(4U) MMLTK_MAX_ITEMS(2U) wire::Value product;
  MMLTK_MAX_BYTES(4U) MMLTK_MAX_ITEMS(2U) wire::Value source;
};
MMLTK_REFLECT_FIELDS(BorrowedPair)

struct OpaqueProjectedEnvelope {
  OpaqueFixtureOwner owner;
  MMLTK_MAX_BYTES(128U) MMLTK_MAX_ITEMS(16U) cbor::wire::FlatValue payload;
};
MMLTK_REFLECT_FIELDS(OpaqueFixture)
MMLTK_REFLECT_FIELDS(OpaqueFixtureRow)
MMLTK_REFLECT_FIELDS(OpaqueFixtureOwner)
MMLTK_REFLECT_FIELDS(OpaqueProjectedEnvelope)
}  // namespace mmltk::frameworks::serialization::test

namespace mmltk::frameworks::reflection {
template <>
struct catalog_provider_relation<cbor::test::OpaqueFixtureProvider>
    : StaticMemberRelation<
          cbor::test::OpaqueFixtureRow, cbor::test::OpaqueFixtureOwner, 1U,
          MemberRelationEntry<member_path<&cbor::test::OpaqueFixtureRow::value>,
                              member_path<&cbor::test::OpaqueFixtureOwner::value>>> {
  using override_state_type = cbor::test::OpaqueFixture;
  inline static constexpr auto destination_override_state =
      member_path<&cbor::test::OpaqueFixtureOwner::overrides>;

  static constexpr void set(override_state_type& state, std::uint16_t value = 1U) noexcept {
    state.mask = value;
  }
};
}  // namespace mmltk::frameworks::reflection

namespace {
constexpr char tags[] = "[frameworks][serialization]";
constexpr char bounds_tags[] = "[frameworks][serialization][reflection][bounds]";
namespace wire = mmltk::frameworks::serialization::wire;
static_assert(!std::constructible_from<wire::FlatValue, std::string>);
static_assert(!std::constructible_from<wire::FlatValue, wire::ByteBuffer>);

constexpr wire::Limits test_limits(const std::size_t max_bytes, const std::size_t max_items = 256U,
                                   const std::size_t max_depth = wire::kMaximumNestingDepth) {
  return {.max_bytes = max_bytes, .max_items = max_items, .max_depth = max_depth};
}

wire::ByteBuffer literal_short_text(std::string_view text) {
  wire::ByteBuffer bytes{std::byte(0x60U + text.size())};
  for (const unsigned char byte : text)
    bytes.push_back(std::byte{byte});
  return bytes;
}

using mmltk::testsupport::check_error_code;

template <class T>
std::expected<std::size_t, wire::EncodeError> check_measurement_against_encoder(const T& source,
                                                                                wire::Limits limits,
                                                                                bool transport) {
  CAPTURE(transport, limits.max_bytes, limits.max_items, limits.max_depth);
  const auto projected =
      transport ? cbor::reflected_transport_value(source) : cbor::reflected_value(source);
  wire::ByteBuffer bytes;
  const auto encoded =
      projected ? wire::encode(*projected, bytes, limits)
                : std::expected<void, wire::EncodeError>(std::unexpected(projected.error()));
  const auto counted =
      transport ? cbor::measure_transport(source, limits) : cbor::measure(source, limits);
  if (transport) {
    wire::ByteBuffer direct;
    const auto written = cbor::encode_transport(source, direct, limits);
    REQUIRE(written.has_value() == encoded.has_value());
    if (written)
      CHECK(direct == bytes);
    else {
      CHECK(written.error() == encoded.error());
      CHECK(direct.empty());
    }
  }
  REQUIRE(counted.has_value() == encoded.has_value());
  if (encoded)
    CHECK(*counted == bytes.size());
  else {
    CHECK(counted.error() == encoded.error());
  }
  return counted;
}

template <class T>
std::size_t check_named_size(const T& source, std::size_t budget, std::size_t structural_limit) {
  CAPTURE(budget, structural_limit);
  wire::ByteBuffer encoded;
  const auto limits = test_limits(budget);
  REQUIRE(cbor::encode(source, encoded, limits));
  const auto measured = cbor::measure(source, limits);
  REQUIRE(measured);
  CHECK(*measured == encoded.size());
  CHECK(*measured <= structural_limit);
  return *measured;
}

template <class T>
void check_measurement_boundaries(const T& source) {
  for (const bool transport : {false, true}) {
    const auto limits = test_limits(1024U * 1024U, 1024U * 1024U);
    auto size = check_measurement_against_encoder(source, limits, transport);
    REQUIRE(size);
    REQUIRE(
        check_measurement_against_encoder(source, test_limits(*size, limits.max_items), transport));
    REQUIRE_FALSE(check_measurement_against_encoder(
        source, test_limits(*size - 1U, limits.max_items), transport));
    const auto projected =
        transport ? cbor::reflected_transport_value(source) : cbor::reflected_value(source);
    REQUIRE(projected);
    wire::ByteBuffer bytes;
    REQUIRE(wire::encode(*projected, bytes, limits));
    wire::Reader reader({bytes, {}}, limits);
    REQUIRE(reader.read());
    REQUIRE(check_measurement_against_encoder(source, test_limits(*size, reader.items_read()),
                                              transport));
    REQUIRE_FALSE(check_measurement_against_encoder(
        source, test_limits(*size, reader.items_read() - 1U), transport));
    REQUIRE_FALSE(check_measurement_against_encoder(source, test_limits(*size, 0U), transport));
    for (const auto depth : {0U, 1U, 2U, 3U, 4U})
      static_cast<void>(check_measurement_against_encoder(
          source, test_limits(*size, limits.max_items, depth), transport));
  }
}

template <class T>
bool check_borrowed_transport(const T& record, const T& owned_record,
                              std::span<const cbor::BorrowedTransportValue> fields,
                              wire::ByteBuffer& streamed, wire::Limits limits) {
  const auto direct = cbor::encode_transport(record, streamed, limits, fields);
  const auto owned = cbor::reflected_transport_value(owned_record);
  wire::ByteBuffer reference;
  const auto encoded = owned
                           ? wire::encode(*owned, reference, limits)
                           : std::expected<void, wire::EncodeError>{std::unexpected(owned.error())};
  REQUIRE(direct.has_value() == encoded.has_value());
  CHECK(streamed == reference);
  if (!direct)
    CHECK(direct.error() == encoded.error());
  return direct.has_value();
}

template <std::size_t N>
void require_structural_error(const std::array<std::byte, N>& bytes, wire::ErrorCode code) {
  std::array<std::uint32_t, N> scratch{};
  check_error_code(wire::validate_raw_item_structural(bytes, {N, N, 4U}, {.key_offsets = scratch}),
                   code);
}

void check_adjacent_splits(wire::ByteView encoded, auto check) {
  for (std::size_t split = 0U; split <= encoded.size(); ++split) {
    CAPTURE(split);
    check(wire::ByteSegments{encoded.first(split), encoded.subspan(split)});
  }
}

void check_separate_splits(wire::ByteView encoded, auto check) {
  check_adjacent_splits(encoded, [&](wire::ByteSegments input) {
    const wire::ByteBuffer first(input.first.begin(), input.first.end());
    const wire::ByteBuffer second(input.second.begin(), input.second.end());
    check(wire::ByteSegments{first, second});
  });
}

template <std::size_t Size>
void require_malformed_scalar(const std::array<std::byte, Size>& bytes,
                              const wire::ErrorCode code) {
  const auto limits = test_limits(Size, Size, 4U);
  check_error_code(wire::decode({bytes, {}}, limits), code);
  check_error_code(wire::Reader({bytes, {}}, limits).read_flat(), code);
  check_error_code(wire::validate_raw_item({bytes, {}}, limits), code);
  std::array<std::uint32_t, Size> scratch{};
  check_error_code(wire::validate_raw_item_structural(bytes, limits, {.key_offsets = scratch}),
                   code);
}

template <class Value>
wire::ByteBuffer require_reflected_round_trip(const Value& source) {
  wire::ByteBuffer encoded;
  REQUIRE(cbor::encode(source, encoded, test_limits(128U)).has_value());
  const auto decoded = cbor::decode<Value>({encoded, {}}, test_limits(128U));
  REQUIRE(decoded.has_value());
  CHECK(*decoded == source);
  return encoded;
}

template <class Value>
void check_fixed_encoding(const Value& value, std::span<std::byte> buffer,
                          const wire::ByteBuffer& expected) {
  const auto written = cbor::encode(value, buffer, test_limits(buffer.size()));
  REQUIRE(written.has_value());
  CHECK(std::ranges::equal(buffer.first(*written), expected));
}

[[nodiscard]] consteval bool opaque_fixture_descriptor_is_sealed() {
  bool safe = true;
  std::size_t count = 0U;
  reflect::visit_materialized_members<cbor::test::OpaqueFixture>(
      [&]<class Declaration>(const auto& policy) {
        ++count;
        safe = safe && !requires { Declaration::pointer; } &&
               std::same_as<typename Declaration::member_type, std::uint16_t> &&
               policy.member_name == "mask" && policy.constraint.has_maximum &&
               policy.constraint.maximum == 2047.0;
      });
  return safe && count == 1U;
}

static_assert(opaque_fixture_descriptor_is_sealed());

struct TestCustomMaterializer final {
  template <class Owner, class Reflection>
  [[nodiscard]] consteval std::size_t operator()() const {
    return Reflection::members.size();
  }
};
template <class Owner>
concept PubliclyCustomMaterializable =
    requires { reflect::materialize<Owner>(TestCustomMaterializer{}); };
template <class Owner>
concept PublicRawMaterializationInput = requires {
  reflect::detail::FieldMaterializationInput<Owner>::members;
  reflect::detail::FieldMaterializationInput<Owner>::bases;
  reflect::detail::AllMemberMaterializationInput<Owner>::members;
};
template <class Owner>
concept PublicOpaqueRawMaterializationInput = requires {
  reflect::detail::OpaqueFieldMaterializationInput<Owner>::members;
  reflect::detail::OpaqueFieldMaterializationInput<Owner>::bases;
};
static_assert(PubliclyCustomMaterializable<cbor::test::OpaqueFixtureOwner>);
static_assert(!PubliclyCustomMaterializable<cbor::test::OpaqueFixture>);
static_assert(PublicRawMaterializationInput<cbor::test::OpaqueFixtureOwner>);
static_assert(!PublicRawMaterializationInput<cbor::test::OpaqueFixture>);
static_assert(!PublicOpaqueRawMaterializationInput<cbor::test::OpaqueFixture>);
static_assert(
    std::is_final_v<reflect::detail::FieldMaterializationInput<cbor::test::OpaqueFixtureOwner>>);
static_assert(std::is_final_v<
              reflect::detail::AllMemberMaterializationInput<cbor::test::OpaqueFixtureOwner>>);
static_assert(
    std::is_final_v<reflect::detail::OpaqueFieldMaterializationInput<cbor::test::OpaqueFixture>>);
static_assert(reflect::opaque_relation_storage_shape_is_valid<cbor::test::OpaqueFixture>(0x07ffU));
static_assert(!reflect::opaque_relation_storage_shape_is_valid<cbor::test::OpaqueFixture>(0x0800U));
using CborObjectLayout = cbor::implementation::detail::ObjectLayout;
template <class Owner, CborObjectLayout Layout, bool Materialize = true>
concept PublicRawCborAppend =
    requires(const Owner& source,
             std::conditional_t<Materialize,
                                std::conditional_t<Layout == CborObjectLayout::Named,
                                                   wire::Value::Object, wire::Value::Array>,
                                std::monostate>& object,
             std::optional<wire::EncodeError>& failure) {
      cbor::implementation::detail::append_reflected_object_fields<Layout, Materialize>(
          source, object, failure, nullptr, 0U);
    };
template <class Owner>
concept PublicRawCborValueDecode =
    requires(Owner& destination, const cbor::RecordMatches<Owner>& matches, std::size_t& index,
             std::optional<wire::DecodeError>& failure) {
      cbor::implementation::detail::decode_reflected_object_fields(destination, matches, index,
                                                                   failure);
    };
template <class Owner>
concept PublicRawCborProjectedDecode = requires(Owner& destination, wire::Reader& reader) {
  cbor::implementation::detail::decode_projected_member(destination, reader, 0U,
                                                        std::string_view{});
};
template <class Owner>
concept PublicRawCborFixedEncode = requires(const Owner& source, cbor::FixedCborEncoder& writer) {
  cbor::implementation::detail::encode_fixed_object_fields(writer, source);
};
using OpaqueFixture = cbor::test::OpaqueFixture;
using OpaqueFixtureOwner = cbor::test::OpaqueFixtureOwner;
static_assert(PublicRawCborAppend<OpaqueFixtureOwner, CborObjectLayout::Named>);
static_assert(PublicRawCborAppend<OpaqueFixtureOwner, CborObjectLayout::Positional>);
static_assert(PublicRawCborValueDecode<OpaqueFixtureOwner>);
static_assert(PublicRawCborProjectedDecode<OpaqueFixtureOwner>);
static_assert(PublicRawCborFixedEncode<OpaqueFixtureOwner>);
static_assert(!PublicRawCborAppend<OpaqueFixture, CborObjectLayout::Named>);
static_assert(!PublicRawCborAppend<OpaqueFixture, CborObjectLayout::Positional>);
static_assert(PublicRawCborAppend<OpaqueFixtureOwner, CborObjectLayout::Named, false>);
static_assert(PublicRawCborAppend<OpaqueFixtureOwner, CborObjectLayout::Positional, false>);
static_assert(!PublicRawCborAppend<OpaqueFixture, CborObjectLayout::Named, false>);
static_assert(!PublicRawCborAppend<OpaqueFixture, CborObjectLayout::Positional, false>);
template <class T>
concept AcceptsMatchedRecord = requires { typename cbor::RecordMatches<T>; };
template <class Destination, class Source>
concept AcceptsRecordSlots = requires(const cbor::RecordMatches<Source>& matches) {
  cbor::decode_record_matches<Destination>(matches);
};
using BorrowedPair = cbor::test::BorrowedPair;
static_assert(AcceptsRecordSlots<BorrowedPair, BorrowedPair>);
static_assert(!AcceptsRecordSlots<BorrowedPair, OpaqueFixtureOwner>);
static_assert(!AcceptsRecordSlots<OpaqueFixtureOwner, BorrowedPair>);
static_assert(AcceptsMatchedRecord<OpaqueFixtureOwner>);
static_assert(!AcceptsMatchedRecord<OpaqueFixture>);
static_assert(!PublicRawCborValueDecode<OpaqueFixture>);
static_assert(!PublicRawCborProjectedDecode<OpaqueFixture>);
static_assert(!PublicRawCborFixedEncode<OpaqueFixture>);

[[nodiscard]] std::size_t flat_item_count(const wire::FlatValue& value) {
  std::size_t result = 0U;
  value.visit([&]<class Leaf>(const Leaf& leaf) {
    using Type = std::remove_cvref_t<Leaf>;
    if constexpr (requires(const Type& values) {
                    values.begin();
                    values.end();
                  } && !std::same_as<Type, std::string> && !std::same_as<Type, wire::ByteBuffer>) {
      result = leaf.size();
    }
  });
  return result;
}

struct InheritedCborBase {
  MMLTK_MINIMUM(std::int32_t, 1) MMLTK_MAXIMUM(std::int32_t, 9) std::int32_t inherited_limit = 4;
  bool operator==(const InheritedCborBase&) const = default;
};

struct InheritedCbor final : InheritedCborBase {
  std::uint32_t derived_count = 2U;
  MMLTK_MAXIMUM(std::uint16_t, 9U) std::optional<std::uint16_t> optional_count;
  bool operator==(const InheritedCbor&) const = default;
};

struct InheritedRecords {
  MMLTK_MAX_ITEMS(1U) std::vector<InheritedCbor> rows;
  bool operator==(const InheritedRecords&) const = default;
};

struct DuplicateCborBase {
  std::int32_t duplicate = 1;
};

struct DuplicateCbor final : DuplicateCborBase {
  std::int32_t duplicate = 2;
};
MMLTK_REFLECT_FIELDS(InheritedCborBase)
MMLTK_REFLECT_FIELDS(InheritedCbor)
MMLTK_REFLECT_FIELDS(InheritedRecords)
MMLTK_REFLECT_FIELDS(DuplicateCborBase)
MMLTK_REFLECT_FIELDS(DuplicateCbor)

struct ProjectedKeyEnvelope {
  using Choice = std::variant<bool, InheritedCbor, int>;
  InheritedCbor nested;
  Choice choice;
  MMLTK_MAX_BYTES(8U) MMLTK_MAX_ITEMS(8U) wire::FlatValue payload;
  bool operator==(const ProjectedKeyEnvelope&) const = default;
};
MMLTK_REFLECT_FIELDS(ProjectedKeyEnvelope)

struct ProjectedBuffers {
  std::array<std::byte, 2U> fixed{};
  MMLTK_MAX_BYTES(2U) std::vector<std::uint8_t> bytes;
  MMLTK_MAX_BYTES(4U) MMLTK_MAX_ITEMS(1U) wire::FlatValue payload;
  bool operator==(const ProjectedBuffers&) const = default;
};
MMLTK_REFLECT_FIELDS(ProjectedBuffers)

TEST_CASE("projected CBOR reports nested required members and expected variant keys",
          "[frameworks][serialization][reflection]") {
  using Choice = ProjectedKeyEnvelope::Choice;
  const auto decode_object = [](wire::Value::Object object) {
    wire::ByteBuffer encoded;
    REQUIRE(wire::encode(wire::Value(std::move(object)), encoded, test_limits(256U)));
    return cbor::decode<ProjectedKeyEnvelope>({encoded, {}}, test_limits(256U));
  };
  const auto missing = decode_object({{"nested", wire::Value(wire::Value::Object{})}});
  check_error_code(missing, wire::ErrorCode::UnknownKey);
  CHECK(missing.error().path == "nested.inherited_limit");
  CHECK(missing.error().offset == 0U);
  const auto variant = cbor::reflected_value(Choice{InheritedCbor{}});
  REQUIRE(variant);
  const auto& envelope = std::get<wire::Value::Object>(variant->storage);
  for (const std::size_t key_index : {0U, 1U}) {
    auto fields = envelope;
    fields[key_index].first = "wrong";
    const auto wrong = decode_object({{"choice", wire::Value(std::move(fields))}});
    check_error_code(wrong, wire::ErrorCode::TypeMismatch);
    CHECK(wrong.error().path == (key_index == 0U ? "choice.kind" : "choice.payload"));
    CHECK(wrong.error().offset == 0U);
  }
  const auto check_splits = []<class T>(const wire::Value& input,
                                        const std::expected<T, wire::DecodeError>& expected) {
    wire::ByteBuffer encoded;
    REQUIRE(wire::encode(input, encoded, test_limits(256U)));
    check_separate_splits(encoded, [&](wire::ByteSegments bytes) {
      const auto decoded = cbor::decode<T>(bytes, test_limits(encoded.size(), 256U, 2U));
      REQUIRE(decoded.has_value() == expected.has_value());
      if (expected) {
        CHECK(*decoded == *expected);
      } else {
        CHECK(decoded.error().code == expected.error().code);
        CHECK(decoded.error().path == expected.error().path);
        CHECK(decoded.error().offset == expected.error().offset);
      }
    });
  };
  using Outcome = std::expected<Choice, wire::DecodeError>;
  const auto& inherited = envelope.at(1U).second;
  const auto check_choice = [&](const std::string& kind, wire::Value payload,
                                const Outcome& ordinary, const Outcome& projected) {
    CAPTURE(kind);
    const wire::Value choice(
        wire::Value::Object{{"kind", wire::Value(kind)}, {"payload", std::move(payload)}});
    check_splits(choice, ordinary);
    const wire::Value wrapped(
        wire::Value::Object{{"choice", choice}, {"nested", inherited}, {"payload", wire::Value{}}});
    check_splits(wrapped, projected.transform([](const Choice& selected) {
      return ProjectedKeyEnvelope{{}, selected, {}};
    }));
  };
  const auto failure = [](wire::ErrorCode code, std::string path, std::size_t offset = 0U) {
    return std::unexpected(wire::DecodeError{code, offset, std::move(path)});
  };
  check_choice("bool", wire::Value(true), Choice{true}, Choice{true});
  check_choice("int", wire::Value(std::int64_t{-512}), Choice{-512}, Choice{-512});
  const auto unknown = failure(wire::ErrorCode::UnknownKey, "choice.kind");
  check_choice("other", wire::Value(false), failure(wire::ErrorCode::UnknownKey, "kind"), unknown);
  const auto mismatch = failure(wire::ErrorCode::TypeMismatch, "payload");
  check_choice("bool", wire::Value(std::uint64_t{1U}), mismatch,
               failure(wire::ErrorCode::TypeMismatch, "choice.payload"));
  // Ordinary decoding admits allocations by the preceding kind. Projection
  // selects the alternative first, then checks allocation on an untagged path.
  check_choice("other", wire::Value(std::string("bad")),
               failure(wire::ErrorCode::LimitExceeded, "payload", 21U), unknown);
  check_choice("bool", wire::Value(std::string("bad")), mismatch,
               failure(wire::ErrorCode::LimitExceeded, "choice.payload", 28U));
  const auto refused_object = failure(wire::ErrorCode::LimitExceeded, "choice.payload", 37U);
  check_choice("InheritedCbor", wire::Value(wire::Value::Object{}),
               failure(wire::ErrorCode::UnknownKey, "payload.inherited_limit"), refused_object);
  check_choice("InheritedCbor", inherited, Choice{InheritedCbor{}}, refused_object);
  // The ordinary allocation guard counts the two direct declarations even
  // when the optional member brings the flattened object to three fields.
  auto extra_member = std::get<wire::Value::Object>(inherited.storage);
  extra_member.emplace_back("optional_count", wire::Value(std::uint64_t{3U}));
  check_choice("InheritedCbor", wire::Value(std::move(extra_member)),
               failure(wire::ErrorCode::LimitExceeded, "payload", 29U), refused_object);
}

TEST_CASE(
    "reflected CBOR flattens inherited members base first and enforces the complete object "
    "contract",
    "[frameworks][serialization][reflection][inheritance]") {
  constexpr std::array<std::string_view, 3U> names{"inherited_limit", "derived_count",
                                                   "optional_count"};
  STATIC_REQUIRE(reflect::record_field_count<InheritedCbor>() == names.size());
  STATIC_REQUIRE(reflect::record_field_names<InheritedCbor>() == names);
  STATIC_REQUIRE(cbor::reflected_cbor_member_count<InheritedCbor>() == names.size());
  InheritedCbor source;
  source.inherited_limit = 7;
  source.derived_count = 5U;
  // CLEANUP-IGNORE: Inheritance and opaque-relation projection independently inspect their two-field object representation before different field oracles.
  const auto reflected = cbor::reflected_value(source);
  REQUIRE(reflected.has_value());
  const auto& object = std::get<wire::Value::Object>(reflected->storage);
  REQUIRE(object.size() == 2U);
  CHECK(object[0].first == "inherited_limit");
  CHECK(object[1].first == "derived_count");
  for (const auto optional : {std::optional<std::uint16_t>{}, std::optional<std::uint16_t>{6U}}) {
    auto input = source;
    input.optional_count = optional;
    const auto named = require_reflected_round_trip(input);
    std::array<std::byte, 128U> buffer{};
    check_fixed_encoding(input, buffer, named);
    const auto positional = cbor::reflected_transport_value(input);
    REQUIRE(positional.has_value());
    const auto& fields = std::get<wire::Value::Array>(positional->storage);
    REQUIRE(fields.size() == names.size());
    CHECK(fields[0] == object[0].second);
    CHECK(fields[1] == object[1].second);
    if (!optional)
      CHECK(std::holds_alternative<std::monostate>(fields[2].storage));
    CHECK(fields.back() == (optional ? wire::Value(std::uint64_t{6U}) : wire::Value{}));
    const std::array compact{std::byte{0x83}, std::byte{7}, std::byte{5},
                             optional ? std::byte{6} : std::byte{0xf6}};
    cbor::FixedCborEncoder writer(buffer);
    REQUIRE(cbor::encode_compact(writer, input));
    CHECK(std::ranges::equal(std::span(buffer).first(writer.size()), compact));
    InheritedCbor decoded;
    if (!optional)
      decoded.optional_count = 9U;
    REQUIRE(cbor::decode_compact_into(decoded, {compact, {}}, test_limits(buffer.size())));
    CHECK(decoded == input);
  }
  const std::array invalid_slot{std::byte{0x83}, std::byte{7}, std::byte{5}, std::byte{10}};
  InheritedCbor refused;
  CHECK_FALSE(cbor::decode_compact_into(refused, {invalid_slot, {}}, test_limits(128U)));
  require_reflected_round_trip(InheritedRecords{{source}});
  wire::ByteBuffer oversized;
  REQUIRE(wire::encode(wire::Value(wire::Value::Object{
                         {"rows", wire::Value(wire::Value::Array{*reflected, *reflected})}}),
                       oversized, test_limits(128U)));
  check_error_code(cbor::decode<InheritedRecords>({oversized, {}}, test_limits(128U)),
                   wire::ErrorCode::LimitExceeded);
  const auto decode_wire_object = [](const wire::Value& value) {
    wire::ByteBuffer object_bytes;
    REQUIRE(wire::encode(value, object_bytes, test_limits(128U)).has_value());
    return cbor::decode<InheritedCbor>({object_bytes, {}}, test_limits(128U));
  };
  const wire::Value missing_inherited(
      wire::Value::Object{{"derived_count", wire::Value(std::uint64_t{5U})}});
  const auto missing = decode_wire_object(missing_inherited);
  check_error_code(missing, wire::ErrorCode::UnknownKey);
  CHECK(missing.error().path == "inherited_limit");
  const wire::Value unknown_member(wire::Value::Object{
    {"inherited_limit", wire::Value(std::int64_t{7})},
    {"derived_count", wire::Value(std::uint64_t{5U})},
    {"unknown", wire::Value(true)},
  });
  const auto unknown = decode_wire_object(unknown_member);
  check_error_code(unknown, wire::ErrorCode::UnknownKey);
  CHECK(unknown.error().path == "unknown");
  const wire::Value invalid_inherited(wire::Value::Object{
    {"inherited_limit", wire::Value(std::int64_t{10})},
    {"derived_count", wire::Value(std::uint64_t{5U})},
  });
  const auto invalid = decode_wire_object(invalid_inherited);
  check_error_code(invalid, wire::ErrorCode::LimitExceeded);
  CHECK(invalid.error().path == "inherited_limit");
  // The owned path must enforce the same contract without wire-reader guards.
  const auto check_owned = [&](wire::Value::Object fields, const bool valid,
                               const std::optional<std::uint16_t> optional = {}) {
    InheritedCbor destination = source;
    destination.derived_count = 91U;
    destination.optional_count = 8U;
    const auto before = destination;
    const wire::Value value(std::move(fields));
    const auto result = cbor::decode_into(destination, value);
    REQUIRE(result.has_value() == valid);
    auto expected = source;
    expected.optional_count = optional;
    CHECK(destination == (valid ? expected : before));
    if (valid) {
      const auto decoded = decode_wire_object(value);
      REQUIRE(decoded.has_value());
      CHECK(*decoded == expected);
    }
  };
  const wire::Value::Object reverse{
    {"derived_count", wire::Value(std::uint64_t{5U})},
    {"inherited_limit", wire::Value(std::int64_t{7})},
  };
  check_owned(reverse, true);  // Omitted optional clears a previously populated destination.
  auto explicit_null = reverse;
  explicit_null.insert(explicit_null.begin(), {"optional_count", wire::Value{}});
  check_owned(std::move(explicit_null), true);
  auto optional_present = reverse;
  optional_present.emplace_back("optional_count", wire::Value(std::uint64_t{6U}));
  check_owned(optional_present, true, 6U);
  optional_present.back().second = wire::Value(std::uint64_t{10U});
  check_owned(std::move(optional_present), false);
  for (const auto& malformed : {missing_inherited, unknown_member, invalid_inherited}) {
    check_owned(std::get<wire::Value::Object>(malformed.storage), false);
  }
  auto duplicate = reverse;
  duplicate.emplace_back("inherited_limit", wire::Value(std::int64_t{7}));
  check_owned(std::move(duplicate), false);
  auto required_null = reverse;
  required_null[1].second = wire::Value{};
  check_owned(std::move(required_null), false);
  InheritedCbor invalid_source;
  invalid_source.inherited_limit = 0;
  invalid_source.derived_count = 5U;
  wire::ByteBuffer rejected_bytes;
  const auto rejected_encode = cbor::encode(invalid_source, rejected_bytes, test_limits(128U));
  check_error_code(rejected_encode, wire::ErrorCode::LimitExceeded);
  CHECK(rejected_encode.error().path == "inherited_limit");
  CHECK(rejected_bytes.empty());
}

TEST_CASE(
    "named object validation retains declaration order across shuffled and conflicting fields",
    "[frameworks][serialization][reflection]") {
  const auto check = [](wire::Value::Object fields, wire::ErrorCode code, std::string_view path) {
    InheritedCbor destination;
    destination.derived_count = 91U;
    destination.optional_count = 8U;
    const auto before = destination;
    const wire::Value input(std::move(fields));
    const auto input_before = input;
    const auto result = cbor::decode_into(destination, input);
    check_error_code(result, code);
    CHECK(result.error().path == path);
    CHECK(result.error().offset == 0U);
    CHECK(destination == before);
    CHECK(input == input_before);
    if (path != "unknown_first") {
      cbor::RecordMatches<InheritedCbor> matches{};
      for (const auto& [name, value] : std::get<wire::Value::Object>(input.storage)) {
        std::size_t ordinal;
        if (name == "inherited_limit")
          ordinal = 0;
        else if (name == "derived_count")
          ordinal = 1;
        else if (name == "optional_count")
          ordinal = 2;
        else
          continue;
        const auto* first = matches[ordinal].value;
        CHECK(matches.capture(ordinal, value) == (first == nullptr));
        CHECK(matches[ordinal].value == (first ? first : &value));
      }
      const auto gathered = cbor::decode_record_matches<InheritedCbor>(matches);
      check_error_code(gathered, code);
      CHECK(gathered.error().path == path);
      CHECK(input == input_before);
    }
  };
  const wire::Value::Object valid{{"optional_count", wire::Value(std::uint64_t{6})},
                                  {"derived_count", wire::Value(std::uint64_t{5})},
                                  {"inherited_limit", wire::Value(std::uint64_t{7})}};
  for (const bool duplicate_first : {false, true}) {
    auto fields = valid;
    fields.insert(duplicate_first ? fields.begin() : fields.end(),
                  {"derived_count", wire::Value{}});
    if (duplicate_first) {
      fields.back().second = wire::Value(std::uint64_t{10});
      // An invalid earlier base still wins over an earlier input duplicate.
      check(fields, wire::ErrorCode::LimitExceeded, "inherited_limit");
      fields.back().second = wire::Value(std::uint64_t{7});
    }
    check(fields, wire::ErrorCode::DuplicateKey, "derived_count");
    fields.erase(std::ranges::find_if(
        fields, [](const auto& field) { return field.first == "inherited_limit"; }));
    check(fields, wire::ErrorCode::UnknownKey, "inherited_limit");
  }
  auto fields = valid;
  fields.insert(fields.begin(), {"unknown_first", wire::Value{}});
  fields.emplace_back("unknown_last", wire::Value{});
  check(fields, wire::ErrorCode::UnknownKey, "unknown_first");
  fields[1].second = wire::Value(std::string("malformed optional"));
  check(fields, wire::ErrorCode::TypeMismatch, "optional_count");
  fields.emplace_back("optional_count", wire::Value{});
  check(fields, wire::ErrorCode::DuplicateKey, "optional_count");
  fields.emplace_back("inherited_limit", wire::Value{});
  check(fields, wire::ErrorCode::DuplicateKey, "inherited_limit");
}

TEST_CASE("borrowed record slots and reader projections preserve scalar admission",
          "[frameworks][serialization][reflection]") {
  using Code = wire::ErrorCode;
  using Choice = cbor::test::MeasurementChoice;
  const auto compare = []<class T>(T initial, wire::Value source, Code named, Code projected) {
    auto destination = initial;
    check_error_code(cbor::decode_into(destination, source), named);
    CHECK(destination == initial);
    wire::ByteBuffer encoded;
    REQUIRE(wire::encode(source, encoded, test_limits(128U)));
    wire::Reader reader({encoded}, test_limits(128U));
    const auto decoded = cbor::implementation::detail::decode_projected<T>(reader, 0U);
    check_error_code(decoded, projected);
    CHECK(decoded.error().path.empty());
  };
  compare(std::byte{7}, wire::Value(std::int64_t{-1}), Code::Overflow, Code::TypeMismatch);
  compare(std::byte{7}, wire::Value(std::uint64_t{256}), Code::Overflow, Code::Overflow);
  compare(std::uint16_t{7}, wire::Value(std::int64_t{-1}), Code::Overflow, Code::Overflow);
  compare(0.5F, wire::Value(std::uint64_t{16777217}), Code::Overflow, Code::Overflow);
  compare(Choice::Second, wire::Value(std::string("Other")), Code::UnknownKey, Code::UnknownKey);
  compare(Choice::Second, wire::Value(true), Code::TypeMismatch, Code::TypeMismatch);
  const wire::Value id(std::uint64_t{5}), count(std::uint64_t{4}), absent {};
  cbor::RecordMatches<InheritedCbor> fields{};
  CHECK_FALSE(fields.capture(3U, count));
  REQUIRE(fields.capture(0U, id));
  REQUIRE(fields.capture(1U, count));
  for (auto present : {false, true}) {
    if (present)
      REQUIRE(fields.capture(2U, absent));
    const auto result = cbor::decode_record_matches<InheritedCbor>(fields);
    REQUIRE(result);
    CHECK(result->inherited_limit == 5);
    CHECK(result->derived_count == 4U);
    CHECK_FALSE(result->optional_count);
  }
  const auto overrides = cbor::reflected_value(OpaqueFixture{});
  REQUIRE(overrides);
  cbor::RecordMatches<OpaqueFixtureOwner> nested{};
  REQUIRE(nested.capture(0U, id));
  REQUIRE(nested.capture(1U, *overrides));
  const auto owner = cbor::decode_record_matches<OpaqueFixtureOwner>(nested);
  REQUIRE(owner);
  CHECK(owner->value == 5U);
  CHECK(owner->overrides == OpaqueFixture{});
}

TEST_CASE("opaque named values preserve ordered admission and nested error precedence",
          "[frameworks][serialization][opaque]") {
  for (const bool known_first : {false, true}) {
    wire::Value::Object fields{{"unknown", wire::Value{}}, {"mask", wire::Value(std::uint64_t{1})}};
    if (known_first)
      std::ranges::reverse(fields);
    OpaqueFixtureOwner destination;
    destination.value = 73U;
    const auto before = destination;
    const wire::Value input(wire::Value::Object{{"overrides", wire::Value(std::move(fields))},
                                                {"value", wire::Value(std::uint64_t{19})}});
    const auto result = cbor::decode_into(destination, input);
    check_error_code(result, wire::ErrorCode::UnknownKey);
    CHECK(result.error().path == (known_first ? "overrides.unknown" : "overrides.mask"));
    CHECK(result.error().offset == 0U);
    CHECK(destination == before);
  }
}

TEST_CASE("declaration annotations preserve typed bounds through CBOR and JSON", bounds_tags) {
  using cbor::test::DeclarationBounds;
  constexpr std::size_t path_limit = reflect::kMaximumPathBytes;
  const auto limits = test_limits(16U * 1024U);
  std::array<std::byte, 16U * 1024U> scratch{};
  const auto check = [&](const DeclarationBounds& source, const bool valid) {
    wire::ByteBuffer encoded;
    const auto status = cbor::encode(source, encoded, limits);
    REQUIRE(status.has_value() == valid);
    if (valid) {
      const auto decoded = cbor::decode<DeclarationBounds>({encoded, {}}, limits);
      REQUIRE(decoded);
      CHECK(*decoded == source);
      const auto json = cbor::reflected_json(source, scratch, limits).dump();
      CHECK(cbor::decode_reflected_json<DeclarationBounds>(json, limits) == source);
    } else {
      CHECK(status.error().code == wire::ErrorCode::LimitExceeded);
      CHECK_THROWS(cbor::reflected_json(source, scratch, limits));
    }
  };
  DeclarationBounds source;
  check(source, true);
  source.paths.emplace();
  check(source, true);
  source.text = "abcd";
  source.paths = std::vector<std::filesystem::path>{"abcd", "efgh"};
  source.directory = std::string(path_limit, 'p');
  source.original = std::string(path_limit, 's');
  source.fraction = 1.0;
  check(source, true);
  source.text.clear();
  check(source, false);
  source.text = "abcde";
  check(source, false);
  source.text = "abcd";
  source.paths->push_back("i");
  check(source, false);
  source.paths->pop_back();
  source.paths->front() = "abcde";
  check(source, false);
  source.paths->front() = "abcd";
  source.directory += "x";
  check(source, false);
  source.directory = std::string(path_limit, 'p');
  source.original.push_back('x');
  check(source, false);
  source.original.pop_back();
  source.fraction = std::numeric_limits<double>::infinity();
  check(source, false);
  source.fraction = 2.0;
  check(source, false);
  source.fraction = -1.0;
  check(source, false);
  source.fraction = 0.0;
  check(source, true);
}

TEST_CASE(
    "reflected text sequences bound each leaf and reject oversized paths before materialization",
    bounds_tags) {
  using namespace cbor::test;
  STATIC_REQUIRE(kPathsFullBytes == 18U);
  STATIC_REQUIRE(kTextContainersFullBytes == 55U);
  BoundPaths paths{{"abcd", "efgh"}};
  wire::ByteBuffer encoded;
  REQUIRE(cbor::encode(paths, encoded, test_limits(kPathsFullBytes)));
  CHECK(encoded.size() == kPathsFullBytes);
  auto decoded = cbor::decode<BoundPaths>({encoded, {}}, test_limits(kPathsFullBytes));
  REQUIRE(decoded);
  CHECK(decoded->paths == paths.paths);
  const bool excess_items = GENERATE(false, true);
  paths.paths = excess_items ? std::vector<std::filesystem::path>{"a", "b", "c"}
                             : std::vector<std::filesystem::path>{"abcde"};
  CHECK_FALSE(cbor::encode(paths, encoded, test_limits(1024U)));
  wire::Value::Array raw_paths;
  for (const auto& path : paths.paths)
    raw_paths.emplace_back(path.native());
  wire::ByteBuffer invalid;
  REQUIRE(
      wire::encode(wire::Value(wire::Value::Object{{"paths", wire::Value(std::move(raw_paths))}}),
                   invalid, test_limits(1024U)));
  auto rejected = cbor::decode<BoundPaths>({invalid, {}}, test_limits(1024U));
  REQUIRE_FALSE(rejected);
  CHECK(rejected.error().code == wire::ErrorCode::LimitExceeded);
  CHECK(rejected.error().path == "paths");
  std::array<std::string, 2U> borrowed{"abcd", "efgh"};
  BoundTextContainers containers{{"abcd", "efgh"}, {"abcd", "efgh"}, borrowed};
  REQUIRE(cbor::encode(containers, encoded, test_limits(kTextContainersFullBytes)));
  CHECK(encoded.size() == kTextContainersFullBytes);
  for (auto* leaf : {&containers.fixed[0], &containers.local[0], &borrowed[0]}) {
    leaf->push_back('x');
    CHECK_FALSE(cbor::encode(containers, encoded, test_limits(1024U)));
    leaf->pop_back();
  }
}

TEST_CASE("reflected structural bounds retain inherited fields and declaration owned bytes",
          bounds_tags) {
  using namespace cbor::test;
  STATIC_REQUIRE(kLeafMembers == 4U);
  // One map head, inherited uint16, 24-byte text, three fixed bytes,
  // and the optional payload's null alternative. Dynamic payload bytes
  // (including their own heads) belong to the caller's aggregate budget.
  STATIC_REQUIRE(kLeafStructuralBytes == 57U);
  STATIC_REQUIRE(kLeafFullBytes == 257U);
  STATIC_REQUIRE(kFlatFullBytes == 25U);
  STATIC_REQUIRE(kFlatStructuralBytes == kFlatFullBytes);
  STATIC_REQUIRE(cbor::reflected_maximum_cbor_bytes<std::array<std::byte, 24U>>() == 26U);
  STATIC_REQUIRE(cbor::reflected_structural_cbor_bytes<wire::Value>(123U) == 123U);
  BoundLeaf leaf;
  const auto verify = [&leaf](const std::size_t payload_budget) {
    const auto measured = check_named_size(
        leaf, kLeafFullBytes, cbor::reflected_structural_cbor_bytes<BoundLeaf>(payload_budget));
    CHECK(measured <= kLeafFullBytes);
  };
  verify(0U);
  leaf.id = std::numeric_limits<std::uint16_t>::max();
  leaf.text.assign(24U, 'x');
  leaf.bytes.fill(std::byte{0xff});
  verify(0U);
  leaf.payload = wire::Value{};
  verify(1U);
  leaf.payload = wire::Value(wire::Value::Array{});
  verify(1U);
  leaf.payload = wire::Value(std::numeric_limits<std::uint64_t>::max());
  verify(9U);
  // MaxItems=1 keeps the unchanged full-mode dynamic bound linear:
  // each level adds one map head and a one-byte key, ending in uint64.
  for (std::size_t depth = 0U; depth < wire::kMaximumNestingDepth; ++depth) {
    if (depth + 1U == wire::kMaximumNestingDepth)
      verify(9U + depth * 3U);
    leaf.payload = wire::Value(wire::Value::Object{{"x", std::move(*leaf.payload)}});
  }
  const auto payload_size = cbor::measure(*leaf.payload, test_limits(kLeafFullBytes));
  REQUIRE(payload_size);
  CHECK(*payload_size == 201U);
  // The standalone payload reaches the wire nesting ceiling. The enclosing
  // reflected object consumes another level and must still reject it.
  wire::ByteBuffer rejected;
  CHECK_FALSE(cbor::encode(leaf, rejected, test_limits(kLeafFullBytes)));
  leaf.payload.reset();
  leaf.text.push_back('x');
  CHECK_FALSE(cbor::encode(leaf, rejected, test_limits(kLeafFullBytes)));
  BoundFlat flat;
  for (const wire::Value& source :
       {wire::Value{}, wire::Value(wire::Value::Array{}),
        wire::Value(wire::Value::Array{wire::Value(std::numeric_limits<std::uint64_t>::max()),
                                       wire::Value(std::numeric_limits<std::uint64_t>::max())})}) {
    auto projected =
        wire::FlatValue::from_value(source, {.max_bytes = 4U, .max_items = 2U, .max_depth = 1U});
    REQUIRE(projected);
    flat.flat = std::move(*projected);
    check_named_size(flat, kFlatFullBytes, kFlatStructuralBytes);
  }
}

TEST_CASE("structural accounting propagates through optional containers and variant envelopes",
          bounds_tags) {
  using namespace cbor::test;
  STATIC_REQUIRE(kContainersStructuralBytes == 495U);
  STATIC_REQUIRE(kVariantStructuralBytes == 525U);
  BoundLeaf leaf;
  leaf.id = std::numeric_limits<std::uint16_t>::max();
  leaf.text.assign(24U, 'x');
  leaf.payload = wire::Value(std::numeric_limits<std::uint64_t>::max());
  const std::array<BoundLeaf, 2U> borrowed{leaf, leaf};
  BoundContainers containers;
  const auto verify = [&containers](const std::size_t payload_budget) {
    const BoundVariant source = containers;
    const auto bound = cbor::reflected_structural_cbor_bytes<BoundVariant>(payload_budget);
    check_named_size(source, bound, bound);
  };
  verify(2U);  // Two null wire values; optional reflected values stay structural.
  containers.rows.emplace();
  verify(2U);
  containers.rows->assign(2U, leaf);
  containers.fixed = {leaf, leaf};
  containers.local.push_back(leaf);
  containers.local.push_back(leaf);
  containers.borrowed = borrowed;
  containers.values = {wire::Value(wire::Value::Array{}), wire::Value(wire::Value::Object{})};
  verify(8U * 9U + 2U);
  containers.rows->push_back(leaf);
  wire::ByteBuffer rejected;
  CHECK_FALSE(cbor::encode(containers, rejected, test_limits(1024U)));
}

TEST_CASE("schema agreed transport preserves reflected fields and named persistence",
          "[frameworks][serialization][reflection]") {
  using namespace cbor::test;
  BoundLeaf leaf;
  leaf.id = 65535U;
  leaf.text.assign(24U, 'x');
  leaf.bytes.fill(std::byte{0xff});
  const auto named = cbor::reflected_value(leaf);
  const auto positional = cbor::reflected_transport_value(leaf);
  REQUIRE(named);
  REQUIRE(positional);
  const wire::Value expected(
      wire::Value::Array{wire::Value(std::uint64_t{65535U}), wire::Value(leaf.text),
                         wire::Value(wire::ByteBuffer(3U, std::byte{0xff})), wire::Value{}});
  CHECK(*positional == expected);
  REQUIRE(std::holds_alternative<wire::Value::Object>(named->storage));
  CHECK(std::get<wire::Value::Object>(named->storage).size() == 3U);
  BoundLeaf restored;
  REQUIRE(cbor::decode_into(restored, *named));
  CHECK(restored.id == leaf.id);
  CHECK(restored.text == leaf.text);
  CHECK(restored.bytes == leaf.bytes);
  CHECK_FALSE(restored.payload);
  const std::array<BoundLeaf, 1U> borrowed{leaf};
  BoundContainers containers;
  containers.rows = std::vector<BoundLeaf>{leaf};
  containers.fixed = {leaf, std::nullopt};
  containers.local.push_back(leaf);
  containers.borrowed = borrowed;
  containers.values[0] = wire::Value(wire::Value::Object{{"kept", wire::Value(true)}});
  const auto nested = cbor::reflected_transport_value(containers);
  REQUIRE(nested);
  const auto& fields = std::get<wire::Value::Array>(nested->storage);
  REQUIRE(fields.size() == 5U);
  for (const auto index : {0U, 1U, 2U, 3U}) {
    const auto& rows = std::get<wire::Value::Array>(fields[index].storage);
    REQUIRE_FALSE(rows.empty());
    CHECK(rows.front() == expected);
  }
  CHECK(std::get<wire::Value::Array>(fields.back().storage).front() == containers.values.front());
  const auto variant = cbor::reflected_transport_value(BoundVariant{leaf});
  REQUIRE(variant);
  const auto& envelope = std::get<wire::Value::Object>(variant->storage);
  REQUIRE(envelope.size() == 2U);
  CHECK(envelope[1].second == expected);
  leaf.text.push_back('x');
  CHECK_FALSE(cbor::reflected_transport_value(leaf));
  containers.rows->resize(3U);
  CHECK_FALSE(cbor::reflected_transport_value(containers));
  const auto opaque = cbor::reflected_transport_value(OpaqueFixture{});
  REQUIRE(opaque);
  CHECK(*opaque == *cbor::reflected_value(OpaqueFixture{}));
}

TEST_CASE("direct reflected measurement matches emitted named and transport containers",
          bounds_tags) {
  using namespace cbor::test;
  BoundLeaf leaf;
  check_measurement_boundaries(leaf);
  leaf.id = 65535U;
  leaf.text.assign(24U, 'x');
  leaf.bytes.fill(std::byte{0xff});
  leaf.payload = wire::Value{};
  check_measurement_boundaries(leaf);
  leaf.payload = wire::Value(wire::Value::Array{wire::Value(std::uint64_t{24})});
  check_measurement_boundaries(leaf);
  const std::array<BoundLeaf, 2U> borrowed{leaf, {}};
  BoundContainers containers;
  check_measurement_boundaries(containers);
  containers.rows = std::vector<BoundLeaf>{leaf, {}};
  containers.fixed = {leaf, std::nullopt};
  containers.local.push_back(leaf);
  containers.borrowed = borrowed;
  containers.values = {wire::Value(wire::Value::Object{{"dynamic", wire::Value(true)}}),
                       wire::Value(wire::ByteBuffer(24U, std::byte{0xff}))};
  check_measurement_boundaries(containers);
  check_measurement_boundaries(BoundVariant{containers});
  check_measurement_boundaries(BoundVariant{leaf});
  using Relation = reflect::catalog_provider_relation<OpaqueFixtureProvider>;
  OpaqueFixtureOwner opaque;
  Relation::set(opaque.overrides);
  check_measurement_boundaries(opaque);
  const std::array<std::uint8_t, 3U> bytes{0U, 128U, 255U};
  check_measurement_boundaries(bytes);
  check_measurement_boundaries(std::span(bytes));
  check_measurement_boundaries(std::vector<std::uint8_t>(bytes.begin(), bytes.end()));
  check_measurement_boundaries(std::inplace_vector<std::uint8_t, 3U>{0U, 128U, 255U});
  check_measurement_boundaries(std::optional<std::string>{});
  check_measurement_boundaries(std::optional<std::string>{"present"});
  check_measurement_boundaries(MeasurementChoice::Second);
  check_measurement_boundaries(MeasurementChoice::Alias);
  const auto symbol = cbor::reflected_value(MeasurementChoice::Alias);
  REQUIRE(symbol);
  CHECK(std::get<std::string>(symbol->storage) == "First");
  check_measurement_boundaries(std::monostate{});
  check_measurement_boundaries(std::byte{0xff});
  check_measurement_boundaries(BoundPaths{{"a//b", "////"}});
  for (const std::string_view path :
       {"", "/", "///", "//root///leaf//", "a//./b/../", "relative", "a\\b", "utf8/é/日"}) {
    CAPTURE(path);
    check_measurement_boundaries(std::filesystem::path(path));
  }
  const auto flat_text = wire::FlatValue::text("text", 4U);
  const auto flat_bytes = wire::FlatValue::bytes(std::as_bytes(std::span(bytes)), 4U);
  REQUIRE(flat_text);
  REQUIRE(flat_bytes);
  const std::array flat_leaves{*flat_text,
                               *flat_bytes,
                               wire::FlatValue(-0.0),
                               wire::FlatValue(std::uint64_t{65536}),
                               wire::FlatValue{},
                               wire::FlatValue(false),
                               wire::FlatValue(std::int64_t{-24})};
  const auto flat = wire::FlatValue::array(
      flat_leaves, {.max_bytes = 4U, .max_items = flat_leaves.size(), .max_depth = 1U});
  REQUIRE(flat);
  check_measurement_boundaries(*flat);
  check_measurement_boundaries(BoundFlat{*flat_text});
}

TEST_CASE("direct counts retain canonical integer heads float widths and negative zero",
          bounds_tags) {
  const std::array<std::uint64_t, 12U> integers{
    0U,
    23U,
    24U,
    255U,
    256U,
    65535U,
    65536U,
    0xffffffffU,
    0x100000000ULL,
    std::uint64_t(std::numeric_limits<std::int64_t>::max()),
    std::uint64_t(std::numeric_limits<std::int64_t>::max()) + 1U,
    std::numeric_limits<std::uint64_t>::max()};
  for (const auto value : integers) {
    CAPTURE(value);
    check_measurement_boundaries(value);
    if (value <= std::uint64_t(std::numeric_limits<std::int64_t>::max())) {
      check_measurement_boundaries(static_cast<std::int64_t>(value));
      check_measurement_boundaries(-static_cast<std::int64_t>(value) - 1);
    }
  }
  for (const auto [value, size] : std::array<std::pair<double, std::size_t>, 10U>{
         {{0.0, 3U},
          {-0.0, 3U},
          {1.5, 3U},
          {65504.0, 3U},
          {65536.0, 5U},
          {0x1p-24, 3U},
          {0x1p-25, 5U},
          {static_cast<double>(1.1F), 5U},
          {1.1, 9U},
          {std::numeric_limits<double>::max(), 9U}}}) {
    CAPTURE(value, size);
    check_measurement_boundaries(value);
    const auto count = cbor::measure_transport(value, test_limits(size));
    REQUIRE(count);
    CHECK(*count == size);
  }
  const auto negative_zero = cbor::reflected_transport_value(-0.0);
  REQUIRE(negative_zero);
  wire::ByteBuffer encoded;
  REQUIRE(wire::encode(*negative_zero, encoded, test_limits(3U)));
  CHECK(encoded == wire::ByteBuffer{std::byte{0xf9}, std::byte{0x80}, std::byte{0x00}});
  for (const auto length : {23U, 24U, 255U, 256U, 65535U, 65536U}) {
    CAPTURE(length);
    check_measurement_boundaries(std::string(length, 't'));
    check_measurement_boundaries(wire::ByteBuffer(length, std::byte{0xff}));
    check_measurement_boundaries(std::vector<bool>(length, true));
  }
}

TEST_CASE("direct measurement preserves projection validation before aggregate wire errors",
          bounds_tags) {
  using namespace cbor::test;
  const auto check_failure = [](const auto& source, wire::ErrorCode code, std::string_view path,
                                wire::Limits limits = test_limits(4096U)) {
    for (const bool transport : {false, true}) {
      const auto result = check_measurement_against_encoder(source, limits, transport);
      REQUIRE_FALSE(result);
      CHECK(result.error().code == code);
      CHECK(result.error().path == path);
      CHECK(result.error().offset == 0U);
    }
  };
  const std::string invalid_utf8("\xc0\x80", 2U);
  check_failure(invalid_utf8, wire::ErrorCode::InvalidUtf8, "");
  check_failure(std::filesystem::path(invalid_utf8), wire::ErrorCode::InvalidUtf8, "");
  check_failure(BoundPaths{{"a///b"}}, wire::ErrorCode::LimitExceeded, "paths",
                test_limits(0U, 0U));
  check_failure(std::numeric_limits<double>::infinity(), wire::ErrorCode::InvalidFloat, "",
                test_limits(0U, 0U, 0U));
  check_failure(std::numeric_limits<double>::quiet_NaN(), wire::ErrorCode::InvalidFloat, "");
  check_failure(static_cast<MeasurementChoice>(255U), wire::ErrorCode::Overflow, "",
                test_limits(0U, 0U, 0U));
  const wire::Value duplicate(
      wire::Value::Object{{"same", wire::Value{}}, {"same", wire::Value{}}});
  check_failure(duplicate, wire::ErrorCode::DuplicateKey, "", test_limits(0U, 1U));
  // Root admission precedes duplicate-key validation; map-key items are real items.
  check_failure(duplicate, wire::ErrorCode::LimitExceeded, "", test_limits(4096U, 0U));
  check_failure(wire::Value(wire::Value::Object{{invalid_utf8, wire::Value{}}}),
                wire::ErrorCode::InvalidUtf8, "");
  MeasurementFailures source;
  source.dynamic = duplicate;
  source.numbers = {std::numeric_limits<double>::infinity()};
  check_failure(source, wire::ErrorCode::InvalidFloat, "numbers", test_limits(0U, 0U, 0U));
  check_failure(source, wire::ErrorCode::InvalidFloat, "numbers");
  source.numbers = {};
  source.choice = static_cast<MeasurementChoice>(255U);
  check_failure(source, wire::ErrorCode::LimitExceeded, "choice", test_limits(0U, 0U, 0U));
  source.choice = MeasurementChoice::First;
  source.leaf.text.assign(25U, 'x');
  check_failure(source, wire::ErrorCode::LimitExceeded, "leaf.text", test_limits(0U, 0U, 0U));
  check_failure(BoundVariant{source.leaf}, wire::ErrorCode::LimitExceeded, "payload.text",
                test_limits(0U, 0U, 0U));
  source.leaf.text.clear();
  source.dynamic = wire::Value(invalid_utf8);
  check_failure(source, wire::ErrorCode::InvalidUtf8, "");
  // Dynamic and flat floats fail at the wire stage, so aggregate limits can win.
  source.dynamic = wire::Value(std::numeric_limits<double>::infinity());
  check_failure(source, wire::ErrorCode::InvalidFloat, "");
  check_failure(source, wire::ErrorCode::LimitExceeded, "", test_limits(0U, 0U, 0U));
  check_failure(BoundFlat{wire::FlatValue(std::numeric_limits<double>::infinity())},
                wire::ErrorCode::InvalidFloat, "");
  // A prior wire error cannot mask a later field refusal during projection.
  for (auto header : {&wire::ProjectionEncoder::array, &wire::ProjectionEncoder::object}) {
    wire::CountingEncoder counter(test_limits(8U));
    counter.scalar(std::numeric_limits<double>::infinity(), 0U);
    const auto field = counter.bounded_field(0U, 1U, 0U, [&] {
      (counter.*header)(2U, 0U);
      return std::expected<void, wire::EncodeError>{};
    });
    check_error_code(field, wire::ErrorCode::LimitExceeded);
    check_error_code(counter.finish(), wire::ErrorCode::InvalidFloat);
  }
  BoundLeaf constrained;
  constrained.payload = wire::Value(wire::Value::Array{wire::Value{}, wire::Value{}});
  check_failure(constrained, wire::ErrorCode::LimitExceeded, "payload");
  BoundContainers too_many;
  too_many.rows.emplace(3U);
  check_failure(too_many, wire::ErrorCode::LimitExceeded, "rows");
  DeclarationBounds bounded;
  bounded.fraction = std::numeric_limits<double>::infinity();
  check_failure(bounded, wire::ErrorCode::LimitExceeded, "fraction", test_limits(0U, 0U));
  OpaqueFixtureOwner opaque;
  reflect::catalog_provider_relation<OpaqueFixtureProvider>::set(opaque.overrides, 0x0800U);
  check_failure(opaque, wire::ErrorCode::LimitExceeded, "overrides.mask", test_limits(0U, 0U));
  wire::Value nested;
  for (std::size_t depth = 0U; depth <= wire::kMaximumNestingDepth; ++depth) {
    for (const bool transport : {false, true}) {
      REQUIRE(
          check_measurement_against_encoder(nested, test_limits(4096U, 256U, depth), transport));
      if (depth != 0U)
        REQUIRE_FALSE(check_measurement_against_encoder(
            nested, test_limits(4096U, 256U, depth - 1U), transport));
    }
    nested = wire::Value(wire::Value::Array{std::move(nested)});
  }
  check_failure(nested, wire::ErrorCode::DepthExceeded, "");
}

TEST_CASE("borrowed positional values retain individual declaration and combined graphics limits",
          "[frameworks][serialization][bounds]") {
  const auto compare = [](const auto& product, const auto& source, wire::Limits limits) {
    const cbor::test::BorrowedPair record{};
    const std::array fields{cbor::borrow_transport_value(record.product, product),
                            cbor::borrow_transport_value(record.source, source)};
    const cbor::test::BorrowedPair owned{
      .product = cbor::reflected_transport_value(product).value(),
      .source = cbor::reflected_transport_value(source).value()};
    wire::ByteBuffer streamed;
    return check_borrowed_transport(record, owned, fields, streamed, limits);
  };
  const std::string text(4, 'v');
  const wire::ByteBuffer bytes(4U);
  CHECK(compare(text, bytes, test_limits(11U, 3U, 1U)));
  CHECK_FALSE(compare(text, bytes, test_limits(10U, 3U, 1U)));
  CHECK_FALSE(compare(text, bytes, test_limits(11U, 2U, 1U)));
  CHECK_FALSE(compare(text, bytes, test_limits(11U, 3U, 0U)));
  CHECK_FALSE(compare(text + "x", bytes, test_limits(128U)));
  CHECK_FALSE(compare(text, wire::ByteBuffer(5U), test_limits(128U)));
  CHECK(compare(std::array{text, text},
                wire::Value(wire::Value::Array{wire::Value(bytes), wire::Value(bytes)}),
                test_limits(128U)));
  CHECK_FALSE(compare(std::array{text, text, text}, bytes, test_limits(128U)));
  CHECK_FALSE(
      compare(text, wire::Value(wire::Value::Object{{"large", wire::Value{}}}), test_limits(128U)));
  CHECK_FALSE(
      compare(text, wire::Value(wire::Value::Array{wire::Value(text + "x")}), test_limits(1U)));
}

TEST_CASE("optional borrowed positions preserve declaration bounds and reusable scratch",
          "[frameworks][serialization][bounds]") {
  cbor::test::BoundLeaf record;
  std::vector<std::string> input{"v"};
  const auto binding = cbor::borrow_transport_value(record.payload.emplace(), input);
  std::array fields{binding};
  wire::ByteBuffer streamed(64U, std::byte{0xff});
  const auto capacity = streamed.capacity();
  const auto* allocation = streamed.data();
  const auto limits = test_limits(capacity);
  const auto compare = [&](wire::Limits budget) {
    auto owned = record;
    owned.payload = cbor::reflected_transport_value(input).value();
    return check_borrowed_transport(record, owned, fields, streamed, budget);
  };
  REQUIRE(compare(limits));
  const auto accepted = streamed;
  REQUIRE(compare(test_limits(accepted.size())));
  CHECK_FALSE(compare(test_limits(accepted.size() - 1U)));
  input.emplace_back("w");
  CHECK_FALSE(compare(limits));
  input = {"vw"};
  CHECK_FALSE(compare(test_limits(1U)));
  CHECK(streamed.empty());
  CHECK(streamed.capacity() == capacity);
  cbor::test::BoundLeaf other;
  other.payload.emplace(true);
  REQUIRE(check_borrowed_transport(other, other, fields, streamed, limits));
  other.payload.reset();
  REQUIRE(check_borrowed_transport(other, other, fields, streamed, limits));
  input = {"v"};

  struct Interrupted {
    std::size_t written;
  };

  fields.front().project = [](const void*, auto& writer,
                              std::size_t) -> std::expected<std::monostate, wire::EncodeError> {
    throw Interrupted{writer.finish().value()};
  };
  try {
    static_cast<void>(cbor::encode_transport(record, streamed, limits, fields));
    FAIL("the borrowed projection must propagate its exception");
  } catch (const Interrupted& failure) {
    CHECK(failure.written > 0U);
  }
  CHECK(streamed.empty());
  CHECK(streamed.capacity() == capacity);
  fields.front() = binding;
  REQUIRE(compare(limits));
  CHECK(streamed == accepted);
  CHECK(streamed.data() == allocation);
}

TEST_CASE("borrowed counting rejects payload and map arithmetic beyond size capacity",
          "[frameworks][serialization][bounds]") {
  constexpr auto maximum = std::numeric_limits<std::size_t>::max();
  wire::CountingEncoder full(test_limits(maximum, maximum));
  full.bytes(maximum - 9U, 0U);
  REQUIRE(full.finish());
  CHECK(*full.finish() == maximum);
  full.scalar(true, 0U);
  check_error_code(full.finish(), wire::ErrorCode::LimitExceeded);
  wire::CountingEncoder overflow(test_limits(maximum, maximum));
  overflow.bytes(maximum, 0U);
  check_error_code(overflow.finish(), wire::ErrorCode::LimitExceeded);
  wire::CountingEncoder map(test_limits(maximum, maximum));
  map.object(maximum, 0U);
  check_error_code(map.finish(), wire::ErrorCode::LimitExceeded);
}

TEST_CASE("reflected aggregate budgets reject arithmetic overflow", bounds_tags) {
  using cbor::test::BoundLeaf;
  constexpr auto maximum = std::numeric_limits<std::size_t>::max();
  constexpr auto last_budget = maximum - cbor::test::kLeafStructuralBytes;
  STATIC_REQUIRE(cbor::reflected_structural_cbor_bytes<BoundLeaf>(last_budget) == maximum);
  CHECK_THROWS(cbor::reflected_structural_cbor_bytes<BoundLeaf>(last_budget + 1U));
  CHECK(cbor::implementation::detail::cbor_size_multiply(0U, maximum) == 0U);
  CHECK(cbor::implementation::detail::cbor_size_multiply(maximum, 1U) == maximum);
  CHECK_THROWS(cbor::implementation::detail::cbor_size_multiply(maximum, 2U));
}

TEST_CASE("opaque relation storage remains sealed while every reflected CBOR facade preserves it",
          "[frameworks][serialization][reflection][opaque]") {
  using Fixture = cbor::test::OpaqueFixture;
  using Owner = cbor::test::OpaqueFixtureOwner;
  using Provider = cbor::test::OpaqueFixtureProvider;
  using Relation = reflect::catalog_provider_relation<Provider>;
  Owner source;
  source.value = 19U;
  Relation::set(source.overrides);
  // CLEANUP-IGNORE: Inheritance and opaque-relation projection independently inspect their two-field object representation before different field oracles.
  const auto reflected = cbor::reflected_value(source);
  REQUIRE(reflected.has_value());
  const auto& owner_object = std::get<wire::Value::Object>(reflected->storage);
  REQUIRE(owner_object.size() == 2U);
  const auto& override_object = std::get<wire::Value::Object>(owner_object[1].second.storage);
  REQUIRE(override_object.size() == 1U);
  CHECK(override_object[0].first == "mask");
  CHECK(std::get<std::uint64_t>(override_object[0].second.storage) == 1U);
  const auto regular = require_reflected_round_trip(source);
  Owner decoded_into;
  REQUIRE(cbor::decode_into(decoded_into, *reflected).has_value());
  CHECK(decoded_into == source);
  auto reverse_owner = owner_object;
  std::ranges::reverse(reverse_owner);
  REQUIRE(cbor::decode_into(decoded_into, wire::Value(reverse_owner)));
  CHECK(decoded_into == source);
  for (const wire::Value::Object& fields : {
         wire::Value::Object{},
         wire::Value::Object{{"unknown", wire::Value(std::uint64_t{1U})}},
         wire::Value::Object{{"mask", wire::Value{}}},
         wire::Value::Object{{"mask", wire::Value(std::uint64_t{1U})},
                             {"mask", wire::Value(std::uint64_t{1U})}},
       }) {
    auto malformed = reverse_owner;
    malformed[0].second = wire::Value(fields);
    Owner destination = source;
    destination.value = 71U;
    const auto before = destination;
    const auto result = cbor::decode_into(destination, wire::Value(std::move(malformed)));
    REQUIRE_FALSE(result.has_value());
    CHECK(destination == before);
  }
  const wire::Value missing_override(wire::Value::Object{
    {"owner", wire::Value(wire::Value::Object{
                {"value", wire::Value(std::uint64_t{19U})},
                {"overrides", wire::Value(wire::Value::Object{})},
              })},
    {"payload", wire::Value(std::uint64_t{7U})},
  });
  wire::ByteBuffer missing_bytes;
  REQUIRE(wire::encode(missing_override, missing_bytes, test_limits(128U)));
  const auto missing_projected =
      cbor::decode<cbor::test::OpaqueProjectedEnvelope>({missing_bytes, {}}, test_limits(128U));
  check_error_code(missing_projected, wire::ErrorCode::UnknownKey);
  CHECK(missing_projected.error().path == "owner.overrides.mask");
  CHECK(missing_projected.error().offset == 0U);
  std::array<std::byte, 128U> fixed{};
  check_fixed_encoding(source, fixed, regular);
  STATIC_REQUIRE(cbor::reflected_maximum_cbor_bytes<Fixture>() != 0U);
  const wire::Value invalid_owner(wire::Value::Object{
    {"value", wire::Value(std::uint64_t{19U})},
    {"overrides", wire::Value(wire::Value::Object{
                    {"mask", wire::Value(std::uint64_t{0x0800U})},
                  })},
  });
  Owner preserved = source;
  preserved.value = 27U;
  const auto before_invalid = preserved;
  const auto invalid_regular = cbor::decode_into(preserved, invalid_owner);
  check_error_code(invalid_regular, wire::ErrorCode::LimitExceeded);
  CHECK(invalid_regular.error().path.ends_with("mask"));
  CHECK(preserved == before_invalid);
  const wire::Value projected(wire::Value::Object{
    {"owner", invalid_owner},
    {"payload", wire::Value(std::uint64_t{7U})},
  });
  wire::ByteBuffer projected_bytes;
  REQUIRE(wire::encode(projected, projected_bytes, test_limits(128U)).has_value());
  const auto invalid_projected =
      cbor::decode<cbor::test::OpaqueProjectedEnvelope>({projected_bytes, {}}, test_limits(128U));
  check_error_code(invalid_projected, wire::ErrorCode::LimitExceeded);
  CHECK(invalid_projected.error().path.ends_with("mask"));
}

TEST_CASE("reflected CBOR audit detects duplicate flattened inherited member names",
          "[frameworks][serialization][reflection][inheritance]") {
  STATIC_REQUIRE_FALSE(reflect::unique_record_field_names<DuplicateCbor>());
}

TEST_CASE("bounded_cbor_round_trips_deterministic_maps_and_segmented_input", tags) {
  wire::Value::Object object{
    {"first", wire::Value(std::uint64_t{23})},
    {"bytes", wire::Value(wire::ByteBuffer{std::byte{0}, std::byte{0xff}})},
    {"optional", wire::Value()}};
  wire::Value value(std::move(object));
  wire::ByteBuffer encoded;
  const auto result = wire::encode(value, encoded, test_limits(128U));
  REQUIRE(result.has_value());
  const auto measured = wire::CountingEncoder(test_limits(128U)).measure(value);
  REQUIRE(measured.has_value());
  REQUIRE(*measured == encoded.size());
  const std::size_t split = 5U;
  const auto decoded = wire::decode(
      {std::span(encoded).first(split), std::span(encoded).subspan(split)}, {128U, 32U, 8U});
  REQUIRE(decoded.has_value());
  REQUIRE(std::get<wire::Value::Object>(decoded->storage).at(0).first == "first");
}

TEST_CASE("owned scalar payloads survive every segmented split and input retirement", tags) {
  const ProjectedBuffers buffers{{std::byte{0xaf}, std::byte{}}, {0U, 255U}, wire::FlatValue(true)};
  const auto packet = require_reflected_round_trip(buffers);
  check_separate_splits(packet, [&](wire::ByteSegments input) {
    const auto decoded = cbor::decode<ProjectedBuffers>(input, test_limits(packet.size()));
    REQUIRE(decoded);
    CHECK(*decoded == buffers);
  });
  const std::array byte_string{std::byte{0x42}, std::byte{0}, std::byte{0xff}};
  const auto bytes_limit = test_limits(byte_string.size());
  const auto restored = cbor::decode<std::vector<std::uint8_t>>({byte_string, {}}, bytes_limit);
  REQUIRE(restored);
  CHECK(*restored == buffers.bytes);
  check_error_code(cbor::decode<std::array<std::byte, 1U>>({byte_string, {}}, bytes_limit),
                   wire::ErrorCode::Overflow);
  for (const std::size_t length : {0U, 31U, 257U}) {
    const std::string text(length, 'x');
    const wire::ByteBuffer bytes(length, std::byte{0xa5});
    for (const wire::Value& source :
         {wire::Value(text), wire::Value(bytes), wire::Value(std::string("a\xe2\x82\xac")),
          wire::Value(wire::Value::Array{}),
          wire::Value(wire::Value::Array{wire::Value(text), wire::Value(bytes),
                                         wire::Value(std::int64_t{-17})})}) {
      wire::ByteBuffer encoded;
      REQUIRE(wire::encode(source, encoded, test_limits(2048U)));
      const auto limits = test_limits(encoded.size());
      const auto expected_flat = wire::FlatValue::from_value(
          source, {.max_bytes = 2048U, .max_items = 256U, .max_depth = 4U});
      REQUIRE(expected_flat);
      wire::ByteBuffer input(encoded.size());
      check_adjacent_splits(input, [&](wire::ByteSegments segments) {
        std::ranges::copy(encoded, input.begin());
        const auto decoded = wire::decode(segments, limits);
        const auto flat = wire::Reader(segments, limits).read_flat();
        REQUIRE(decoded);
        REQUIRE(flat);
        std::ranges::fill(input, std::byte{});
        CHECK(*decoded == source);
        CHECK(*flat == *expected_flat);
        // Const projections retain their source and return independent ownership.
        const auto projected = wire::FlatValue::from_value(
            *decoded, {.max_bytes = 2048U, .max_items = 256U, .max_depth = 4U});
        REQUIRE(projected);
        CHECK(*projected == *expected_flat);
        CHECK(*decoded == source);
      });
    }
  }
}

TEST_CASE("borrowed byte payloads alias separate live segments at every split", tags) {
  for (const std::size_t count : {0U, 4U, 24U}) {
    CAPTURE(count);
    wire::ByteBuffer encoded{std::byte{0xf6},
                             count < 24U ? std::byte(0x40U + count) : std::byte{0x58}};
    if (count == 24U)
      encoded.push_back(std::byte{24U});
    const auto payload_offset = encoded.size();
    for (std::size_t index = 0U; index < count; ++index)
      encoded.push_back(std::byte(index * 11U));
    const auto item_end = encoded.size();
    encoded.push_back(std::byte{0xf6});
    check_separate_splits(encoded, [&](const wire::ByteSegments input) {
      struct AllocationProbe {
        mutable std::size_t calls = 0U;
      } probe;
      auto limits = test_limits(encoded.size(), 3U, 0U);
      limits.allocation_policy = {
        .context = &probe,
        .allows = [](const void* context, const wire::AllocationRequest&) noexcept {
          ++static_cast<const AllocationProbe*>(context)->calls;
          return false;
        }};
      wire::Reader reader(input, limits);
      REQUIRE(reader.read_scalar_item(0U));
      const auto payload = reader.borrow_bytes_item(0U);
      REQUIRE(payload);
      CHECK(payload->size() == count);
      const auto first_count = input.first.size() > payload_offset
                                   ? std::min(count, input.first.size() - payload_offset)
                                   : count;
      CHECK(payload->first.size() == first_count);
      CHECK(payload->second.size() == count - first_count);
      const auto expected = std::span(encoded).subspan(payload_offset, count);
      CHECK(std::ranges::equal(payload->first, expected.first(first_count)));
      CHECK(std::ranges::equal(payload->second, expected.subspan(first_count)));
      if (!payload->first.empty()) {
        const auto* const backing =
            input.first.size() > payload_offset
                ? input.first.data() + payload_offset
                : input.second.data() + (payload_offset - input.first.size());
        CHECK(payload->first.data() == backing);
      }
      if (!payload->second.empty())
        CHECK(payload->second.data() == input.second.data());
      CHECK(reader.offset() == item_end);
      CHECK(reader.items_read() == 2U);
      REQUIRE(reader.read_scalar_item(0U));
      CHECK(reader.offset() == encoded.size());
      REQUIRE(reader.finish());
      CHECK(probe.calls == 0U);
    });
  }
}

TEST_CASE("segmented text choices consume exactly one complete item on match or unknown key",
          tags) {
  // Unlike owned text materialization, text choices compare exact protocol bytes.
  for (const std::string& text : {std::string{}, std::string{"ab"}, std::string{"a\xe2\x82\xac"},
                                  std::string{"a\0b", 3U}, std::string{"\xc0\x80", 2U}}) {
    wire::ByteBuffer encoded{std::byte(0x60U + text.size())};
    for (const unsigned char character : text)
      encoded.push_back(std::byte(character));
    const auto item_end = encoded.size();
    encoded.push_back(std::byte{0xf6});
    const std::array<std::string_view, 3U> choices{"other", text, text};
    check_separate_splits(encoded, [&](const wire::ByteSegments input) {
      for (const std::size_t choice_count : std::array<std::size_t, 3U>{0U, 1U, choices.size()}) {
        CAPTURE(choice_count);
        auto limits = test_limits(encoded.size(), 2U, 0U);
        limits.allocation_policy.allows = [](const void*, const wire::AllocationRequest&) noexcept {
          return false;
        };
        wire::Reader reader(input, limits);
        auto scope = reader.enter_path("key");
        const auto choice = reader.read_text_choice(0U, std::span(choices).first(choice_count));
        if (choice_count == choices.size()) {
          REQUIRE(choice);
          CHECK(*choice == 1U);
        } else {
          check_error_code(choice, wire::ErrorCode::UnknownKey);
          CHECK(choice.error().offset == item_end);
          CHECK(choice.error().path == "key");
        }
        CHECK(reader.offset() == item_end);
        CHECK(reader.items_read() == 1U);
        REQUIRE(reader.read_scalar_item(0U));
        CHECK(reader.offset() == encoded.size());
        REQUIRE(reader.finish());
      }
    });
  }
}

TEST_CASE(
    "borrowed strings preserve admission precedence and failure cursors across separate segments",
    tags) {
  struct Failure {
    wire::ByteBuffer encoded;
    wire::ErrorCode code;
    std::size_t offset;
  };

  for (const bool text : {false, true}) {
    const auto major = text ? 0x60U : 0x40U;
    const std::array failures{
      Failure{{}, wire::ErrorCode::UnexpectedEof, 0U},
      Failure{{std::byte(major + 25U), std::byte{1U}}, wire::ErrorCode::UnexpectedEof, 2U},
      Failure{{std::byte(major + 4U), std::byte{'a'}}, wire::ErrorCode::UnexpectedEof, 1U},
      Failure{{std::byte{0x99}}, wire::ErrorCode::TypeMismatch, 1U},
      Failure{
        {std::byte(major + 24U), std::byte{1U}, std::byte{'a'}}, wire::ErrorCode::NonMinimal, 2U},
    };
    for (const auto& failure : failures) {
      check_separate_splits(failure.encoded, [&](const wire::ByteSegments input) {
        // Combined rejections establish byte > depth > item > parsing order.
        for (unsigned rejection = 0U; rejection < 8U; ++rejection) {
          if ((rejection & 1U) != 0U && input.size() == 0U)
            continue;
          CAPTURE(text, rejection, failure.offset);
          auto limits = test_limits(input.size(), (rejection & 4U) != 0U ? 0U : 1U, 0U);
          if ((rejection & 1U) != 0U)
            --limits.max_bytes;
          limits.allocation_policy.allows = [](const void*,
                                               const wire::AllocationRequest&) noexcept {
            return false;
          };
          wire::Reader reader(input, limits);
          auto scope = reader.enter_path("payload");
          const auto expected_code = (rejection & 1U) != 0U   ? wire::ErrorCode::LimitExceeded
                                     : (rejection & 2U) != 0U ? wire::ErrorCode::DepthExceeded
                                     : (rejection & 4U) != 0U ? wire::ErrorCode::LimitExceeded
                                                              : failure.code;
          const auto expected_offset = rejection == 0U ? failure.offset : 0U;
          const auto check = [&](const auto& result) {
            check_error_code(result, expected_code);
            CHECK(result.error().offset == expected_offset);
            CHECK(result.error().path == "payload");
          };
          const auto depth = (rejection & 2U) != 0U ? 1U : 0U;
          if (text)
            check(reader.read_text_choice(depth, {}));
          else
            check(reader.borrow_bytes_item(depth));
          CHECK(reader.offset() == expected_offset);
          CHECK(reader.items_read() == (rejection == 0U ? 1U : 0U));
        }
      });
    }
  }
}

TEST_CASE("configured maximum scalar and flat array inputs retain independent ownership", tags) {
  constexpr wire::DynamicValueLimits admitted{
    .max_bytes = 65536U, .max_items = 256U, .max_depth = 1U};
  wire::Value::Array items;
  for (std::size_t index = 0U; index < admitted.max_items; ++index) {
    if (index % 2U == 0U)
      items.emplace_back(std::string(257U, 'x'));
    else
      items.emplace_back(wire::ByteBuffer(257U, std::byte{0xa5}));
  }
  for (const wire::Value& source :
       {wire::Value(std::string(admitted.max_bytes, 'x')),
        wire::Value(wire::ByteBuffer(admitted.max_bytes, std::byte{0xa5})), wire::Value(items)}) {
    const auto expected = wire::FlatValue::from_value(source, admitted);
    REQUIRE(expected);
    const bool array = std::holds_alternative<wire::Value::Array>(source.storage);
    const auto item_limit = array ? admitted.max_items + 1U : 1U;
    const auto measured =
        wire::CountingEncoder(test_limits(128U * 1024U, item_limit, admitted.max_depth))
            .measure(source);
    REQUIRE(measured);
    const auto limits = test_limits(*measured, item_limit, admitted.max_depth);
    wire::ByteBuffer encoded;
    REQUIRE(wire::encode(source, encoded, limits));
    REQUIRE(encoded.size() == limits.max_bytes);
    // A constant six splits bounds maximum-payload work to O(encoded bytes).
    for (const auto split : std::array<std::size_t, 6U>{0U, 1U, 5U, encoded.size() / 2U,
                                                        encoded.size() - 1U, encoded.size()}) {
      auto input = encoded;
      const wire::ByteSegments segments{std::span(input).first(split),
                                        std::span(input).subspan(split)};
      wire::Reader reader(segments, limits);
      const auto flat = reader.read_flat();
      REQUIRE(flat);
      CHECK(reader.offset() == encoded.size());
      const auto value = wire::decode(segments, limits);
      REQUIRE(value);
      std::ranges::fill(input, std::byte{});
      CHECK(*flat == *expected);
      CHECK(*value == source);
    }
    auto insufficient = limits;
    --insufficient.max_bytes;
    // CLEANUP-IGNORE: The shared decoder and error assertion exercise independent byte-budget and preallocation-capacity refusals with different offset and allocation oracles.
    const auto rejected = wire::Reader({encoded, {}}, insufficient).read_flat();
    check_error_code(rejected, wire::ErrorCode::LimitExceeded);
    CHECK(rejected.error().offset == 0U);
    if (array) {
      insufficient = limits;
      --insufficient.max_items;
      check_error_code(wire::Reader({encoded, {}}, insufficient).read_flat(),
                       wire::ErrorCode::LimitExceeded);
    }
  }
  check_error_code(
      wire::FlatValue::text(std::string(admitted.max_bytes + 1U, 'x'), admitted.max_bytes),
      wire::ErrorCode::LimitExceeded);
  check_error_code(
      wire::FlatValue::bytes(wire::ByteBuffer(admitted.max_bytes + 1U), admitted.max_bytes),
      wire::ErrorCode::LimitExceeded);
  items.emplace_back(std::uint64_t{1U});
  check_error_code(wire::FlatValue::from_value(wire::Value(std::move(items)), admitted),
                   wire::ErrorCode::LimitExceeded);
}

TEST_CASE("segmented scalar failures preserve complete payload admission and offsets", tags) {
  const std::array payload{std::byte{0x64}, std::byte{'a'}, std::byte{0xe2}, std::byte{0x82},
                           std::byte{0xac}};
  for (const auto head : {std::byte{0x44}, std::byte{0x64}}) {
    auto encoded = payload;
    encoded[0] = head;
    for (std::size_t size = 0U; size <= encoded.size(); ++size) {
      CAPTURE(head, size);
      check_adjacent_splits(std::span(encoded).first(size), [&](wire::ByteSegments input) {
        // Truncated payloads exceed both remaining input and remaining budget.
        wire::Reader reader(input, test_limits(size));
        auto scope = reader.enter_path("payload");
        const auto value = reader.read_flat();
        if (size == encoded.size()) {
          REQUIRE(value);
          CHECK(reader.offset() == size);
        } else {
          check_error_code(value, wire::ErrorCode::UnexpectedEof);
          CHECK(value.error().offset == (size == 0U ? 0U : 1U));
          CHECK(value.error().path == "payload");
          CHECK(reader.offset() == value.error().offset);
        }
      });
    }
  }
  auto invalid = payload;
  invalid.back() = std::byte{'x'};
  check_adjacent_splits(invalid, [&](wire::ByteSegments input) {
    const auto value = wire::Reader(input, test_limits(invalid.size())).read_flat();
    check_error_code(value, wire::ErrorCode::InvalidUtf8);
    CHECK(value.error().offset == invalid.size());
    auto limits = test_limits(invalid.size() - 1U);
    const auto check_limit = [&](std::size_t offset) {
      CAPTURE(offset);
      const auto result = wire::Reader(input, limits).read_flat();
      check_error_code(result, wire::ErrorCode::LimitExceeded);
      CHECK(result.error().offset == offset);
    };
    check_limit(0U);
    limits.max_bytes = invalid.size();
    limits.allocation_policy.allows = [](const void*, const wire::AllocationRequest&) noexcept {
      return false;
    };
    check_limit(1U);
  });
}

TEST_CASE("scalar allocation admission reports exact kind size path and cursor", tags) {
  struct Observation {
    const wire::Reader* reader = nullptr;
    mutable std::size_t calls = 0U;
    mutable wire::AllocationKind kind{};
    mutable std::size_t size = 0U;
    mutable std::size_t offset = 0U;
    mutable bool path_matches = false;
  };

  for (const auto kind : {wire::AllocationKind::Text, wire::AllocationKind::Bytes}) {
    const std::array encoded{kind == wire::AllocationKind::Text ? std::byte{0x64} : std::byte{0x44},
                             std::byte{'a'}, std::byte{'b'}, std::byte{'c'}, std::byte{'d'}};
    check_adjacent_splits(encoded, [&](wire::ByteSegments input) {
      Observation observed;
      auto limits = test_limits(encoded.size());
      limits.allocation_policy = {
        .context = &observed,
        .allows = [](const void* context, const wire::AllocationRequest& request) noexcept {
          const auto& state = *static_cast<const Observation*>(context);
          ++state.calls;
          state.kind = request.kind;
          state.size = request.size;
          state.offset = state.reader->offset();
          state.path_matches = request.path.size() == 2U && request.path[0].name == "outer" &&
                               request.path[1].name == "payload";
          return false;
        }};
      wire::Reader reader(input, limits);
      observed.reader = &reader;
      auto outer = reader.enter_path("outer");
      auto inner = reader.enter_path("payload");
      const auto rejected = reader.read_flat();
      check_error_code(rejected, wire::ErrorCode::LimitExceeded);
      CHECK(observed.calls == 1U);
      CHECK(observed.kind == kind);
      CHECK(observed.size == 4U);
      CHECK(observed.path_matches);
      CHECK(observed.offset == 1U);
      CHECK(reader.offset() == 1U);
      CHECK(rejected.error().offset == 1U);
      CHECK(rejected.error().path == "outer.payload");
    });
  }
}

constexpr bool scalar_valid_utf8(std::string_view text) noexcept {
  while (!text.empty()) {
    const auto length = mmltk::common::types::utf8_prefix_length(text);
    if (length == 0U)
      return false;
    text.remove_prefix(length);
  }
  return true;
}

static_assert(mmltk::common::types::valid_utf8("01234567890123456789012345678901\xc2\x80"));
static_assert(mmltk::common::types::valid_utf8(std::string_view{"a\0b", 3U}));
static_assert(!mmltk::common::types::valid_utf8("01234567890123456789012345678901\xed\xa0\x80"));

TEST_CASE("UTF8 block boundaries agree with scalar recognition", tags) {
  const auto compare = [](const std::string_view scalar) {
    for (std::size_t prefix = 0U; prefix <= 65U; ++prefix) {
      for (std::size_t alignment = 0U; alignment < 32U; ++alignment) {
        std::string storage(alignment + prefix, 'a');
        storage += scalar;
        storage.append(65U, '\0');
        const auto text = std::string_view{storage}.substr(alignment);
        CHECK(mmltk::common::types::valid_utf8(text) == scalar_valid_utf8(text));
        // Every truncation also exercises scalars split at the end of the input.
        for (std::size_t bytes = 0U; bytes <= scalar.size(); ++bytes) {
          const auto tail = text.substr(0U, prefix + bytes);
          CHECK(mmltk::common::types::valid_utf8(tail) == scalar_valid_utf8(tail));
        }
      }
    }
  };
  for (const std::string_view scalar :
       {std::string_view{}, std::string_view{"a\0b", 3U}, std::string_view{"\x7f"},
        std::string_view{"\xc2\x80"}, std::string_view{"\xdf\xbf"},
        std::string_view{"\xe0\xa0\x80"}, std::string_view{"\xed\x9f\xbf"},
        std::string_view{"\xef\xbf\xbf"}, std::string_view{"\xf0\x90\x80\x80"},
        std::string_view{"\xf4\x8f\xbf\xbf"}})
    compare(scalar);
  for (const auto scalar : mmltk::testsupport::kMalformedUtf8)
    compare(scalar);
  std::string dense;
  for (std::size_t count = 0U; count < 64U; ++count)
    dense += "\xf0\x90\x80\x80";
  CHECK(mmltk::common::types::valid_utf8(dense));
}

TEST_CASE("UTF8 validation stays inside a protected page tail", tags) {
  const auto page_size = ::sysconf(_SC_PAGESIZE);
  REQUIRE(page_size >= 128);
  const auto bytes = static_cast<std::size_t>(page_size);
  void* mapping =
      ::mmap(nullptr, bytes * 2U, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  REQUIRE(mapping != MAP_FAILED);
  const auto release = [bytes](void* address) {
    ::munmap(address, bytes * 2U);
  };
  const std::unique_ptr<void, decltype(release)> owner(mapping, release);
  auto* end = static_cast<char*>(mapping) + bytes;
  REQUIRE(::mprotect(end, bytes, PROT_NONE) == 0);
  for (std::size_t length = 0U; length <= 97U; ++length) {
    auto* begin = end - length;
    std::fill(begin, end, '\0');
    CHECK(mmltk::common::types::valid_utf8({begin, length}));
    if (length >= 4U) {
      const std::string_view scalar{"\xf4\x8f\xbf\xbf"};
      std::copy(scalar.begin(), scalar.end(), end - 4U);
      CHECK(mmltk::common::types::valid_utf8({begin, length}));
    }
    if (length != 0U) {
      end[-1] = static_cast<char>(0xc2);
      CHECK_FALSE(mmltk::common::types::valid_utf8({begin, length}));
    }
  }
}

TEST_CASE("UTF8 scalar limits preserve literal text across every segment split", tags) {
  for (const std::string_view text : {
         std::string_view{},
         std::string_view{"a\0b", 3U},
         std::string_view{"\x01\x7f"},
         std::string_view{"\xc2\x80"},
         std::string_view{"\xdf\xbf"},
         std::string_view{"\xe0\xa0\x80"},
         std::string_view{"\xed\x9f\xbf"},
         std::string_view{"\xee\x80\x80"},
         std::string_view{"\xef\xbf\xbf"},
         std::string_view{"\xf0\x90\x80\x80"},
         std::string_view{"\xf4\x8f\xbf\xbf"},
       }) {
    auto expected = literal_short_text(text);
    wire::ByteBuffer encoded;
    REQUIRE(wire::encode(wire::Value(std::string{text}), encoded, test_limits(64U)).has_value());
    CHECK(encoded == expected);
    check_adjacent_splits(expected, [&](wire::ByteSegments input) {
      wire::Reader reader(input, test_limits(expected.size()));
      const auto decoded = reader.read_flat();
      REQUIRE(decoded.has_value());
      CHECK(decoded->visit([&](const auto& value) {
        if constexpr (std::is_same_v<std::remove_cvref_t<decltype(value)>, std::string>)
          return value == text;
        else
          return false;
      }));
      CHECK(reader.offset() == expected.size());
    });
  }
}

TEST_CASE("malformed UTF8 categories consume complete segmented payloads before failure", tags) {
  for (const std::string_view malformed : mmltk::testsupport::kMalformedUtf8) {
    auto encoded = literal_short_text(malformed);
    const wire::ByteBuffer retained{std::byte{0xaa}, std::byte{0xbb}};
    wire::ByteBuffer destination = retained;
    const auto rejected_encode =
        wire::encode(wire::Value(std::string{malformed}), destination, test_limits(64U));
    check_error_code(rejected_encode, wire::ErrorCode::InvalidUtf8);
    CHECK(destination == retained);
    check_adjacent_splits(encoded, [&](wire::ByteSegments input) {
      wire::Reader reader(input, test_limits(encoded.size()));
      auto scope = reader.enter_path("payload");
      const auto rejected = reader.read_flat();
      check_error_code(rejected, wire::ErrorCode::InvalidUtf8);
      CHECK(rejected.error().path == "payload");
      CHECK(rejected.error().offset == encoded.size());
      CHECK(reader.offset() == encoded.size());
    });
  }
}

TEST_CASE("CBOR byte peeks preserve offsets across empty input and segment transitions", tags) {
  const std::array bytes{std::byte{0xf6}, std::byte{0x18}, std::byte{0x18}, std::byte{0xf6}};
  check_adjacent_splits(bytes, [&](wire::ByteSegments input) {
    wire::Reader reader(input, test_limits(bytes.size()));
    for (const std::size_t offset : {0U, 1U, 3U}) {
      for (int repetition = 0; repetition != 2; ++repetition) {
        const auto peek = reader.next_is_null();
        REQUIRE(peek);
        CHECK(*peek == (offset != 1U));
        CHECK(reader.offset() == offset);
      }
      REQUIRE(reader.read_scalar_item(0U));
    }
    CHECK(reader.offset() == bytes.size());
    CHECK(reader.items_read() == 3U);
    check_error_code(reader.next_is_null(), wire::ErrorCode::UnexpectedEof);
    const auto failed = reader.read_scalar_item(0U);
    check_error_code(failed, wire::ErrorCode::UnexpectedEof);
    CHECK(failed.error().offset == bytes.size());
    CHECK(reader.offset() == bytes.size());
  });
  wire::Reader empty({}, test_limits(0U));
  auto scope = empty.enter_path("nested");
  const auto eof = empty.next_is_null();
  check_error_code(eof, wire::ErrorCode::UnexpectedEof);
  CHECK(eof.error().offset == 0U);
  CHECK(eof.error().path == "nested");
  CHECK(empty.offset() == 0U);
  CHECK(empty.items_read() == 0U);
  wire::Reader oversized({bytes, {}}, test_limits(0U));
  const auto limited = oversized.next_is_null();
  check_error_code(limited, wire::ErrorCode::LimitExceeded);
  CHECK(limited.error().offset == 0U);
  CHECK(oversized.offset() == 0U);
  CHECK(oversized.items_read() == 0U);
  const std::array truncated{std::byte{0x19}, std::byte{0x01}};
  wire::Reader partial({std::span(truncated).first(1U), std::span(truncated).subspan(1U)},
                       test_limits(truncated.size()));
  const auto failure = partial.read_scalar_item(0U);
  check_error_code(failure, wire::ErrorCode::UnexpectedEof);
  CHECK(failure.error().offset == 2U);
  CHECK(partial.offset() == 2U);
  check_error_code(partial.next_is_null(), wire::ErrorCode::UnexpectedEof);
  CHECK(partial.offset() == 2U);
}

TEST_CASE("dynamic_value_limits_reject_descendants_and_keys", tags) {
  const wire::DynamicValueLimits limits{.max_bytes = 4U, .max_items = 2U, .max_depth = 16U};
  REQUIRE(!wire::dynamic_value_within_limits(
      wire::Value(wire::Value::Array{wire::Value(std::string{"large"})}), limits));
  REQUIRE(!wire::dynamic_value_within_limits(
      wire::Value(wire::Value::Array{wire::Value(wire::ByteBuffer(5U, std::byte{0x2a}))}), limits));
  REQUIRE(!wire::dynamic_value_within_limits(
      wire::Value(wire::Value::Array{
        wire::Value(wire::Value::Array{wire::Value{}, wire::Value{}, wire::Value{}})}),
      limits));
  REQUIRE(!wire::dynamic_value_within_limits(
      wire::Value(wire::Value::Object{{"large", wire::Value{true}}}), limits));
}

TEST_CASE("flat_dynamic_values_use_an_opaque_direct_reader_and_reject_recursive_containers", tags) {
  for (const auto& empty : {wire::FlatValue::text({}, 0U), wire::FlatValue::bytes({}, 0U)}) {
    check_error_code(empty, wire::ErrorCode::LimitExceeded);
    CHECK(empty.error().offset == 0U);
    CHECK(empty.error().path.empty());
  }
  const auto bounded_text = wire::FlatValue::text("four", 4U);
  REQUIRE(bounded_text.has_value());
  CHECK_FALSE(wire::FlatValue::text("five!", 4U).has_value());
  const std::array bounded_bytes{std::byte{0x01}, std::byte{0x02}};
  REQUIRE(wire::FlatValue::bytes(bounded_bytes, bounded_bytes.size()).has_value());
  CHECK_FALSE(wire::FlatValue::bytes(bounded_bytes, 1U).has_value());
  const wire::DynamicValueLimits direct_limits{.max_bytes = 4U, .max_items = 2U, .max_depth = 1U};
  const auto direct_array =
      wire::FlatValue::from_value(wire::Value(wire::Value::Array{wire::Value(std::uint64_t{7U}),
                                                                 wire::Value(std::string{"ok"})}),
                                  direct_limits);
  REQUIRE(direct_array.has_value());
  CHECK(flat_item_count(*direct_array) == 2U);
  CHECK_FALSE(wire::FlatValue::from_value(wire::Value(wire::Value::Array{wire::Value(
                                              wire::Value::Array{wire::Value(std::uint64_t{7U})})}),
                                          direct_limits)
                  .has_value());
  CHECK_FALSE(wire::FlatValue::from_value(
                  wire::Value(wire::Value::Object{{"value", wire::Value(true)}}), direct_limits)
                  .has_value());
  const std::array scalar{std::byte{0x07}};
  const auto scalar_value =
      wire::Reader({scalar, {}}, test_limits(scalar.size(), 1U, 0U)).read_flat();
  REQUIRE(scalar_value.has_value());
  bool saw_scalar = false;
  scalar_value->visit([&]<class Leaf>(const Leaf& leaf) {
    if constexpr (std::same_as<std::remove_cvref_t<Leaf>, std::uint64_t>) {
      saw_scalar = leaf == 7U;
    }
  });
  CHECK(saw_scalar);
  const std::array flat_array{std::byte{0x82}, std::byte{0x07}, std::byte{0x62}, std::byte{'o'},
                              std::byte{'k'}};
  const auto decoded =
      wire::Reader({flat_array, {}}, test_limits(flat_array.size(), 3U, 1U)).read_flat();
  REQUIRE(decoded.has_value());
  CHECK(flat_item_count(*decoded) == 2U);
  const std::array nested_array{std::byte{0x81}, std::byte{0x81}, std::byte{0xf5}};
  // CLEANUP-IGNORE: Nested arrays and maps are separate literal forbidden flat-value inputs; the reader and shared error assertion retain both required rejection cases.
  const auto nested =
      wire::Reader({nested_array, {}}, test_limits(nested_array.size(), 3U, 2U)).read_flat();
  check_error_code(nested, wire::ErrorCode::TypeMismatch);
  const std::array object{std::byte{0xa1}, std::byte{0x61}, std::byte{'x'}, std::byte{0xf5}};
  // CLEANUP-IGNORE: Nested arrays and maps are separate literal forbidden flat-value inputs; the reader and shared error assertion retain both required rejection cases.
  const auto mapped = wire::Reader({object, {}}, test_limits(object.size(), 3U, 2U)).read_flat();
  check_error_code(mapped, wire::ErrorCode::TypeMismatch);
}

TEST_CASE("flat_reader_refuses_declared_capacity_before_allocating_an_array", tags) {
  struct AllocationProbe {
    mutable bool denied = false;
  } probe;

  const auto refuse_flat_array = [](const void* context,
                                    const wire::AllocationRequest& request) noexcept {
    const auto& state = *static_cast<const AllocationProbe*>(context);
    if (request.kind == wire::AllocationKind::Sequence && request.size == 2U) {
      state.denied = true;
      return false;
    }
    return true;
  };
  const std::array flat_array{std::byte{0x82}, std::byte{0x01}, std::byte{0x02}};
  const wire::Limits limits{
    .max_bytes = flat_array.size(),
    .max_items = 3U,
    .max_depth = 1U,
    .allocation_policy = {.context = &probe, .allows = refuse_flat_array},
  };
  // CLEANUP-IGNORE: The shared decoder and error assertion exercise independent byte-budget and preallocation-capacity refusals with different offset and allocation oracles.
  const auto rejected = wire::Reader({flat_array, {}}, limits).read_flat();
  check_error_code(rejected, wire::ErrorCode::LimitExceeded);
  CHECK(probe.denied);
  const auto capacity_rejected =
      wire::Reader({flat_array, {}}, test_limits(flat_array.size(), 2U, 1U)).read_flat();
  check_error_code(capacity_rejected, wire::ErrorCode::LimitExceeded);
  const auto admitted = test_limits(flat_array.size(), 3U, 1U);
  using Flat = wire::FlatValue;
  const auto check_sequence = [&]<class Sequence>(const Sequence& expected) {
    check_separate_splits(flat_array, [&](wire::ByteSegments input) {
      const auto decoded = cbor::decode<Sequence>(input, admitted);
      REQUIRE(decoded);
      CHECK(*decoded == expected);
      check_error_code(cbor::decode<Sequence>(input, test_limits(flat_array.size(), 3U, 0U)),
                       wire::ErrorCode::DepthExceeded);
      probe.denied = false;
      check_error_code(cbor::decode<Sequence>(input, limits), wire::ErrorCode::LimitExceeded);
      CHECK(probe.denied);
    });
    const auto truncated = cbor::decode<Sequence>(
        {std::span(flat_array).first(1U), std::span(flat_array).subspan(1U, 1U)}, admitted);
    check_error_code(truncated, wire::ErrorCode::UnexpectedEof);
    CHECK(truncated.error().offset == 2U);
  };
  const Flat one(std::uint64_t{1U}), two(std::uint64_t{2U});
  check_sequence(std::array{one, two});
  check_sequence(std::vector{one, two});
  check_sequence(std::inplace_vector<Flat, 2U>{one, two});
  check_sequence(std::array{1U, 2U});
  check_sequence(std::vector{1U, 2U});
  check_sequence(std::inplace_vector<unsigned, 2U>{1U, 2U});
  const wire::ByteSegments input{flat_array, {}};
  check_error_code(cbor::decode<std::array<Flat, 1U>>(input, admitted), wire::ErrorCode::Overflow);
  check_error_code(cbor::decode<std::array<Flat, 3U>>(input, admitted), wire::ErrorCode::Overflow);
  check_error_code(cbor::decode<std::inplace_vector<Flat, 1U>>(input, admitted),
                   wire::ErrorCode::LimitExceeded);
  check_error_code(cbor::decode<std::array<unsigned, 1U>>(input, admitted),
                   wire::ErrorCode::Overflow);
  check_error_code(cbor::decode<std::inplace_vector<unsigned, 1U>>(input, admitted),
                   wire::ErrorCode::LimitExceeded);
  const auto value = wire::decode(input, admitted);
  REQUIRE(value);
  std::array<unsigned, 2> storage{};
  auto borrowed = std::span(storage);
  REQUIRE(cbor::decode_into(borrowed, *value));
  CHECK((storage == std::array{1U, 2U}));
  auto short_view = borrowed.first(1U);
  check_error_code(cbor::decode_into(short_view, *value), wire::ErrorCode::Overflow);
  auto immutable = std::span(std::as_const(storage));
  check_error_code(cbor::decode_into(immutable, *value), wire::ErrorCode::TypeMismatch);
}

TEST_CASE("fixed_cbor_destination_is_exact_and_rejects_capacity_before_writing", tags) {
  const wire::Value value(wire::Value::Object{
    {"sequence", wire::Value(std::uint64_t{24U})},
    {"detail", wire::Value(std::string("fixed ledger storage"))},
  });
  wire::ByteBuffer expected;
  REQUIRE(wire::encode(value, expected, test_limits(128U)).has_value());
  std::array<std::byte, 128U> fixed{};
  const auto written = wire::encode(value, fixed, test_limits(fixed.size()));
  REQUIRE(written.has_value());
  REQUIRE(*written == expected.size());
  CHECK(std::ranges::equal(std::span(fixed).first(*written), expected));
  std::array<std::byte, 128U> undersized;
  undersized.fill(std::byte{0xa5});
  const auto rejected = wire::encode(value, std::span(undersized).first(expected.size() - 1U),
                                     test_limits(expected.size()));
  check_error_code(rejected, wire::ErrorCode::LimitExceeded);
  CHECK(std::ranges::all_of(
      undersized, [](const std::byte byte_value) { return byte_value == std::byte{0xa5}; }));
}

TEST_CASE("raw_array_substitution_validates_and_splices_canonical_items", tags) {
  wire::Value root(wire::Value::Array{wire::Value{}, wire::Value{}});
  const auto* const target = std::get_if<wire::Value::Array>(&root.storage);
  REQUIRE(target != nullptr);
  wire::ByteBuffer first;
  wire::ByteBuffer second;
  REQUIRE(wire::encode(wire::Value(std::uint64_t{24U}), first, test_limits(16U)).has_value());
  REQUIRE(wire::encode(wire::Value(std::string("ok")), second, test_limits(16U)).has_value());
  const std::array items{
    wire::ByteSegments{.first = first, .second = {}},
    wire::ByteSegments{.first = std::span(second).first(1U),
                       .second = std::span(second).subspan(1U)},
  };
  wire::ByteBuffer encoded;
  REQUIRE(wire::encode(root, wire::RawArrayItems{.target = target, .items = items}, encoded,
                       test_limits(32U))
              .has_value());
  wire::ByteBuffer expected{std::byte{0x82}};
  expected.insert(expected.end(), first.begin(), first.end());
  expected.insert(expected.end(), second.begin(), second.end());
  CHECK(std::ranges::equal(encoded, expected));
  const std::array incomplete{std::byte{0x18}};
  const std::array malformed{wire::ByteSegments{.first = first, .second = {}},
                             wire::ByteSegments{.first = incomplete, .second = {}}};
  const wire::ByteBuffer retained{std::byte{0xaa}, std::byte{0xbb}};
  encoded = retained;
  const auto rejected = wire::encode(
      root, wire::RawArrayItems{.target = target, .items = malformed}, encoded, test_limits(32U));
  REQUIRE_FALSE(rejected.has_value());
  CHECK(std::ranges::equal(encoded, retained));
}

TEST_CASE("rejects_nonminimal_malformed_duplicate_and_invalid_utf8_values", tags) {
  const std::array nonminimal{std::byte{0x18}, std::byte{0x17}};
  require_malformed_scalar(nonminimal, wire::ErrorCode::NonMinimal);
  const std::array invalid_float{std::byte{0xf9}, std::byte{0x7e}, std::byte{0x00}};
  require_malformed_scalar(invalid_float, wire::ErrorCode::InvalidFloat);
  const std::array duplicate{std::byte{0xa2}, std::byte{0x61}, std::byte{'a'}, std::byte{0},
                             std::byte{0x61}, std::byte{'a'},  std::byte{0}};
  // CLEANUP-IGNORE: The root duplicate-key oracle and the later nested-map oracle are separate raw CBOR schemas
  // whose similar validation sequence proves different path scopes.
  REQUIRE(!wire::validate_raw_item({duplicate, {}}, {duplicate.size(), 16U, 4U}).has_value());
  require_structural_error(duplicate, wire::ErrorCode::DuplicateKey);
  const std::array non_text_key{std::byte{0xa1}, std::byte{0x01}, std::byte{0x01}};
  std::array<std::uint32_t, non_text_key.size()> non_text_scratch{};
  const auto structural_non_text = wire::validate_raw_item_structural(
      non_text_key, {non_text_key.size(), non_text_key.size(), 2U},
      {.key_offsets = non_text_scratch});
  check_error_code(structural_non_text, wire::ErrorCode::TypeMismatch);
  const std::array nested_reused_key{std::byte{0xa1}, std::byte{0x61}, std::byte{'a'},
                                     std::byte{0xa1}, std::byte{0x61}, std::byte{'a'},
                                     std::byte{0x01}};
  std::array<std::uint32_t, nested_reused_key.size()> nested_scratch{};
  CHECK(wire::validate_raw_item_structural(nested_reused_key,
                                           {nested_reused_key.size(), nested_reused_key.size(), 4U},
                                           {.key_offsets = nested_scratch})
            .has_value());
  const std::array nested_duplicate{
    std::byte{0xa1}, std::byte{0x61}, std::byte{'o'},  std::byte{0xa2}, std::byte{0x61},
    std::byte{'a'},  std::byte{0x01}, std::byte{0x61}, std::byte{'a'},  std::byte{0x02}};
  require_structural_error(nested_duplicate, wire::ErrorCode::DuplicateKey);
  const std::array invalid_utf8{std::byte{0x61}, std::byte{0x80}};
  require_malformed_scalar(invalid_utf8, wire::ErrorCode::InvalidUtf8);
  const std::array nested_invalid_utf8{
    std::byte{0xa1}, std::byte{0x65}, std::byte{'o'},  std::byte{'u'},
    std::byte{'t'},  std::byte{'e'},  std::byte{'r'},  std::byte{0xa1},
    std::byte{0x65}, std::byte{'i'},  std::byte{'n'},  std::byte{'n'},
    std::byte{'e'},  std::byte{'r'},  std::byte{0x61}, std::byte{0x80}};
  const auto nested_error =
      wire::decode({nested_invalid_utf8, {}}, {nested_invalid_utf8.size(), 16U, 4U});
  REQUIRE(!nested_error.has_value());
  REQUIRE(nested_error.error().code == wire::ErrorCode::InvalidUtf8);
  REQUIRE(nested_error.error().path == "outer.inner");
}

TEST_CASE("rejects_trailing_indefinite_tagged_and_bounded_raw_items", tags) {
  const std::array trailing{std::byte{0}, std::byte{0}};
  require_malformed_scalar(trailing, wire::ErrorCode::TrailingData);
  const std::array indefinite{std::byte{0x9f}, std::byte{0xff}};
  require_malformed_scalar(indefinite, wire::ErrorCode::IndefiniteContainer);
  const std::array tagged{std::byte{0xc0}, std::byte{0}};
  require_malformed_scalar(tagged, wire::ErrorCode::InvalidMajorType);
  const std::array nested{std::byte{0x81}, std::byte{0x81}, std::byte{0}};
  check_error_code(wire::decode({nested, {}}, {nested.size(), 8U, 1U}),
                   wire::ErrorCode::DepthExceeded);
  check_error_code(wire::decode({nested, {}}, {nested.size(), 2U, 8U}),
                   wire::ErrorCode::LimitExceeded);
  check_error_code(wire::decode({nested, {}}, {nested.size() - 1U, 8U, 8U}),
                   wire::ErrorCode::LimitExceeded);
}

TEST_CASE("bounds_outbound_depth_and_item_counts_before_writing", tags) {
  wire::Value deeply_nested(
      wire::Value::Array{wire::Value(wire::Value::Array{wire::Value(std::uint64_t{1U})})});
  wire::ByteBuffer destination{std::byte{0xaa}};
  const auto depth_result = wire::encode(deeply_nested, destination, test_limits(64U, 16U, 1U));
  REQUIRE(!depth_result.has_value());
  REQUIRE(depth_result.error().code == wire::ErrorCode::DepthExceeded);
  REQUIRE(destination.size() == 1U);
  REQUIRE(std::to_integer<unsigned int>(destination.front()) == 0xaaU);
  const auto measured_depth =
      wire::CountingEncoder(test_limits(64U, 16U, 1U)).measure(deeply_nested);
  REQUIRE(!measured_depth.has_value());
  REQUIRE(measured_depth.error().code == wire::ErrorCode::DepthExceeded);
  wire::Value too_many_items(
      wire::Value::Array{wire::Value(std::uint64_t{1U}), wire::Value(std::uint64_t{2U})});
  const auto item_result = wire::encode(too_many_items, destination, test_limits(64U, 2U));
  REQUIRE(!item_result.has_value());
  REQUIRE(item_result.error().code == wire::ErrorCode::LimitExceeded);
  wire::ByteBuffer appended;
  wire::Writer writer(appended, test_limits(16U, 1U));
  const std::array integer{std::byte{0x01}};
  REQUIRE(writer.append_raw_item({integer, {}}).has_value());
  REQUIRE(!writer.append_raw_item({integer, {}}).has_value());
  REQUIRE(appended.size() == 1U);
}

TEST_CASE("uses_shortest_numeric_forms_and_only_appends_complete_raw_items", tags) {
  wire::ByteBuffer half;
  REQUIRE(wire::encode(wire::Value(1.5), half, test_limits(16U)).has_value());
  REQUIRE(half.size() == 3U);
  wire::ByteBuffer single;
  REQUIRE(wire::encode(wire::Value(1.1F), single, test_limits(16U)).has_value());
  REQUIRE(single.size() == 5U);
  wire::ByteBuffer integer;
  REQUIRE(wire::encode(wire::Value(std::uint64_t{24}), integer, test_limits(16U)).has_value());
  REQUIRE(integer.size() == 2U);
  wire::ByteBuffer destination;
  wire::Writer writer(destination, test_limits(16U));
  REQUIRE(writer.append_raw_item({integer, {}}).has_value());
  const std::array incomplete{std::byte{0x18}};
  REQUIRE(!writer.append_raw_item({incomplete, {}}).has_value());
  REQUIRE(static_cast<bool>(destination == integer));
}

TEST_CASE("direct_writer_failures_restore_reusable_destination_state", tags) {
  const wire::ByteBuffer original{std::byte{0xaa}, std::byte{0xbb}};
  wire::ByteBuffer destination = original;
  wire::Writer writer(destination, test_limits(64U, 32U, 8U));
  const std::string invalid_utf8(1U, static_cast<char>(0x80));
  wire::Value::Object invalid_object{{"valid", wire::Value(std::uint64_t{1U})},
                                     {"invalid", wire::Value(invalid_utf8)}};
  const auto invalid_result = writer.write(wire::Value(std::move(invalid_object)));
  REQUIRE(!invalid_result.has_value());
  REQUIRE(invalid_result.error().code == wire::ErrorCode::InvalidUtf8);
  REQUIRE(static_cast<bool>(destination == original));
  wire::Value::Object oversized_object{{"first", wire::Value(std::uint64_t{1U})},
                                       {"second", wire::Value(std::string(60U, 'x'))}};
  const auto oversized_result = writer.write(wire::Value(std::move(oversized_object)));
  REQUIRE(!oversized_result.has_value());
  REQUIRE(oversized_result.error().code == wire::ErrorCode::LimitExceeded);
  REQUIRE(static_cast<bool>(destination == original));
  REQUIRE(writer.write(wire::Value(std::uint64_t{7U})).has_value());
  REQUIRE(destination.size() == original.size() + 1U);
  REQUIRE(std::to_integer<unsigned int>(destination.back()) == 7U);
  wire::ByteBuffer bounded_items;
  wire::Writer bounded_writer(bounded_items, test_limits(16U, 2U, 2U));
  REQUIRE(bounded_writer.write(wire::Value(std::uint64_t{1U})).has_value());
  REQUIRE(bounded_writer.write(wire::Value(std::uint64_t{2U})).has_value());
  REQUIRE(!bounded_writer.write(wire::Value(std::uint64_t{3U})).has_value());
  REQUIRE(bounded_items.size() == 2U);
}

TEST_CASE("CBOR borrowed map text preserves bytes and admission", tags) {
  std::string key(63U, 'k');
  key += std::string_view{"\0\xc2\x80", 3U};
  const wire::Value value(wire::Value::Object{
    {key, wire::Value(wire::Value::Object{{"", wire::Value(std::string{"text"})}})}});
  wire::ByteBuffer expected{std::byte{0xa1}, std::byte{0x78}, std::byte{66}};
  for (const unsigned char byte : key)
    expected.push_back(std::byte{byte});
  const std::array suffix{std::byte{0xa1}, std::byte{0x60}, std::byte{0x64}, std::byte{'t'},
                          std::byte{'e'},  std::byte{'x'},  std::byte{'t'}};
  expected.insert(expected.end(), suffix.begin(), suffix.end());
  const auto limits = test_limits(expected.size(), 5U, 2U);
  const auto measured = wire::CountingEncoder(limits).measure(value);
  REQUIRE(measured);
  CHECK(*measured == expected.size());
  wire::ByteBuffer encoded;
  REQUIRE(wire::encode(value, encoded, limits));
  CHECK(encoded == expected);
  check_adjacent_splits(encoded, [&](wire::ByteSegments input) {
    const auto decoded = wire::decode(input, limits);
    REQUIRE(decoded);
    wire::ByteBuffer roundtrip;
    REQUIRE(wire::encode(*decoded, roundtrip, limits));
    CHECK(roundtrip == expected);
  });
  for (std::size_t capacity = 0U; capacity <= expected.size(); ++capacity) {
    wire::ByteBuffer fixed(capacity, std::byte{0xaa});
    const auto result = wire::encode(value, std::span{fixed}, limits);
    if (capacity == expected.size()) {
      REQUIRE(result);
      CHECK(fixed == expected);
    } else {
      REQUIRE_FALSE(result);
      CHECK(result.error().code == wire::ErrorCode::LimitExceeded);
      CHECK(std::ranges::all_of(fixed, [](std::byte byte) { return byte == std::byte{0xaa}; }));
    }
  }
  const auto reject = [](const wire::Value& rejected, wire::Limits bounds,
                         const wire::ErrorCode code) {
    const auto count = wire::CountingEncoder(bounds).measure(rejected);
    REQUIRE_FALSE(count);
    CHECK(count.error().code == code);
    wire::ByteBuffer destination;
    wire::Writer writer(destination, bounds);
    const auto result = writer.write(rejected);
    REQUIRE_FALSE(result);
    CHECK(result.error().code == code);
    CHECK(destination.empty());
    REQUIRE(writer.write(wire::Value{}));
    CHECK(destination == wire::ByteBuffer{std::byte{0xf6}});
  };
  reject(value, test_limits(expected.size() - 1U, 5U, 2U), wire::ErrorCode::LimitExceeded);
  reject(value, test_limits(expected.size(), 4U, 2U), wire::ErrorCode::LimitExceeded);
  reject(value, test_limits(expected.size(), 5U, 1U), wire::ErrorCode::DepthExceeded);
  for (const auto malformed : mmltk::testsupport::kMalformedUtf8) {
    const wire::Value invalid(wire::Value::Object{{std::string{malformed}, wire::Value{}}});
    reject(invalid, test_limits(128U, 3U, 1U), wire::ErrorCode::InvalidUtf8);
    reject(invalid, test_limits(128U, 3U, 0U), wire::ErrorCode::DepthExceeded);
    reject(invalid, test_limits(128U, 2U, 1U), wire::ErrorCode::LimitExceeded);
    const wire::Value duplicate(wire::Value::Object{{std::string{malformed}, wire::Value{}},
                                                    {std::string{malformed}, wire::Value{}}});
    reject(duplicate, test_limits(128U, 1U, 0U), wire::ErrorCode::DuplicateKey);
  }
}

TEST_CASE("preserves_signed_integer_boundaries_and_rejects_unrepresentable_negatives", tags) {
  wire::ByteBuffer encoded_minimum;
  REQUIRE(wire::encode(wire::Value(std::numeric_limits<std::int64_t>::min()), encoded_minimum,
                       test_limits(16U))
              .has_value());
  const auto decoded_minimum = wire::decode({encoded_minimum, {}}, {16U, 1U, 1U});
  REQUIRE(decoded_minimum.has_value());
  REQUIRE(std::get<std::int64_t>(decoded_minimum->storage) ==
          std::numeric_limits<std::int64_t>::min());
  const std::array below_minimum{std::byte{0x3b}, std::byte{0x80}, std::byte{0x00},
                                 std::byte{0x00}, std::byte{0x00}, std::byte{0x00},
                                 std::byte{0x00}, std::byte{0x00}, std::byte{0x00}};
  const auto rejected = wire::decode({below_minimum, {}}, {below_minimum.size(), 1U, 1U});
  REQUIRE(!rejected.has_value());
  REQUIRE(rejected.error().code == wire::ErrorCode::Overflow);
}

TEST_CASE("JSON persistence preserves canonical numeric and container values",
          "[frameworks][serialization][json]") {
  const auto limits = test_limits(1024U);
  const auto expected = nlohmann::json::parse(
      R"({"max":18446744073709551615,"min":-9223372036854775808,"values":[null,true,0.1,1.5,-0.0,"text",{},[]]})");
  const auto bytes = cbor::json_to_cbor(expected.dump(), limits);
  REQUIRE(wire::decode({bytes, {}}, limits));
  const auto actual = cbor::json_from_cbor({bytes, {}}, limits);
  CHECK(actual == expected);
  CHECK(actual["max"].get<std::uint64_t>() == std::numeric_limits<std::uint64_t>::max());
  CHECK(actual["min"].get<std::int64_t>() == std::numeric_limits<std::int64_t>::min());
  CHECK(actual["values"][2].is_number_float());
  CHECK(actual["values"][2].get<double>() == 0.1);
}

TEST_CASE("JSON persistence enforces wire and reflected admission bounds",
          "[frameworks][serialization][json]") {
  using cbor::test::BoundBase;
  using cbor::test::BoundFlat;
  const auto limits = test_limits(128U);
  std::array<std::byte, 128U> scratch{};
  const auto text = cbor::reflected_json(BoundBase{42U}, scratch, limits).dump();
  CHECK(cbor::decode_reflected_json<BoundBase>(text, limits).id == 42U);
  CHECK_THROWS(cbor::decode_reflected_json<BoundBase>(R"({"id":65536})", limits));
  CHECK_THROWS(cbor::decode_reflected_json<BoundBase>(R"({"id":1,"extra":2})", limits));
  CHECK_THROWS(cbor::decode_reflected_json<BoundFlat>(R"({"flat":"oversized"})", limits));
  CHECK_THROWS(cbor::json_to_cbor("null", test_limits(3U)));
  CHECK_THROWS(cbor::json_to_cbor(R"({"a":[1,2]})", test_limits(128U, 4U)));
  CHECK_NOTHROW(cbor::json_to_cbor(R"({"a":[1,2]})", test_limits(128U, 5U, 2U)));
  CHECK_THROWS(cbor::json_to_cbor(R"({"a":[1,2]})", test_limits(128U, 5U, 1U)));
  CHECK_THROWS(cbor::json_to_cbor("1e999", limits));
  const std::array invalid{std::byte{0xff}};
  CHECK_THROWS(cbor::json_from_cbor({invalid, {}}, limits));
}
}  // namespace
