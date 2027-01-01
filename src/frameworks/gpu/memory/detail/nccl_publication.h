#pragma once
#include <cstdint>
#include <cuda_runtime_api.h>
// Published by the GPU DMA NCCL patch for application-owned DMA regions.
extern "C"
    /// Enqueues a peer rectangle copy using a common byte pitch, useful row bytes and row count.
    cudaError_t ncclMmltkWriteRectangle(const std::uint8_t*, std::uint8_t*, unsigned, unsigned,
                                        unsigned, cudaStream_t);
extern "C"
    /// Enqueues the generation marker after peer payload writes on the sender stream.
    cudaError_t ncclMmltkWriteTail(std::uint64_t*, std::uint64_t, cudaStream_t);
