#pragma once
#include <array>
#include <cstdint>
namespace mmltk::frameworks::gpu {
inline constexpr std::uint32_t kDmaSlots = 10;
inline constexpr std::uint32_t kDmaSlotBytes = 2560U * 1440U * 3U;
inline constexpr std::uint32_t kDmaSourceBytes = kDmaSlots * kDmaSlotBytes;
static_assert(kDmaSlotBytes % 4096 == 0);

// Physical identity shared by the parent, the control mapping and every borrower.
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
}  // namespace mmltk::frameworks::gpu
