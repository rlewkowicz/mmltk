#pragma once
#include <cstdint>
#include <filesystem>
#include <format>

/// Locate paired files for numbered images in a directory dataset.
namespace mmltk::backend::data::directory {
/// Choose which member of a numbered source pair to open.
enum class Asset {
  /// Select the PNG containing source pixels.
  Image,
  /// Select the JSON lines file containing the corresponding labels.
  Annotation
};

/// Convert a zero-based index to a one-based filename padded to at least six digits under the split
/// directory.
[[nodiscard]] inline std::filesystem::path asset_path(const std::filesystem::path& split,
                                                      std::uint32_t index, Asset asset) {
  return split / std::format("{:06}{}", static_cast<std::uint64_t>(index) + 1,
                             asset == Asset::Image ? ".png" : ".jsonl");
}
}  // namespace mmltk::backend::data::directory
