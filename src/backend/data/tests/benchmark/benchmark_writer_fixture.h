#pragma once
#include "images/benchmark_images.h"
#include "pipeline/detail/benchmark_pipeline.h"
#include "pipeline/detail/benchmark_trace.h"
#include "pipeline/detail/benchmark_writer.h"
#include "compiled/compiled_format.h"
#include "compile_execution.h"
#include "compile_resources.h"
#include "storage/file_work_queue.h"
#include "common/types/cancellation_observation.h"
#include "test_support/async/async_test_utils.hpp"
#include <atomic>
#include <concepts>
#include <cstddef>
#include <future>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace mmltk::backend::data::benchmark_internal {
struct BenchmarkLabelChunk;
}  // namespace mmltk::backend::data::benchmark_internal

namespace mmltk::backend::data::testsupport {
// The writer borrows the effect through its last reader. Duplicate promise
// fulfillment is a failure here, unlike a cleanup guard's idempotent release.
template <class Effect>
[[nodiscard]] benchmark_internal::BenchmarkWriteProgressEvent image_progress(
    Effect& effect) noexcept {
  return {.context = std::addressof(effect), .image_completed = [](void* context) {
            auto& target = *static_cast<Effect*>(context);
            if constexpr (std::same_as<Effect, std::promise<void>>)
              target.set_value();
            else if constexpr (std::same_as<Effect, std::atomic<unsigned>>)
              ++target;
            else
              target();
          }};
}

// The task service belongs to the pipeline and never changes during a run.
struct PipelineTasks final {
  benchmark_internal::BenchmarkCompilePipeline pipeline;
  detail::CompileExecution& tasks = pipeline.execution();

  explicit PipelineTasks(std::size_t workers, detail::CompileExecutionLimits limits = {},
                         common::concurrency::CancellationObservation cancellation = {},
                         benchmark_internal::BenchmarkTraceSink trace = {})
      : pipeline(workers, {}, std::move(limits), cancellation, std::move(trace)) {}
};

template <std::same_as<mmltk::testsupport::TestGate>... Gates>
[[nodiscard]] auto cancel_after_release(detail::CompileExecution& tasks,
                                        mmltk::testsupport::TestGate& first, Gates&... rest) {
  return mmltk::testsupport::ScopedTestCleanup{[&]() noexcept {
    first.Release();
    (rest.Release(), ...);
    tasks.cancel();
  }};
}

// The observer borrows this non-movable flag for the entire worker lifetime.
struct BenchmarkCancellation final {
  std::atomic<bool> cancelled{false};
  const common::concurrency::CancellationObservation observation =
      common::concurrency::CancellationObservation::Atomic(cancelled);
};

void check_normal_compile_storage(const detail::CompileExecution&, std::uint64_t locked_bytes);
void check_compile_records_drained(const detail::CompileExecution&);
void check_compile_inputs_drained(const detail::CompileExecution&);
void release_and_drain_files(const mmltk::testsupport::TestGate&, detail::FileWorkQueue&);
void bind_benchmark_slots(benchmark_internal::BenchmarkCompilePipeline&,
                          benchmark_internal::BenchmarkSplitWriter&,
                          const benchmark_internal::PreparedBenchmarkSplit&);
// Materialize input and file extents before holding a CPU in cooperation cases.
// The returned task runs the writer's actual decode/resize/store kernel.
[[nodiscard]] detail::CompileExecution::Task prepare_benchmark_pixel(
    benchmark_internal::BenchmarkCompilePipeline&, benchmark_internal::BenchmarkSplitWriter&,
    std::uint32_t slot = 0);
[[nodiscard]] ImageEntry benchmark_entry(const benchmark_internal::EncodedImageRecord&);
void write_benchmark_fixture(
    const benchmark_internal::BenchmarkWriteRequest&,
    std::span<const std::shared_ptr<benchmark_internal::BenchmarkLabelChunk>>);

[[nodiscard]] inline benchmark_internal::PreparedBenchmarkSplit benchmark_train_split(
    std::vector<benchmark_internal::CachedImageSource> sources,
    std::vector<benchmark_internal::EncodedImageRecord> images) {
  return {.name = "train",
          .class_names = {"person"},
          .sources = std::move(sources),
          .images = std::move(images)};
}

// Selected IDs remain in the caller through extraction and callback retirement.
[[nodiscard]] inline benchmark_internal::ArchiveExtractionRequest coco_train_archive_request(
    std::filesystem::path archive, std::string identity, std::filesystem::path output,
    std::span<const std::uint64_t> ids, benchmark_internal::ArchiveImageIdParser parser) {
  return {.archive_path = std::move(archive),
          .source_identity = std::move(identity),
          .output_root = std::move(output),
          .source = "coco",
          .shard = "train2017",
          .selected_image_ids = ids,
          .image_id_parser = std::move(parser)};
}

[[nodiscard]] benchmark_internal::BenchmarkWriteRequest pixel_request(
    const benchmark_internal::PreparedBenchmarkSplit& split, std::filesystem::path output,
    std::uint32_t resolution = 8, int workers = 2,
    common::concurrency::CancellationObservation = {});
[[nodiscard]] benchmark_internal::BenchmarkWriteRequest pixel_request(
    benchmark_internal::BenchmarkCompilePipeline&,
    const benchmark_internal::PreparedBenchmarkSplit&, std::filesystem::path,
    std::uint32_t resolution = 8, int workers = 2, bool perceptual = false);

// Fixed slots borrow the split; the attempt retires them before their writer.
struct BoundBenchmarkWriter {
  benchmark_internal::BenchmarkWriteRequest request;
  benchmark_internal::BenchmarkSplitWriter writer;
  benchmark_internal::BenchmarkCompilePipeline::Attempt attempt;
  // Explicit binding leaves a standalone request's execution untouched.
  BoundBenchmarkWriter(benchmark_internal::BenchmarkCompilePipeline&,
                       benchmark_internal::BenchmarkWriteRequest&&,
                       bool use_actual_dimensions = false);
  explicit BoundBenchmarkWriter(benchmark_internal::BenchmarkWriteRequest,
                                bool use_actual_dimensions = false);
  BoundBenchmarkWriter(benchmark_internal::BenchmarkWriteRequest,
                       const std::filesystem::path& images, AnnotationSource);
};
}  // namespace mmltk::backend::data::testsupport
