#pragma once  // backend.data private implementation boundary
#include "benchmark_trace.h"
#include <string_view>
#include <filesystem>
#include <nlohmann/json.hpp>
#include "backend/data/benchmark/benchmark_dataset_compiler.h"

namespace mmltk::backend::data::benchmark_internal {
/// Serializes selected trace deliveries and contains callback errors, reporting encoding failure
/// through empty fields.
[[nodiscard]] BenchmarkTraceSink make_trace_sink(const BenchmarkTraceCallback& callback) noexcept;
/// Allows missing images outside COCO and in COCO train2017 only.
[[nodiscard]] bool archive_selection_allows_quarantine(BenchmarkDatasetSource source,
                                                       std::string_view split) noexcept;
/// Augments acquired recipe facts with cache location, format, resampling, catalog and mapping
/// metadata for persistence.
[[nodiscard]] nlohmann::json benchmark_manifest(const BenchmarkCompilerConfig&,
                                                const std::filesystem::path& cache_root,
                                                nlohmann::json facts);
}  // namespace mmltk::backend::data::benchmark_internal
