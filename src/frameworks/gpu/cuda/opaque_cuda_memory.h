#pragma once
#include <cuda.h>
#include <cstddef>
#include "src/common/io/scoped_fd.h"
namespace mmltk::frameworks::gpu {
// Only genuine CUDA opaque handles enter this boundary. On success CUDA consumes
// the descriptor. DMA-BUF callers must first export a distinct RM descriptor.
[[nodiscard]] CUresult import_opaque_cuda_memory(mmltk::common::io::ScopedFd& opaque, std::size_t bytes, bool dedicated, CUexternalMemory& memory) noexcept;
}  // namespace mmltk::frameworks::gpu
