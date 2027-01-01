#pragma once
#include "backend/data/compiler/compile_output_options.h"
#include "backend/data/compile_trace_selection.h"
#include "benchmark_dataset_options.h"
#include "backend/imaging/resample/image_resize.h"
#include <atomic>
#include "common/io/file_digest.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include "common/types/cancellation_observation.h"
#include "backend/data/compiler/dataset_compile_phase.h"
#include "backend/data/compiler/dataset_compile_progress.h"

/// Provides dataset compilation and publication interfaces shared by backend callers.
namespace mmltk::backend::data {
class CompiledPublicationDirectory;

/// Summarizes concurrent source and output work at a progress notification.
struct BenchmarkCompileProgress {
  /// Identifies the phase whose counters are currently presented.
  DatasetCompilePhase phase = DatasetCompilePhase::Planning;
  /// Describes the operation currently reported to the caller.
  std::string activity;
  /// Measures whole seconds since the reported activity began.
  std::uint64_t activity_elapsed_seconds = 0;
  /// Reports completed work in the displayed phase's units.
  std::uint64_t completed = 0;
  /// Reports the corresponding target, using zero when the extent is unknown.
  std::uint64_t total = 0;
  /// Separates concurrent acquisition, label and pixel progress.
  DatasetCompileTracks tracks{};
  /// Estimates bytes required by the planned compiled outputs.
  std::uint64_t projected_output_bytes = 0;
  /// Counts instances omitted during compilation.
  std::uint64_t dropped_instances = 0;
  /// Counts images quarantined during preparation.
  std::uint64_t quarantined_images = 0;
  /// Identifies the dataset associated with the current activity when applicable.
  std::optional<BenchmarkDatasetSource> current_source = std::nullopt;
  /// Contains per-source status, transfer and retry observations.
  std::vector<BenchmarkSourceProgress> sources;
};

/// Receives a borrowed progress snapshot on the delivery thread and can fail compilation by
/// throwing.
using BenchmarkProgressCallback = std::function<void(const BenchmarkCompileProgress&)>;
/// Borrows event and JSON views synchronously and must discard empty payloads signaling encoding or
/// setup failure, with an empty event also indicating setup failure. Callback failures leave
/// compilation unaffected.
using BenchmarkTraceCallback = CompileTraceSink<std::string_view>;
/// Formats completion or current activity with transfer, resume and retry details and uses the
/// supplied fallback for idle work.
[[nodiscard]] std::string format_benchmark_source_status(const BenchmarkSourceProgress& progress,
                                                         std::string_view default_status);

/// Collects recipe, output, cache, worker and reporting settings for one compile attempt.
struct BenchmarkCompilerConfig {
  /// Selects the benchmark recipe and options normalized before acquisition.
  BenchmarkDatasetSelection selection;
  /// Names a non-root output directory or the empty staging directory supplied by the publication
  /// owner.
  std::filesystem::path output_dir{"./compiled"};
  /// Identifies a separate final destination for overlap checks and must match any caller-owned
  /// publication, defaulting to the output path otherwise.
  std::filesystem::path publication_dir;
  /// Selects storage disjoint from output and publication, defaulting to
  /// MMLTK_BENCHMARK_DATASET_CACHE_ROOT or ./.cache/benchmark-dataset/v1.
  std::filesystem::path cache_dir;
  /// Sets the positive square canvas side in pixels up to the maximum image extent.
  std::uint32_t resolution = 432;
  /// Requests concurrency capped by allowed CPUs, using hardware concurrency for nonpositive
  /// values.
  int num_workers = -1;
  /// Allows replacement of an existing nonempty output directory.
  bool overwrite = false;
  /// Enables perceptual processing when reducing RGB image size.
  bool perceptual_downscale = mmltk::backend::imaging::resample::kDefaultPerceptualDownscale;
  /// Chooses stretch or letterbox geometry shared by pixels and labels.
  mmltk::backend::imaging::resample::ImageResizeMode resize_mode =
      mmltk::backend::imaging::resample::kDefaultResizeMode;
  /// Chooses the supported RGB interpolation method for image resizing.
  mmltk::backend::imaging::resample::RgbResizeMethod resize_method =
      mmltk::backend::imaging::resample::kDefaultResizeMethod;
  /// Observes caller cancellation throughout acquisition, assembly and publication.
  mmltk::common::concurrency::CancellationObservation cancel_requested;
  /// Receives optional phase and source status during the attempt.
  BenchmarkProgressCallback progress;
  /// Receives optional diagnostics whose failures do not change compilation outcomes.
  BenchmarkTraceCallback trace;
  /// Selects the compiled format, destinations and output budget.
  CompileOutputOptions layout{};
};

/// Builds both splits and returns the tensor coordinator snapshot for tensor output, leaving
/// caller-supplied staging for inspection and exchange.
std::optional<common::io::FileSnapshot> compile_benchmark_dataset(
    BenchmarkCompilerConfig config, CompiledPublicationDirectory* staging = nullptr);
}  // namespace mmltk::backend::data
