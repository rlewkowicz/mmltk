#pragma once
#include <cstdint>
#include <cstddef>

namespace mmltk::backend::data {
/// Largest accepted width or height of a compiled image, in pixels.
inline constexpr std::uint32_t MAX_IMAGE_EXTENT = 32767U;
/// Maximum byte budget of a Tensor13 object including padded sections.
inline constexpr std::uint64_t kTensorObjectBudget = 1'975'000'000'000ULL;
/// Upper bound on shards represented by one object placement mask.
inline constexpr std::uint32_t kMaxTensorShards = 64;
/// Shard count selected when the compiler receives no explicit override.
inline constexpr std::uint32_t kDefaultTensorShards = 4;
/// Format identifier for split manifests with sharded tensor storage.
inline constexpr std::uint32_t kTensorVersion = 13;
/// Foreground capacity of the dense eight-bit class domain.
inline constexpr uint32_t MAX_CLASSES = 256;
/// Maximum encoded class catalog size in bytes.
inline constexpr std::size_t COMPILED_CATALOG_LIMIT = std::size_t{32} * 1024U * 1024U;
/// Slots grouped into one allocation when pixel storage grows.
inline constexpr std::size_t COMPILED_PIXEL_RUN_SLOTS = 64;
/// Resident byte ceiling for the flat image index or Tensor13 metadata.
inline constexpr std::size_t COMPILED_METADATA_CAPACITY = 1000000000;
}  // namespace mmltk::backend::data
