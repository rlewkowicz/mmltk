#pragma once
#include <array>
#include <cstdint>
namespace mmltk::frameworks::gpu {
inline constexpr std::uint32_t kDmaSlots = 10;
inline constexpr std::uint32_t kDmaSlotBytes = 2560U * 1440U * 3U;
inline constexpr std::uint32_t kDmaSourceBytes = kDmaSlots * kDmaSlotBytes;
static_assert(kDmaSlotBytes % 4096 == 0);
// Non-owning fixed-slot addresses. The issuer validates the payload extent
// and retains the access tickets until the last stream use.
struct SourceFragments final {
 const std::uint8_t* pointers[kDmaSlots]{};
#ifdef __CUDACC__
 __host__ __device__
#endif
  constexpr const std::uint8_t* operator[](unsigned i) const noexcept {
  return pointers[i];
 }
 constexpr const std::uint8_t*& operator[](unsigned i) noexcept { return pointers[i]; }
#ifdef __CUDACC__
 __device__ __forceinline__ const std::uint8_t* at(unsigned offset) const noexcept { return pointers[offset / kDmaSlotBytes] + offset % kDmaSlotBytes; }
#endif
};
// Physical identity shared by the parent, the control mapping and every borrower.
enum class SourceBacking : std::uint8_t { ExporterDmaBuf, CudaAllocation };
struct DmaBacking final {
 std::array<std::uint8_t, 16> uuid{};
 std::uint64_t epoch{};
 std::uint64_t inode{};
 std::uint64_t resident_bytes{};
 std::uint64_t alignment{};
 std::uint32_t memory_type{};
 std::uint32_t usage{};
 std::uint32_t dedicated{};
 std::uint32_t version = 2;
 SourceBacking kind{};
 bool operator==(const DmaBacking&) const = default;
};
}  // namespace mmltk::frameworks::gpu
