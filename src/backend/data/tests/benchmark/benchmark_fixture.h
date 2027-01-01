#pragma once
#include "backend/data/benchmark/pipeline/detail/benchmark_trace.h"
#include "backend/data/benchmark/benchmark_dataset_compiler.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace arrow {
class Status;
class DataType;
class Schema;
}  // namespace arrow

namespace parquet {
class ArrowWriterProperties;
class WriterProperties;
}  // namespace parquet
struct archive_entry;

namespace mmltk::backend::data::benchmark_internal {
class BenchmarkCompilePipeline;
class ProgressReporter;
class IndexingProgressTotals;
struct DownloadRequest;
struct NormalizedAnnotationBuilder;
struct NormalizedAnnotationIndex;
class NormalizedAnnotationReadView;
}  // namespace mmltk::backend::data::benchmark_internal

namespace mmltk::backend::data::testsupport {
[[nodiscard]] benchmark_internal::NormalizedAnnotationIndex fixture_index(
    const benchmark_internal::NormalizedAnnotationBuilder&);
[[nodiscard]] const benchmark_internal::NormalizedAnnotationIndex& fixture_index(
    const benchmark_internal::NormalizedAnnotationIndex&);
// Arrow/Parquet definitions remain implementation dependencies for consumers
// that only need ordinary profile fixtures. Malformed-schema tests opt in.
void arrow_ok(const arrow::Status&);
void set_private_archive_entry(archive_entry*, std::size_t bytes);
[[nodiscard]] std::shared_ptr<arrow::DataType> coconut_parquet_segment_type(bool integer_area);
[[nodiscard]] std::shared_ptr<arrow::Schema> coconut_parquet_schema(bool integer_area = false);
void write_coconut_parquet(const std::filesystem::path&, const nlohmann::json&,
                           std::shared_ptr<arrow::Schema> = {}, std::int64_t group_rows = 1,
                           std::shared_ptr<parquet::ArrowWriterProperties> = {},
                           std::shared_ptr<parquet::WriterProperties> = {});
enum class FixtureImageEncoding : std::uint8_t {
  Png,
  Jpeg
};
MMLTK_REFLECT_ENUM(FixtureImageEncoding)

struct ProfileImageFixture {
  std::uint32_t width = 0, height = 0;
  std::vector<std::uint8_t> encoded;
};

[[nodiscard]] ProfileImageFixture profile_image_fixture(std::uint32_t width, std::uint32_t height,
                                                        FixtureImageEncoding,
                                                        std::uint32_t seed = 7,
                                                        std::size_t byte_limit = 256U << 20);
// Bounded PAX/gzip source with deterministic member names, including a long
// first pathname. Preflight logical bytes and tar overhead before writing.
[[nodiscard]] std::vector<std::string> profile_archive_fixture(const std::filesystem::path&,
                                                               std::span<const ProfileImageFixture>,
                                                               std::span<const std::size_t> order,
                                                               std::uint64_t byte_limit = 16U
                                                                                          << 20);
// Preflight every actual RGB extent and peak decoder workspace before retaining
// any pixels. Limits are explicit so standard cases use small real fixtures.
[[nodiscard]] std::vector<std::vector<std::uint8_t>> retained_profile_rgb(
    std::span<const ProfileImageFixture>, std::size_t retained_limit, std::size_t workspace_limit);
// Deterministic source-ordered rows: every fourth image is a background.
[[nodiscard]] benchmark_internal::NormalizedAnnotationReadView pipeline_annotation_fixture(
    std::span<const ProfileImageFixture>, std::span<const std::size_t> order);

// Bounded immutable native source/original fixtures. The production importer
// owns scheduling, deferred recovery, staged output, and component assembly.
class PipelineNativeFixture final {
  struct Impl;
  std::unique_ptr<Impl> impl_;

public:
  PipelineNativeFixture(const std::filesystem::path&, std::span<const ProfileImageFixture>,
                        std::span<const std::size_t>, bool dropped);
  ~PipelineNativeFixture();
  [[nodiscard]] std::uint64_t workspace_bytes() const;
  [[nodiscard]] const std::string& input_identity() const;
  [[nodiscard]] benchmark_internal::NormalizedAnnotationReadView run(
      benchmark_internal::BenchmarkCompilePipeline&, const benchmark_internal::BenchmarkTraceSink&);
};

template <class Payload = std::string_view, std::size_t N>
auto count_event(const char (&name)[N], auto& count) {
  return [&name, &count](std::string_view event, Payload) {
    if (event == std::string_view{name, N - 1})
      ++count;
  };
}

// Enabled only by MMLTK_TEST_BENCHMARK_TRACE for focused failure diagnosis.
[[nodiscard]] benchmark_internal::BenchmarkTraceSink benchmark_trace();

// Synchronously borrowed fields can serve both diagnostics and the test observer.
class BenchmarkTraceFields final {
  std::string_view fields_;
  std::optional<nlohmann::json> parsed_;

public:
  explicit BenchmarkTraceFields(std::string_view fields) : fields_(fields) {}

  [[nodiscard]] const nlohmann::json& operator()();
};

[[nodiscard]] BenchmarkTraceCallback benchmark_trace_callback(
    benchmark_internal::BenchmarkTraceSink);
// Seed the mixed known/unknown Coconut extents at the reported progress boundary.
[[nodiscard]] benchmark_internal::IndexingProgressTotals& mixed_coconut_row_progress(
    benchmark_internal::ProgressReporter&);
[[nodiscard]] std::string benchmark_semantics(const std::filesystem::path&);
void seed_partial_benchmark_download(const benchmark_internal::DownloadRequest&,
                                     std::span<const std::uint8_t>);
}  // namespace mmltk::backend::data::testsupport
