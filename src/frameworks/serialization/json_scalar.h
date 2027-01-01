#pragma once
#include <cstddef>
#include <cmath>
#include <limits>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include "common/types/container_shape.h"

namespace mmltk::frameworks::serialization {
/// Convert a signed or unsigned JSON integer to a non-boolean integer type.
/// @throws std::runtime_error for non-integers, including whole-valued floats, or values
/// outside the range of T.
template <typename T>
  requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
[[nodiscard]] T decode_json_integer_exact(const nlohmann::json& value) {
  /// Signed storage type used to test the lower bound before conversion.
  using JsonSigned = nlohmann::json::number_integer_t;
  /// Unsigned storage type that preserves the full magnitude for range checks.
  using JsonUnsigned = nlohmann::json::number_unsigned_t;
  if (value.is_number_unsigned()) {
    const JsonUnsigned source = value.get_ref<const JsonUnsigned&>();
    if constexpr (std::is_signed_v<T>) {
      if constexpr (std::numeric_limits<T>::digits < std::numeric_limits<JsonUnsigned>::digits) {
        if (source > static_cast<JsonUnsigned>(std::numeric_limits<T>::max())) {
          throw std::runtime_error("JSON unsigned integer is outside the signed target range");
        }
      }
    } else if constexpr (std::numeric_limits<T>::digits <
                         std::numeric_limits<JsonUnsigned>::digits) {
      if (source > static_cast<JsonUnsigned>(std::numeric_limits<T>::max())) {
        throw std::runtime_error("JSON unsigned integer is outside the target range");
      }
    }
    return static_cast<T>(source);
  }
  if (value.is_number_integer()) {
    const JsonSigned source = value.get_ref<const JsonSigned&>();
    if constexpr (std::is_signed_v<T>) {
      if constexpr (std::numeric_limits<T>::digits < std::numeric_limits<JsonSigned>::digits) {
        if (source < static_cast<JsonSigned>(std::numeric_limits<T>::min()) ||
            source > static_cast<JsonSigned>(std::numeric_limits<T>::max())) {
          throw std::runtime_error("JSON signed integer is outside the target range");
        }
      }
    } else {
      if (source < 0)
        throw std::runtime_error("JSON negative integer cannot decode as unsigned");
      /// Compare a known nonnegative input against an unsigned maximum at source width.
      using UnsignedJsonSigned = std::make_unsigned_t<JsonSigned>;
      const UnsignedJsonSigned nonnegative = static_cast<UnsignedJsonSigned>(source);
      if constexpr (std::numeric_limits<T>::digits <
                    std::numeric_limits<UnsignedJsonSigned>::digits) {
        if (nonnegative > static_cast<UnsignedJsonSigned>(std::numeric_limits<T>::max())) {
          throw std::runtime_error("JSON signed integer is outside the unsigned target range");
        }
      }
    }
    return static_cast<T>(source);
  }
  throw std::runtime_error("integral field must decode from an integer JSON number");
}

/// Convert a JSON number to a finite floating-point value. Rounding and underflow to
/// zero are permitted when converting to a narrower type.
/// @throws std::runtime_error for non-numbers, nonfinite values or overflow.
template <typename T>
  requires std::is_floating_point_v<T>
[[nodiscard]] T decode_json_floating_exact(const nlohmann::json& value) {
  long double source = 0.0L;
  if (value.is_number_unsigned()) {
    source = static_cast<long double>(value.get_ref<const nlohmann::json::number_unsigned_t&>());
  } else if (value.is_number_integer()) {
    source = static_cast<long double>(value.get_ref<const nlohmann::json::number_integer_t&>());
  } else if (value.is_number_float()) {
    const auto stored = value.get_ref<const nlohmann::json::number_float_t&>();
    if (!std::isfinite(stored))
      throw std::runtime_error("floating JSON field must be finite");
    source = static_cast<long double>(stored);
  } else {
    throw std::runtime_error("floating field must decode from a JSON number");
  }
  if (source < static_cast<long double>(std::numeric_limits<T>::lowest()) ||
      source > static_cast<long double>(std::numeric_limits<T>::max())) {
    throw std::runtime_error("floating JSON number is outside the target range");
  }
  const T decoded = static_cast<T>(source);
  if (!std::isfinite(decoded))
    throw std::runtime_error("floating JSON field must be finite");
  return decoded;
}

/// Read a typed JSON value, checking boolean type, numeric range and sequence shape.
/// Null clears an optional. Containers are decoded recursively before assignment.
/// Other types use get_to on a copy of out so custom readers can retain existing defaults.
/// @throws std::runtime_error on a scalar type, range or array shape mismatch.
template <typename T>
void decode_json_value_exact(const nlohmann::json& value, T& out) {
  /// Unqualified destination used to select the scalar, container or custom reader.
  using U = std::remove_cvref_t<T>;
  if constexpr (std::is_same_v<U, bool>) {
    if (!value.is_boolean())
      throw std::runtime_error("boolean field must decode from a JSON boolean");
    out = value.template get<bool>();
  } else if constexpr (std::is_integral_v<U>) {
    out = decode_json_integer_exact<U>(value);
  } else if constexpr (std::is_floating_point_v<U>) {
    out = decode_json_floating_exact<U>(value);
  } else if constexpr (common::IsOptional<U>::value) {
    if (value.is_null()) {
      out.reset();
    } else {
      typename U::value_type decoded{};
      decode_json_value_exact(value, decoded);
      out = std::move(decoded);
    }
  } else if constexpr (common::IsVector<U>::value) {
    if (!value.is_array())
      throw std::runtime_error("sequence field must decode from a JSON array");
    U decoded;
    decoded.reserve(value.size());
    for (const auto& item : value) {
      typename U::value_type element{};
      decode_json_value_exact(item, element);
      decoded.push_back(std::move(element));
    }
    out = std::move(decoded);
  } else if constexpr (common::IsArray<U>::value) {
    if (!value.is_array() || value.size() != common::IsArray<U>::extent) {
      throw std::runtime_error("fixed sequence field has the wrong JSON extent");
    }
    U decoded{};
    for (std::size_t index = 0U; index < decoded.size(); ++index) {
      decode_json_value_exact(value.at(index), decoded[index]);
    }
    out = std::move(decoded);
  } else {
    U decoded = out;
    value.get_to(decoded);
    out = std::move(decoded);
  }
}
}  // namespace mmltk::frameworks::serialization
