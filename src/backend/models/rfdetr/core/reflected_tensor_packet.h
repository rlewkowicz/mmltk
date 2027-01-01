#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <meta>
#include <torch/types.h>
#include <type_traits>
#include "common/types/container_shape.h"

namespace mmltk::backend::models::rfdetr {
/// Visits tensor leaves recursively through optional values and reflected records, optionally
/// skipping vectors. Ordinary owners control storage and lifetime.
template <bool IncludeSequences = true, class Value, class Visitor>
void visit_tensor_packet(const Value& value, const Visitor& visitor) {
  /// Classifies the visited value independently of reference and const qualifiers.
  using T = std::remove_cvref_t<Value>;
  if constexpr (std::is_same_v<T, torch::Tensor>)
    visitor(value);
  else if constexpr (common::IsOptional<T>::value) {
    if (value)
      visit_tensor_packet<IncludeSequences>(*value, visitor);
  } else if constexpr (common::IsVector<T>::value) {
    if constexpr (IncludeSequences)
      for (const auto& item : value)
        visit_tensor_packet<IncludeSequences>(item, visitor);
  } else if constexpr (std::is_class_v<T> &&
                       (std::is_aggregate_v<T> || requires { T::tensor_packet; })) {
    template for (constexpr auto member :
                  std::define_static_array(std::meta::nonstatic_data_members_of(
                      ^^T, std::meta::access_context::current())))
        visit_tensor_packet<IncludeSequences>(value.[:member:], visitor);
  }
}

/// Projects a canonical record’s declared members onto fixed tensor slots at compile time.
template <class Values>
struct ReflectedTensorPacket {
  /// Retains reflected nonstatic fields in the order used by the packet.
  inline static constexpr auto members = std::define_static_array(
      std::meta::nonstatic_data_members_of(^^Values, std::meta::access_context::current()));
  /// Counts channels defined by the reflected scalar or tensor record.
  inline static constexpr std::size_t size = members.size();
  /// Holds exactly one tensor handle for each declared record field.
  using Tensors = std::array<torch::Tensor, size>;

  /// Reads consecutive same-type scalar channels into their corresponding record members.
  template <class Scalar>
  [[nodiscard]] static Values load(const Scalar* data) {
    Values result;
    template for (constexpr auto member : members) {
      static_assert(std::is_same_v<typename[:std::meta::type_of(member):], Scalar>);
      result.[:member:] = data[index<member>()];
    }
    return result;
  }

  /// Resolves a reflected member to a zero-based slot or fails compilation for an unknown member.
  template <std::meta::info Member>
  static consteval std::size_t index() {
    for (std::size_t i = 0; i < size; ++i)
      if (members[i] == Member)
        return i;
    throw "unknown tensor packet member";
  }

  /// Borrows the tensor associated with a compile-time member.
  template <std::meta::info Member>
  static const torch::Tensor& get(const Tensors& values) {
    constexpr auto slot = index<Member>();
    return values[slot];
  }

  /// Stores a detached handle for a defined tensor and leaves the prior slot untouched for
  /// undefined input.
  template <std::meta::info Member>
  static void set(Tensors& values, const torch::Tensor& tensor) {
    constexpr auto slot = index<Member>();
    if (tensor.defined())
      values[slot] = tensor.detach();
  }

  /// Returns a view selecting the member’s channel along the supplied tensor axis.
  template <std::meta::info Member>
  static torch::Tensor select(const torch::Tensor& values, std::int64_t dimension) {
    constexpr auto slot = static_cast<std::int64_t>(index<Member>());
    return values.select(dimension, slot);
  }

  /// Invokes a typed visitor with each member pointer and its compile-time packet index.
  template <class Visitor>
  static void visit(Visitor&& visitor) {
    template for (constexpr auto member : members) {
      constexpr auto pointer = &[:member:];
      constexpr auto slot = index<member>();
      visitor.template operator()<pointer, slot>();
    }
  }
};
}  // namespace mmltk::backend::models::rfdetr
