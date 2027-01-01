#pragma once
#include <cuda.h>
#include <cstddef>
#include "common/io/scoped_fd.h"

namespace mmltk::frameworks::gpu {
/// Import a genuine opaque CUDA descriptor into an empty handle with a positive byte count. CUDA
/// consumes it on success. DMA-BUF requires a separate exported descriptor.
[[nodiscard]] CUresult import_opaque_cuda_memory(mmltk::common::io::ScopedFd& opaque,
                                                 std::size_t bytes, bool dedicated,
                                                 CUexternalMemory& memory) noexcept;
}  // namespace mmltk::frameworks::gpu
