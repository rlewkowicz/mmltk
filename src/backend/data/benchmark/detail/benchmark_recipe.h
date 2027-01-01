#pragma once
#include "benchmark_dataset_compiler.h"
#include "annotations/benchmark_annotation_cache.h"
#include "pipeline/detail/benchmark_writer.h"
#include "compile_resources.h"
#include "common/io/file_digest.h"
#include <functional>
#include <optional>
#include <string_view>

namespace mmltk::backend::data::benchmark_internal {
/// Allows bounded catalogs to supply resource limits to the ordinary compiler.
using detail::CompileExecutionLimits;
struct CoconutRecipeCatalog;
struct CustomRecipeCatalog;
/// Runs compiler-owned membership and scheduling with optional local catalogs and observers and
/// returns the tensor coordinator snapshot when applicable.
std::optional<common::io::FileSnapshot> compile_benchmark_recipe(
    BenchmarkCompilerConfig, const CoconutRecipeCatalog*, const CustomRecipeCatalog* = nullptr,
    const std::function<void(BenchmarkDatasetSource, std::string_view)>& source_labels_started = {},
    const BenchmarkImageReadObserver& image_opened = {}, CompileExecutionLimits = {},
    CocoAnnotationInputObserver stock_input = {},
    const std::function<void()>& selection_started = {},
    const std::function<void(BenchmarkDatasetSource, std::string_view)>& source_images_acquired =
        {},
    CompiledPublicationDirectory* staging = nullptr);
}  // namespace mmltk::backend::data::benchmark_internal
