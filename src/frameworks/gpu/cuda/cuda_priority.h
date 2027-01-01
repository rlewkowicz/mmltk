#pragma once
#include <cuda_runtime.h>

namespace mmltk::frameworks::gpu {
/// Query the current device's highest supported stream priority or throw.
[[nodiscard]] int current_cuda_highest_stream_priority();
/// Create a stream at the greatest available priority, returning query or creation errors directly.
[[nodiscard]] cudaError_t cuda_stream_create_with_highest_priority(cudaStream_t* stream,
                                                                   unsigned int flags) noexcept;
}  // namespace mmltk::frameworks::gpu
