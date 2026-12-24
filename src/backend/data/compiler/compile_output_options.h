#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "src/backend/data/compiled/compiled_format_limits.h"
#include "src/frameworks/reflection/reflected_declarations.h"
namespace mmltk::backend::data {
enum class CompileFormat : std::uint8_t { Legacy12 = 12, Tensor13 = kTensorVersion };
enum class CompileBackend : std::uint8_t { File, RawRegion };
MMLTK_REFLECT_ENUM(CompileFormat)
MMLTK_REFLECT_ENUM(CompileBackend)
struct CompileOutputOptions final {
 CompileFormat format = CompileFormat::Legacy12;
 CompileBackend backend = CompileBackend::File;
 MMLTK_MINIMUM_VALUE(1U) MMLTK_MAXIMUM(std::uint32_t, kMaxTensorShards) std::uint32_t shards = kDefaultTensorShards;
 MMLTK_MAX_ITEMS(kMaxTensorShards) MMLTK_MAX_PATH_BYTES std::vector<std::string> destinations {};
 MMLTK_MINIMUM(std::uint64_t, 1) MMLTK_MAXIMUM(std::uint64_t, kTensorObjectBudget) std::uint64_t byte_budget = kTensorObjectBudget;
 bool operator==(const CompileOutputOptions&) const = default;
};
MMLTK_REFLECT_FIELDS(CompileOutputOptions)
[[nodiscard]] bool valid_compile_output(const CompileOutputOptions&) noexcept;
}  // namespace mmltk::backend::data
