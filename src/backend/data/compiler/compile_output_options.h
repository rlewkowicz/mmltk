#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "backend/data/compiled/compiled_format_limits.h"
#include "frameworks/reflection/reflected_declarations.h"

namespace mmltk::backend::data {
/// Choose how compiled image and annotation data are organized on disk.
enum class CompileFormat : std::uint8_t {
  /// Write independent version 12 split files with the default storage settings.
  Legacy12 = 12,
  /// Publish the splits together as a version 13 tensor generation.
  Tensor13 = kTensorVersion
};
/// Select the storage authority used for tensor members.
enum class CompileBackend : std::uint8_t {
  /// Place output in ordinary filesystem storage.
  File,
  /// Use an explicitly admitted device region for each shard.
  RawRegion
};
MMLTK_REFLECT_ENUM(CompileFormat)
MMLTK_REFLECT_ENUM(CompileBackend)

/// Specify the output representation, storage placement and byte limit for compilation.
struct CompileOutputOptions final {
  /// Choose independent legacy files by default or a coordinated tensor layout.
  CompileFormat format = CompileFormat::Legacy12;
  /// Select ordinary files or explicitly provided raw regions.
  CompileBackend backend = CompileBackend::File;
  /// Request a positive member count within the supported tensor limit.
  MMLTK_MINIMUM_VALUE(1U)
  MMLTK_MAXIMUM(std::uint32_t, kMaxTensorShards) std::uint32_t shards = kDefaultTensorShards;
  /// Provide one distinct nonempty path per shard when overriding automatic file placement.
  MMLTK_MAX_ITEMS(kMaxTensorShards) MMLTK_MAX_PATH_BYTES std::vector<std::string> destinations {};
  /// Cap the complete tensor object's storage charge in bytes.
  MMLTK_MINIMUM(std::uint64_t, 1)
  MMLTK_MAXIMUM(std::uint64_t, kTensorObjectBudget) std::uint64_t byte_budget = kTensorObjectBudget;
  /// Compare all format, destination and capacity settings including path order.
  bool operator==(const CompileOutputOptions&) const = default;
};
MMLTK_REFLECT_FIELDS(CompileOutputOptions)
/// Check reflected limits, default-only legacy options and consistency between shard count, backend
/// and explicit paths.
[[nodiscard]] bool valid_compile_output(const CompileOutputOptions&) noexcept;
}  // namespace mmltk::backend::data
