#pragma once
#include <cstdint>

/// Isolates the type-erased boundary to the registered Torch attention operator.
namespace mmltk::backend::ml::layers::detail {
/// Require five valid borrowed tensor addresses and a writable tensor destination for the
/// dispatched result.
void ms_deform_attn_cuda_autograd_abi(const void* value, const void* spatial_shapes,
                                      const void* level_start_index, const void* sampling_locations,
                                      const void* attention_weights, std::int64_t im2col_step,
                                      void* output);
}  // namespace mmltk::backend::ml::layers::detail
