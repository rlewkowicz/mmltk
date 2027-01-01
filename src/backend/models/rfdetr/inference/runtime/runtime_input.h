#pragma once
#include <cstdint>
#include <stdexcept>
#include <torch/types.h>
#include "backend/ml/runtime/backend_factory.h"
#include "frameworks/reflection/reflection_metadata.h"

namespace mmltk::backend::models::rfdetr {
/// Converts a supported runtime element code to its Torch scalar type.
[[nodiscard]] constexpr at::ScalarType torch_type(ml::runtime::RuntimeElementType type) {
  /// Runtime element codes considered in the native tensor projection.
  using enum ml::runtime::RuntimeElementType;
  switch (type) {
    case Float16:
      return at::kHalf;
    case Float32:
      return at::kFloat;
    case Int32:
      return at::kInt;
    case Int64:
      return at::kLong;
    case Bool:
      return at::kBool;
  }
  throw std::invalid_argument("unsupported RF-DETR runtime element type");
}

/// Maps a Torch scalar to the matching runtime storage representation.
[[nodiscard]] constexpr ml::runtime::RuntimeElementType runtime_type(at::ScalarType scalar) {
  for (const auto entry : frameworks::reflection::enum_entries<ml::runtime::RuntimeElementType>()) {
    if (scalar == torch_type(entry.value))
      return entry.value;
  }
  throw std::invalid_argument("unsupported RF-DETR tensor scalar type");
}

static_assert(
    [] consteval {
      for (const auto entry :
           frameworks::reflection::enum_entries<ml::runtime::RuntimeElementType>())
        if (runtime_type(torch_type(entry.value)) != entry.value)
          return false;
      return true;
    }(),
    "ambiguous Torch runtime element mapping");

/// Borrows a tensor or batch row as a runtime buffer without copying or preserving stride metadata.
[[nodiscard]] inline ml::runtime::RuntimeTensorBuffer runtime_buffer(const torch::Tensor& tensor) {
  const auto axes = tensor.sizes();
  return {tensor.data_ptr(), tensor.nbytes(),
          ml::runtime::RuntimeShape::From({axes.data(), axes.size()}),
          runtime_type(tensor.scalar_type())};
}

/// Creates a nonowning Torch view on the supplied device, requiring the backing allocation to
/// outlive it.
[[nodiscard]] inline torch::Tensor runtime_view(const ml::runtime::RuntimeTensorBuffer& buffer,
                                                const torch::TensorOptions& options) {
  const auto axes = buffer.shape.active();
  return torch::from_blob(buffer.device_data, at::IntArrayRef(axes.data(), axes.size()),
                          options.dtype(torch_type(buffer.element_type)));
}

/// Rejects excessive tensor rank or types other than float and half before borrowing an input
/// buffer.
[[nodiscard]] inline ml::runtime::RuntimeTensorBuffer input_buffer(const torch::Tensor& input) {
  if (input.dim() > static_cast<std::int64_t>(ml::runtime::kMaximumRuntimeRank))
    throw std::invalid_argument("RF-DETR input rank exceeds runtime bound");
  const auto type = input.scalar_type();
  if (type != at::kFloat && type != at::kHalf)
    throw std::invalid_argument("RF-DETR input must be float16 or float32");
  return runtime_buffer(input);
}
}  // namespace mmltk::backend::models::rfdetr
