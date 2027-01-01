#pragma once
#include <nlohmann/json.hpp>
#include <type_traits>
#include <utility>
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::models::rfdetr::detail {
/// Fill an absent reflected key using enum names where needed, preserving explicit nulls.
template <auto Field, class Value>
void complete_missing_field(nlohmann::json& record, Value&& value) {
  constexpr auto key = frameworks::reflection::materialized_member_name<Field>();
  if (record.contains(key))
    return;
  if constexpr (std::is_enum_v<std::remove_cvref_t<Value>>)
    record[key] = frameworks::reflection::enum_name(value);
  else
    record[key] = std::forward<Value>(value);
}

/// Supply default record values for missing keys while leaving supplied values for strict decoding.
template <class Record>
void complete_missing_fields(nlohmann::json& record) {
  const Record defaults{};
  frameworks::reflection::visit_materialized_members<Record>([&]<class Field>(const auto&) {
    complete_missing_field<Field::pointer>(record, defaults.*Field::pointer);
  });
}
}  // namespace mmltk::backend::models::rfdetr::detail
