#pragma once
#include <cstdint>
#include <cstddef>
namespace mmltk::backend::data {
inline constexpr std::uint32_t MAX_IMAGE_EXTENT = 32767U;
inline constexpr std::uint64_t kTensorObjectBudget = 1'975'000'000'000ULL;
inline constexpr std::uint32_t kMaxTensorShards = 64;
inline constexpr std::uint32_t kDefaultTensorShards = 4;
inline constexpr std::uint32_t kTensorVersion = 13;
inline constexpr uint32_t MAX_CLASSES = 256;
inline constexpr std::size_t COMPILED_CATALOG_LIMIT = std::size_t{32} * 1024U * 1024U;
inline constexpr std::size_t COMPILED_PIXEL_RUN_SLOTS = 64;
inline constexpr std::size_t COMPILED_METADATA_CAPACITY = 1000000000;
}  // namespace mmltk::backend::data
