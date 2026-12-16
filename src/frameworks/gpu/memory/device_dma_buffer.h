#pragma once
#include <chrono>
#include <cstdint>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <memory>
#include <span>
#include <cstddef>
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/memory/dma_backing.h"
namespace mmltk::frameworks::gpu {
[[nodiscard]] std::size_t dma_buffer_mapping_bytes() noexcept;
class DeviceContext;
class DeviceDmaPool;
struct DmaCapability;
inline constexpr std::uint32_t kDmaRangesPerSlot = 16;
class DeviceDmaBuffer final {
 friend class DeviceDmaPool;
 DeviceDmaBuffer();
 DeviceDmaBuffer(const DeviceDmaBuffer&) = delete;
 DeviceDmaBuffer& operator=(const DeviceDmaBuffer&) = delete;
 ~DeviceDmaBuffer() noexcept;
 [[nodiscard]] const DmaBacking& backing() const noexcept;
 [[nodiscard]] int descriptor() const noexcept;
 [[nodiscard]] const DeviceContext& context() const;
 [[nodiscard]] bool available() const noexcept;
 [[nodiscard]] bool PrepareGdr();
 void WriteGdr(std::uint32_t offset, std::span<const std::byte>, std::chrono::nanoseconds*);
 void Quarantine(cudaError_t) noexcept;
 [[nodiscard]] cudaError_t Failure() const noexcept { return terminal_.fact().first_failure; }
 [[nodiscard]] bool Close() noexcept;
 void Retain(std::shared_ptr<void> resources) noexcept;
 void Open(int device, const DmaCapability&, const DmaBacking* borrowed, common::io::ScopedFd descriptor, const DeviceContext* context, bool foreign_write = false);
 [[nodiscard]] std::uint64_t* PublicationObservation() const noexcept;
 [[nodiscard]] CUevent PublicationEvent() const noexcept;
 [[nodiscard]] CUdeviceptr PublicationWord(std::uint32_t index) const noexcept;
 [[nodiscard]] CUdeviceptr Address(std::uint32_t slot, std::uint32_t offset, std::uint32_t bytes, std::uint32_t alignment) const noexcept;
 struct State;
 std::shared_ptr<State> state_;
 TerminalCudaRetirementOwner terminal_{1};
 TerminalCudaRetirementLease custody_ = ReserveTerminalCudaLease(terminal_);
};
}  // namespace mmltk::frameworks::gpu
