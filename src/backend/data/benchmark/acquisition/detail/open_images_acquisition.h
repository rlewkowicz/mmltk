#pragma once
#include "pipeline/detail/benchmark_trace.h"
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>
#include "compiler/dataset_compile_progress.h"
#include "benchmark_cache.h"
#include "common/types/cancellation_observation.h"
#include "images/benchmark_images.h"
#include "images/benchmark_image_decoder.h"

namespace mmltk::backend::data::benchmark_internal {
class NormalizedAnnotationReadView;
class ProgressReporter;
class BenchmarkCompilePipeline;

/// Records the source, image identity and rejection reason for the quarantine manifest.
struct QuarantinedImage {
  /// Qualifies the image identifier by originating dataset.
  BenchmarkDatasetSource source = BenchmarkDatasetSource::kCoco2017;
  /// Identifies the affected example within its source.
  std::uint64_t image_id = 0U;
  /// Explains exhausted retries or persistent decoding failure.
  std::string reason;
  /// Orders manifest entries by source, image identifier and reason.
  auto operator<=>(const QuarantinedImage&) const = default;
};

/// Describes usable Open Images training data after cache validation and repairs.
struct AcquiredOpenImages {
  /// Summarizes the training directory, selection digest and accepted bytes.
  CachedImageDirectory directory;
  /// Lists available image identifiers in ascending order, excluding quarantined examples.
  std::vector<std::uint64_t> available_image_ids;
};

/// Uses three to eight cache workers to acquire training images with required progress and
/// quarantine sinks and optional observers before warm opens and repair consumption.
[[nodiscard]] AcquiredOpenImages acquire_open_images(
    const BenchmarkCacheLayout& cache, const NormalizedAnnotationReadView& index,
    std::vector<QuarantinedImage>* quarantined,
    mmltk::common::concurrency::CancellationObservation cancel_requested,
    ProgressReporter* progress, const int num_workers, const std::size_t cache_workers,
    const BenchmarkTraceSink& trace,
    const std::optional<ImageDecodeProbe> decode_probe = std::nullopt,
    BenchmarkCompilePipeline* execution = nullptr,
    const std::function<std::string(std::uint64_t)>& image_url = {},
    // Effect-only observation before a bounded cache worker opens its warm input.
    const std::function<void(std::uint64_t)>& warm_read = {},
    // Effect-only owner observation after repaired encoded input is retained, before its consumer.
    const std::function<void(std::uint64_t)>& repair_input = {});
}  // namespace mmltk::backend::data::benchmark_internal
