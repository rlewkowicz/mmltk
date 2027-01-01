#pragma once
#include <cstddef>
#include <span>
#include <stdexcept>
#include <utility>
#include <torch/types.h>
#include <torch/serialize.h>
#include "frameworks/serialization/reflected_cbor.h"

namespace mmltk::backend::ml::serialization {
/// Supplies structural limits alongside a type's reflected CBOR byte bound.
struct CborArchiveBudget final {
  /// Caps the number of items admitted during archive encoding and decoding.
  std::size_t max_items;
  /// Limits nesting of structured CBOR values.
  std::size_t max_depth;
};

/// Controls whether a stored byte vector may need copying or have no content.
struct CborTensorPolicy final {
  /// Reject noncontiguous archive tensors before conversion when enabled.
  bool require_contiguous = false;
  /// Allow an empty byte envelope for owners that distinguish absence from malformed content.
  bool allow_empty = false;
};

/// Combine a record's reflected maximum byte size with the caller's item and nesting budgets.
template <class T>
[[nodiscard]] constexpr mmltk::frameworks::serialization::wire::Limits cbor_archive_limits(
    CborArchiveBudget budget) {
  return {.max_bytes = mmltk::frameworks::serialization::reflected_maximum_cbor_bytes<T>(),
          .max_items = budget.max_items,
          .max_depth = budget.max_depth};
}

/// Contains validation and byte storage shared by typed Torch archive operations.
namespace archive_cbor_detail {
/// Require a bounded one-dimensional CPU byte tensor and return a contiguous owner under the
/// selected policy.
[[nodiscard]] torch::Tensor admit_tensor(torch::Tensor tensor, std::size_t capacity,
                                         CborTensorPolicy policy, const char* error);
/// Copy encoded bytes into a CPU uint8 tensor and write it to the archive.
void write_bytes(torch::serialize::OutputArchive& archive, const char* key,
                 std::span<const std::byte> bytes);
}  // namespace archive_cbor_detail

/// Encode under the record limits, throw the supplied diagnostic on encoding failure and write the
/// bytes as a CPU tensor.
template <class T>
void write_cbor_record(torch::serialize::OutputArchive& archive, const char* key, const T& value,
                       CborArchiveBudget budget, const char* error) {
  mmltk::frameworks::serialization::wire::ByteBuffer bytes;
  if (!mmltk::frameworks::serialization::encode(value, bytes, cbor_archive_limits<T>(budget)))
    throw std::runtime_error(error);
  archive_cbor_detail::write_bytes(archive, key, bytes);
}

/// Admit a byte tensor under an explicit capacity and retain the returned owner throughout
/// byte-view use.
[[nodiscard]] inline torch::Tensor admit_cbor_tensor(torch::Tensor tensor, std::size_t capacity,
                                                     const char* error,
                                                     CborTensorPolicy policy = {}) {
  return archive_cbor_detail::admit_tensor(std::move(tensor), capacity, policy, error);
}

/// Validate a byte tensor against the reflected maximum encoding size for the requested type.
template <class T>
[[nodiscard]] torch::Tensor admit_cbor_tensor(torch::Tensor tensor, const char* error,
                                              CborTensorPolicy policy = {}) {
  return admit_cbor_tensor(std::move(tensor),
                           mmltk::frameworks::serialization::reflected_maximum_cbor_bytes<T>(),
                           error, policy);
}

/// Decode a retained tensor within the record budget and distinguish tensor rejection from
/// malformed CBOR.
template <class T>
[[nodiscard]] T read_cbor_record(torch::Tensor tensor, CborArchiveBudget budget,
                                 const char* tensor_error, const char* decode_error,
                                 CborTensorPolicy policy = {}) {
  const auto storage = admit_cbor_tensor<T>(std::move(tensor), tensor_error, policy);
  const auto bytes = std::span(reinterpret_cast<const std::byte*>(storage.const_data_ptr()),
                               static_cast<std::size_t>(storage.numel()));
  auto value =
      mmltk::frameworks::serialization::decode<T>({bytes, {}}, cbor_archive_limits<T>(budget));
  if (!value)
    throw std::runtime_error(decode_error);
  return std::move(*value);
}
}  // namespace mmltk::backend::ml::serialization
