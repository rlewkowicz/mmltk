#pragma once
#include <array>
#include <cstdint>
#include <cuda.h>
#include <memory>
#include <optional>
#include "src/common/io/scoped_fd.h"
#include "src/frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
namespace mmltk::frameworks::gpu {
class DeviceContext;
class DeviceDmaPool;
class DeviceDmaSession;
struct DmaBacking final {
 std::array<std::uint8_t, 16> uuid{};
 std::uint64_t epoch{};
 std::uint64_t inode{};
 std::uint64_t resident_bytes{};
 std::uint64_t alignment{};
 std::uint32_t memory_type{};
 std::uint32_t usage{};
 std::uint32_t dedicated{};
 std::uint32_t version = 1;
 bool operator==(const DmaBacking&) const = default;
};
class DeviceDmaBuffer final {
public:
 DeviceDmaBuffer(const DeviceDmaBuffer&) = delete;
 DeviceDmaBuffer& operator=(const DeviceDmaBuffer&) = delete;
 ~DeviceDmaBuffer() noexcept;
 [[nodiscard]] const DmaBacking& backing() const noexcept;
 [[nodiscard]] int descriptor() const noexcept;
 [[nodiscard]] const DeviceContext& context() const;
 [[nodiscard]] bool available() const noexcept;
 void Quarantine(cudaError_t) noexcept;

private:
 friend class DeviceDmaPool;
 friend class DeviceDmaSession;
 DeviceDmaBuffer();
 [[nodiscard]] cudaError_t Failure() const noexcept { return terminal_.fact().first_failure; }
 [[nodiscard]] bool Close() noexcept;
 void Retain(std::shared_ptr<void> resources) noexcept;
 void Open(int device, const DmaCapability&, const DmaBacking* borrowed, common::io::ScopedFd descriptor, const DeviceContext* context);
 [[nodiscard]] CUdeviceptr Address(std::uint32_t slot, std::uint32_t offset, std::uint32_t bytes, std::uint32_t alignment) const noexcept;
 struct State;
 std::shared_ptr<State> state_;
 TerminalCudaRetirementOwner terminal_{1};
 TerminalCudaRetirementLease custody_ = ReserveTerminalCudaLease(terminal_);
};
}  // namespace mmltk::frameworks::gpu
