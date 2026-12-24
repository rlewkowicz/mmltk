#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::common::system {
struct DmaVolume {
 MMLTK_MAX_PATH_BYTES std::string directory;
 MMLTK_MAX_BYTES(36U) std::string uuid;
 std::uint64_t available{};
 std::uint64_t device{};
 bool operator==(const DmaVolume&) const = default;
};
MMLTK_REFLECT_FIELDS(DmaVolume)
inline constexpr std::size_t dma_profile_drive_limit = 4;
struct DmaStorage {
 static constexpr std::uint64_t working_margin = 8ULL << 20;
 std::vector<DmaVolume> volumes{};
 std::uint64_t test_budget_bytes{};
};
using FilesystemUuid = std::array<std::uint8_t, 16>;
[[nodiscard]] std::optional<FilesystemUuid> filesystem_uuid(int descriptor) noexcept;
[[nodiscard]] std::string uuid_text(const FilesystemUuid& id);
struct NvmeBlock final {
 std::filesystem::path node, controller;
 std::string pci;
};
[[nodiscard]] NvmeBlock nvme_block(std::uint64_t device);
[[nodiscard]] DmaStorage inspect_dma_storage(const std::filesystem::path& profile, bool application);
[[nodiscard]] DmaStorage projected_dma_storage();
}  // namespace mmltk::common::system
