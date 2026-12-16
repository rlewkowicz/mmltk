#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::common::system {
struct DmaVolume {
 MMLTK_MAX_PATH_BYTES std::string directory;
 MMLTK_MAX_BYTES(36U) std::string uuid;
 std::uint64_t available{};
 bool operator==(const DmaVolume&) const = default;
};
MMLTK_REFLECT_FIELDS(DmaVolume)
[[nodiscard]] std::vector<DmaVolume> inspect_dma_storage(const std::filesystem::path& profile, bool application);
}  // namespace mmltk::common::system
