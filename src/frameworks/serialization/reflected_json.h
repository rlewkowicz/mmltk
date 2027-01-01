#pragma once
#include <span>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include "reflected_cbor.h"
#include "json_wire.h"

namespace mmltk::frameworks::serialization {
/// Project a record for persistence through its named CBOR representation.
/// @param value Native record to validate and encode.
/// @param scratch Writable storage for the entire intermediate encoding.
/// @param limits Budgets applied to encoding and to reading the encoded bytes.
/// @return An owned JSON tree independent of scratch and the source record.
/// @throws std::runtime_error if validation, encoding or conversion fails.
template <class T>
[[nodiscard]] nlohmann::json reflected_json(const T& value, std::span<std::byte> scratch,
                                            wire::Limits limits) {
  const auto encoded = encode(value, scratch, limits);
  if (!encoded)
    throw std::runtime_error("record violates reflected persistence constraints");
  return json_from_cbor({scratch.first(*encoded), {}}, limits);
}

/// Fill missing persisted fields in place before strict decoding. Preserve explicit nulls,
/// supplied values and unknown keys. A failure can leave earlier additions in place.
///
/// Recurse into bases, present optional records and existing sequence elements.
/// Each element uses a default-constructed value. An optional with no supplied default
/// uses a default-constructed inner value when the JSON value is present and non-null.
/// @param value Persisted tree to extend without replacing existing entries.
/// @param defaults Record whose named encoding supplies absent keys.
/// @param scratch Reusable storage for encoding defaults on demand.
/// @param limits Encoding and conversion budgets for each record of defaults.
template <class T>
void complete_reflected_json(nlohmann::json& value, const T& defaults, std::span<std::byte> scratch,
                             wire::Limits limits) {
  /// Access the shared member declarations and container traits used by persistence.
  namespace reflection = mmltk::frameworks::reflection;
  /// Unqualified type used to select the applicable defaulting rule.
  using U = std::remove_cvref_t<T>;
  if constexpr (reflection::OptionalValue<U>::value) {
    if (!value.is_null()) {
      if (defaults)
        complete_reflected_json(value, *defaults, scratch, limits);
      else
        complete_reflected_json(value, reflection::OptionalValueT<U>{}, scratch, limits);
    }
  } else if constexpr (implementation::detail::kIsSequence<U> && !reflection::kByteSequence<U>) {
    if (value.is_array()) {
      const implementation::detail::SequenceElementT<U> element{};
      for (auto& item : value)
        complete_reflected_json(item, element, scratch, limits);
    }
  } else if constexpr (implementation::detail::HasDeclarations<U> &&
                       !reflection::kOpaqueRelationStorage<U>) {
    if (!value.is_object())
      return;
    reflection::visit_materialized_bases<U>([&]<class Base>() {
      complete_reflected_json(value, static_cast<const Base&>(defaults), scratch, limits);
    });
    std::optional<nlohmann::json> encoded_defaults;
    reflection::visit_materialized_members<U>([&]<class Declaration>(const auto& field) {
      const auto found = value.find(field.member_name);
      if (found != value.end()) {
        complete_reflected_json(*found, defaults.*Declaration::pointer, scratch, limits);
      } else {
        if (!encoded_defaults)
          encoded_defaults = reflected_json(defaults, scratch, limits);
        if (const auto fallback = encoded_defaults->find(field.member_name);
            fallback != encoded_defaults->end())
          value[std::string(field.member_name)] = *fallback;
      }
    });
  }
}

/// Parse bounded JSON and apply the strict named CBOR decoder for T.
/// Apply any persistence migrations before this call. JSON parse errors propagate.
/// @throws std::runtime_error on wire conversion failure or a rejected record.
/// A typed decode failure includes the path and wire error code.
template <class T>
[[nodiscard]] T decode_reflected_json(std::string_view text, wire::Limits limits) {
  const auto bytes = json_to_cbor(text, limits);
  auto result = decode<T>({bytes, {}}, limits);
  if (!result) {
    const auto& error = result.error();
    throw std::runtime_error("invalid reflected JSON record at " +
                             (error.path.empty() ? std::string("root") : error.path) + " (code " +
                             std::to_string(static_cast<unsigned>(error.code)) + ")");
  }
  return std::move(*result);
}
}  // namespace mmltk::frameworks::serialization
