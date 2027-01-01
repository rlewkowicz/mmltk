#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include "analysis_provider.h"
#include "backend_factory.h"
#include "tensorrt_runtime.h"

namespace mmltk::backend::ml::runtime {
std::size_t validate_runtime_tensor_buffer(const RuntimeTensorDescriptor& descriptor,
                                           const RuntimeTensorBuffer& buffer,
                                           const RuntimeShape* resolved_shape) {
  if (descriptor.name.empty() || buffer.device_data == nullptr ||
      descriptor.element_type != buffer.element_type ||
      descriptor.shape.rank > kMaximumRuntimeRank || buffer.shape.rank > kMaximumRuntimeRank ||
      descriptor.shape.rank != buffer.shape.rank) {
    throw std::invalid_argument("invalid runtime tensor descriptor");
  }
  const RuntimeShape& actual = resolved_shape == nullptr ? buffer.shape : *resolved_shape;
  if (actual.rank > kMaximumRuntimeRank || actual.rank != descriptor.shape.rank ||
      actual.rank != buffer.shape.rank) {
    throw std::invalid_argument("runtime tensor rank mismatch");
  }
  const auto elements = actual.elements(
      std::numeric_limits<std::size_t>::max(), [&](std::size_t axis, std::int64_t resolved) {
        const std::int64_t declared = descriptor.shape.extents[axis];
        const std::int64_t supplied = buffer.shape.extents[axis];
        if (declared == 0 || declared < -1 || supplied <= 0 || resolved <= 0 ||
            (declared > 0 && supplied != declared) || (declared > 0 && resolved != declared) ||
            (resolved_shape == nullptr && declared == -1 && supplied != resolved)) {
          throw std::invalid_argument("runtime tensor extent mismatch");
        }
      });
  if (!elements)
    throw std::overflow_error("runtime tensor element count overflow");
  const auto scalar_bytes = runtime_element(buffer.element_type).bytes;
  if (scalar_bytes == 0U || elements > std::numeric_limits<std::size_t>::max() / scalar_bytes) {
    throw std::overflow_error("runtime tensor byte count overflow");
  }
  const std::size_t required = elements * scalar_bytes;
  if (buffer.capacity_bytes < required) {
    throw std::invalid_argument("runtime tensor capacity is too small");
  }
  return required;
}
}  // namespace mmltk::backend::ml::runtime
