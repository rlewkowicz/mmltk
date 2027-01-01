#pragma once
#include <chrono>
#include <cstdint>
#include <cuda.h>
#include <cuda_runtime_api.h>
#include <memory>
#include <span>
#include <cstddef>
#include "common/io/scoped_fd.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include "dma_backing.h"

namespace mmltk::frameworks::gpu {
/// Returns the page-rounded mapping size in bytes including the tail reserved for publication.
[[nodiscard]] std::size_t dma_buffer_mapping_bytes() noexcept;
class DeviceContext;
class DeviceDmaPool;
struct DmaCapability;
/// Maximum number of independently tracked ranges within each payload slot.
inline constexpr std::uint32_t kDmaRangesPerSlot = 16;

/// Owns the fixed source arena and its local or foreign device mapping for a DMA pool.
class DeviceDmaBuffer final {
  friend class DeviceDmaPool;
  /// Prepares empty physical state and reserves failure custody before opening storage.
  DeviceDmaBuffer();
  /// Forbids duplicating ownership of device mappings and descriptors.
  DeviceDmaBuffer(const DeviceDmaBuffer&) = delete;
  /// Disallows replacing open arena resources by copy assignment.
  DeviceDmaBuffer& operator=(const DeviceDmaBuffer&) = delete;
  /// Attempts shutdown and transfers remaining dependencies to terminal custody on failure.
  ~DeviceDmaBuffer() noexcept;
  /// Borrows the physical identity used to validate every import.
  [[nodiscard]] const DmaBacking& backing() const noexcept;
  /// Returns the borrowed sharing descriptor or a negative value without backing.
  [[nodiscard]] int descriptor() const noexcept;
  /// Returns the bound device context and requires prior context initialization.
  [[nodiscard]] const DeviceContext& context() const;
  /// Report whether quarantine has closed admission. This does not establish that the arena is
  /// open.
  [[nodiscard]] bool available() const noexcept;
  /// Pins the fixed mapping once and returns true only to the installing caller.
  [[nodiscard]] bool PrepareGdr();
  /// Copies into a prepared mapping at a byte offset and optionally records lock wait in
  /// nanoseconds.
  void WriteGdr(std::uint32_t offset, std::span<const std::byte>, std::chrono::nanoseconds*);
  /// Stops future admission and records the cause of uncertain physical custody.
  void Quarantine(cudaError_t) noexcept;

  /// Returns the first CUDA failure that closed admission.
  [[nodiscard]] cudaError_t Failure() const noexcept {
    return terminal_.owner.fact().first_failure;
  }

  /// Returns false and quarantines the arena if handoff or resource release is unproved.
  [[nodiscard]] bool Close() noexcept;
  /// Keeps dependent resources alive alongside the physical mapping during quarantine.
  void Retain(std::shared_ptr<void> resources) noexcept;
  /// Creates or imports matching backing, permitting foreign writes only through an explicit
  /// exporter-backed context.
  void Open(int device, const DmaCapability&, const DmaBacking* borrowed,
            common::io::ScopedFd descriptor, const DeviceContext* context,
            bool foreign_write = false);
  /// Borrow the pinned generation word only on a live foreign write mapping.
  [[nodiscard]] std::uint64_t* PublicationObservation() const noexcept;
  /// Returns the sender publication event, null without a foreign write route.
  [[nodiscard]] CUevent PublicationEvent() const noexcept;
  /// Returns the indexed aligned generation address in the exporter tail or zero if unavailable.
  [[nodiscard]] CUdeviceptr PublicationWord(std::uint32_t index) const noexcept;
  /// Returns a checked device address or zero for an unavailable, unaligned or out-of-slot byte
  /// range.
  [[nodiscard]] CUdeviceptr Address(std::uint32_t slot, std::uint32_t offset, std::uint32_t bytes,
                                    std::uint32_t alignment) const noexcept;
  struct State;
  /// Shares physical resource ownership with the reserved failure path.
  std::shared_ptr<State> state_;
  /// Provides admission status and emergency retention for the complete DMA arena.
  ReservedCudaRetirement terminal_;
};
}  // namespace mmltk::frameworks::gpu
