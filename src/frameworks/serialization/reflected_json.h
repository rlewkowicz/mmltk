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
// Persistence reuses the canonical named projection and ingress validation.
// No JSON-specific field or enum inventory is maintained.
template <class T>
[[nodiscard]] nlohmann::json reflected_json(const T& value, std::span<std::byte> scratch, wire::Limits limits) {
 const auto encoded = encode(value, scratch, limits);
 if (!encoded) throw std::runtime_error("record violates reflected persistence constraints");
 return json_from_cbor({scratch.first(*encoded), {}}, limits);
}
// Explicit persistence evolution: fill absent fields from native declarations,
// including records stored in sequences and present optional records. Keep
// supplied values and unknown keys intact for the ordinary strict decoder.
template <class T>
void complete_reflected_json(nlohmann::json& value, const T& defaults, std::span<std::byte> scratch, wire::Limits limits) {
 namespace reflection = mmltk::frameworks::reflection;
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
   for (auto& item : value) complete_reflected_json(item, element, scratch, limits);
  }
 } else if constexpr (implementation::detail::HasDeclarations<U> && !reflection::kOpaqueRelationStorage<U>) {
  if (!value.is_object()) return;
  reflection::visit_materialized_bases<U>([&]<class Base>() { complete_reflected_json(value, static_cast<const Base&>(defaults), scratch, limits); });
  std::optional<nlohmann::json> encoded_defaults;
  reflection::visit_materialized_members<U>([&]<class Declaration>(const auto& field) {
   const auto found = value.find(field.member_name);
   if (found != value.end()) {
    complete_reflected_json(*found, defaults.*Declaration::pointer, scratch, limits);
   } else {
    if (!encoded_defaults) encoded_defaults = reflected_json(defaults, scratch, limits);
    if (const auto fallback = encoded_defaults->find(field.member_name); fallback != encoded_defaults->end()) value[std::string(field.member_name)] = *fallback;
   }
  });
 }
}
template <class T>
[[nodiscard]] T decode_reflected_json(std::string_view text, wire::Limits limits) {
 const auto bytes = json_to_cbor(text, limits);
 auto result = decode<T>({bytes, {}}, limits);
 if (!result) {
  const auto& error = result.error();
  throw std::runtime_error("invalid reflected JSON record at " + (error.path.empty() ? std::string("root") : error.path) + " (code " + std::to_string(static_cast<unsigned>(error.code)) + ")");
 }
 return std::move(*result);
}
}  // namespace mmltk::frameworks::serialization
