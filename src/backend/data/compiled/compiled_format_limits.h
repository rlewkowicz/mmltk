#pragma once
#include <cstdint>
#include <cstddef>
namespace mmltk::backend::data {
inline constexpr std::uint32_t MAX_IMAGE_EXTENT = 32767U;
inline constexpr uint32_t MAX_CLASSES = 256;
inline constexpr std::size_t COMPILED_CATALOG_LIMIT = 32U * 1024U * 1024U;
inline constexpr std::size_t COMPILED_PIXEL_RUN_SLOTS = 64;
inline constexpr std::size_t COMPILED_METADATA_CAPACITY = 1000000000;
}  // namespace mmltk::backend::data
