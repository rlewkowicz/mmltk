#pragma once
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/backend/data/compile_trace_selection.h"
#include "src/backend/data/benchmark/benchmark_dataset_options.h"
#include "src/backend/imaging/resample/image_resize.h"
#include <atomic>
#include "src/common/io/file_digest.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "src/common/types/cancellation_observation.h"
#include "src/backend/data/compiler/dataset_compile_phase.h"
#include "src/backend/data/compiler/dataset_compile_progress.h"
namespace mmltk::backend::data {
class CompiledPublicationDirectory;
struct BenchmarkCompileProgress {
 DatasetCompilePhase phase = DatasetCompilePhase::Planning;
 std::string activity;
 std::uint64_t activity_elapsed_seconds = 0;
 std::uint64_t completed = 0;
 std::uint64_t total = 0;
 DatasetCompileTracks tracks{};
 std::uint64_t projected_output_bytes = 0;
 std::uint64_t dropped_instances = 0;
 std::uint64_t quarantined_images = 0;
 std::optional<BenchmarkDatasetSource> current_source = std::nullopt;
 std::vector<BenchmarkSourceProgress> sources;
};
using BenchmarkProgressCallback = std::function<void(const BenchmarkCompileProgress&)>;
// Synchronous borrowed views. Empty json_fields reports diagnostic construction or
// encoding failure; setup failure also has an empty event. Consumers must not
// publish it as a successful record. Callback failures never affect compilation.
using BenchmarkTraceCallback = CompileTraceSink<std::string_view>;
[[nodiscard]] std::string format_benchmark_source_status(const BenchmarkSourceProgress& progress, std::string_view default_status);
struct BenchmarkCompilerConfig {
 BenchmarkDatasetSelection selection;
 std::filesystem::path output_dir{"./compiled"};
 // Optional final destination for callers that publish output_dir elsewhere.
 // Used only for cache overlap admission; empty means output_dir.
 std::filesystem::path publication_dir;
 std::filesystem::path cache_dir;
 std::uint32_t resolution = 432;
 int num_workers = -1;
 bool overwrite = false;
 bool perceptual_downscale = false;
 mmltk::backend::imaging::resample::ImageResizeMode resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
 mmltk::backend::imaging::resample::RgbResizeMethod resize_method = mmltk::backend::imaging::resample::RgbResizeMethod::Native;
 mmltk::common::concurrency::CancellationObservation cancel_requested;
 BenchmarkProgressCallback progress;
 BenchmarkTraceCallback trace;
 CompileOutputOptions layout{};
};
// A caller that supplies staging inspects the produced generation before its own exchange.
std::optional<common::io::FileSnapshot> compile_benchmark_dataset(BenchmarkCompilerConfig config, CompiledPublicationDirectory* staging = nullptr);
}  // namespace mmltk::backend::data
