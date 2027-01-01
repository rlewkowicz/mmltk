#pragma once
#include "common/types/cuda_qualifiers.h"
#include <array>
#include <cstdint>

namespace mmltk::frameworks::gpu {
/// Number of fixed payload slots in one source arena.
inline constexpr std::uint32_t kDmaSlots = 10;
/// Byte capacity of one slot, enough for a 2560 by 1440 packed RGB8 frame.
inline constexpr std::uint32_t kDmaSlotBytes = 2560U * 1440U * 3U;
/// Total grantable bytes across all slots, excluding mapping padding.
inline constexpr std::uint32_t kDmaSourceBytes = kDmaSlots * kDmaSlotBytes;
static_assert(kDmaSlotBytes % 4096 == 0);

// Non-owning fixed-slot addresses. The issuer validates the payload extent
// and retains the access tickets until the last stream use.
/// Borrows per-slot payload addresses whose tickets must survive the final stream use.
struct SourceFragments final {
  /// Stores one device pointer per slot, initially null.
  const std::uint8_t* pointers[kDmaSlots]{};

  /// Reads a previously validated slot address on host or device.
  MMLTK_HOST_DEVICE constexpr const std::uint8_t* operator[](unsigned i) const noexcept {
    return pointers[i];
  }

  /// Lets the issuer populate a slot address before dispatch.
  constexpr const std::uint8_t*& operator[](unsigned i) noexcept { return pointers[i]; }
#ifdef __CUDACC__
  /// Converts a validated linear byte offset into a device pointer across fixed-size fragments.
  __device__ __forceinline__ const std::uint8_t* at(unsigned offset) const noexcept {
    return pointers[offset / kDmaSlotBytes] + offset % kDmaSlotBytes;
  }
#endif
};
// Physical identity shared by the parent, the control mapping and every borrower.
/// Identifies which sharing mechanism a borrower must use to map the physical source.
enum class SourceBacking : std::uint8_t {
  /// Uses a device-local DMA-BUF verified through the NVIDIA exporter.
  ExporterDmaBuf,
  /// Uses a CUDA virtual allocation shared by file descriptor.
  CudaAllocation
};

/// Carries the physical identity and allocation requirements validated by arena borrowers.
struct DmaBacking final {
  /// Physical GPU UUID identifying the device that owns the backing.
  std::array<std::uint8_t, 16> uuid{};
  /// Nonzero identifier distinguishing successive allocations on the same GPU.
  std::uint64_t epoch{};
  /// File identity used to detect a substituted sharing descriptor.
  std::uint64_t inode{};
  /// Physical allocation size in bytes, including allocator granularity.
  std::uint64_t resident_bytes{};
  /// Required byte alignment of the source allocation.
  std::uint64_t alignment{};
  /// Vulkan memory type index selected for device-local export.
  std::uint32_t memory_type{};
  /// Vulkan buffer usage flags checked during import.
  std::uint32_t usage{};
  /// Records whether Vulkan required a dedicated allocation for this export.
  std::uint32_t dedicated{};
  /// Shared backing format version required for interoperable imports.
  std::uint32_t version = 2;
  /// Selects the descriptor validation and mapping path.
  SourceBacking kind{};
  /// Checks every physical identity and layout field for an exact backing match.
  bool operator==(const DmaBacking&) const = default;
};
}  // namespace mmltk::frameworks::gpu
