#pragma once
#include <cstdint>
#include <filesystem>
#include <format>
#include <string_view>
namespace mmltk::backend::data::directory {
enum class Asset { Image, Annotation };
inline constexpr std::string_view mask_encoding = "row_major_start_length";
// Declared split totals address the numbered assets directly. Six digits
// are the minimum width, including when a declared population exceeds 999999.
[[nodiscard]] inline std::filesystem::path asset_path(const std::filesystem::path& split, std::uint32_t index, Asset asset) {
 return split / std::format("{:06}{}", static_cast<std::uint64_t>(index) + 1, asset == Asset::Image ? ".png" : ".jsonl");
}
}  // namespace mmltk::backend::data::directory
