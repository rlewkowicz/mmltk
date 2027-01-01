#pragma once
#include <torch/types.h>
#include <array>
#include <format>
#include <stdexcept>
#include <string>
#include <string_view>

namespace mmltk::backend::ml::serialization {
/// Associates a Torch scalar type with its stable spelling in serialized metadata.
struct SerializedScalar {
  /// Identifies the native scalar representation used by LibTorch.
  at::ScalarType type;
  /// Borrows the exact persisted scalar name.
  std::string_view name;
};

/// Enumerates supported scalar mappings and rejects duplicate type or name entries at compile time.
inline constexpr auto kSerializedScalars = [] consteval {
  constexpr SerializedScalar values[]{
    {at::kFloat, "float32"},  {at::kHalf, "float16"}, {at::kBFloat16, "bfloat16"},
    {at::kDouble, "float64"}, {at::kBool, "bool"},    {at::kByte, "uint8"},
    {at::kChar, "int8"},      {at::kShort, "int16"},  {at::kInt, "int32"},
    {at::kLong, "int64"},
  };
  for (const auto& entry : values)
    for (const auto& other : values)
      if (&entry != &other && (entry.type == other.type || entry.name == other.name))
        throw "ambiguous serialized Torch scalar";
  return std::to_array(values);
}();

/// Return the canonical archive name or throw for an unsupported Torch scalar.
inline std::string scalar_type_name(at::ScalarType scalar_type) {
  for (const auto& entry : kSerializedScalars)
    if (entry.type == scalar_type)
      return std::string(entry.name);
  throw std::runtime_error(
      std::format("unsupported scalar type: {}", static_cast<int>(scalar_type)));
}

/// Resolve an exact persisted name to its Torch type or throw for an unrecognized spelling.
inline at::ScalarType scalar_type_from_name(std::string_view name) {
  for (const auto& entry : kSerializedScalars)
    if (entry.name == name)
      return entry.type;
  throw std::runtime_error(std::format("unsupported scalar type name: {}", name));
}
}  // namespace mmltk::backend::ml::serialization
