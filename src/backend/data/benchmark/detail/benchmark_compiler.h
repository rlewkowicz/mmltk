#pragma once  // backend.data private implementation boundary
#include "src/backend/data/benchmark/detail/benchmark_trace.h"
#include <string_view>
#include <filesystem>
#include <nlohmann/json.hpp>
#include "src/backend/data/benchmark/benchmark_dataset_compiler.h"
namespace mmltk::backend::data::benchmark_internal {
[[nodiscard]] BenchmarkTraceSink make_trace_sink(const BenchmarkTraceCallback& callback) noexcept;
[[nodiscard]] bool archive_selection_allows_quarantine(BenchmarkDatasetSource source, std::string_view split) noexcept;
// Complete acquired recipe facts with the persisted benchmark metadata.
[[nodiscard]] nlohmann::json benchmark_manifest(const BenchmarkCompilerConfig&, const std::filesystem::path& cache_root, nlohmann::json facts);
}  // namespace mmltk::backend::data::benchmark_internal
