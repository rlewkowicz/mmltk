#pragma once
#include "src/backend/data/compiler/compile_output_options.h"
#include "src/frameworks/reflection/reflected_declarations.h"
#include "src/backend/imaging/resample/image_resize.h"
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include "src/common/io/file_digest.h"
#include <memory>
#include "src/backend/data/detail/compile_progress_delivery.h"
#include "src/backend/data/detail/compile_execution_observer.h"
#include <string>
#include <string_view>
#include <type_traits>
#include "src/backend/data/catalog/class_catalog.h"
#include <utility>
#include <vector>
#include "src/common/types/cancellation_observation.h"
#include "src/frameworks/reflection/include/mmltk/frameworks/reflection/materializer.h"
#include "src/backend/data/compiled/compiled_format.h"
#include "src/backend/data/compiler/dataset_compile_phase.h"
#include "src/backend/data/compiler/dataset_compile_progress.h"
namespace mmltk::backend::data {
class CompiledPublicationDirectory;
namespace detail {
struct DirectoryPublication;
enum class CompileTaskKind : std::uint8_t;
struct CompileExecutionSnapshot;
struct CompilePixelObservation;
}  // namespace detail
// Optional effect-only observations. Callbacks never govern slot identity or admission.
struct DirectoryCompileObservation {
 void* context = nullptr;
 void (*task)(void*, detail::CompileTaskKind, std::uint32_t, bool completed) = nullptr;
 void (*execution)(void*, std::string_view, const detail::CompileExecutionSnapshot&) = nullptr;
 void (*pixel)(void*, std::uint32_t, const detail::CompilePixelObservation&) = nullptr;
 detail::CompileExecutionObservationDemand execution_demand = detail::CompileExecutionObservationDemand::all();
};
namespace compiler_internal {
struct ProgressCounter;
}
[[nodiscard]] constexpr std::size_t directory_steps(std::size_t images, bool tensor) noexcept { return images * (tensor ? 3U : 2U) + 1U; }
struct CompileProgress {
 size_t done = 0;
 size_t total = 0;
 std::uint64_t elapsed_seconds = 0;
 std::uint64_t remaining_seconds = 0;
 std::uint64_t throughput_per_second = 0;
 DatasetCompilePhase phase = DatasetCompilePhase::Labels;
 DatasetCompileTracks tracks{};
 size_t active_workers = 0;
 std::uint64_t dropped_instances = 0;
};
struct ProgressEstimate final {
 std::uint64_t remaining_seconds = 0U;
 std::uint64_t throughput_per_second = 0U;
 bool operator==(const ProgressEstimate&) const = default;
};
[[nodiscard]] ProgressEstimate estimate_progress(std::uint64_t completed, std::uint64_t total, std::uint64_t elapsed_seconds) noexcept;
struct CompileProgressObserver final {
 void* context = nullptr;
 void (*report)(void*, const CompileProgress&) noexcept = nullptr;
 void operator()(const CompileProgress& progress) const noexcept { report(context, progress); }
};
class CompileTelemetry {
public:
 using Clock = std::chrono::steady_clock;
 using Now = Clock::time_point (*)() noexcept;
 CompileTelemetry() noexcept;
 explicit CompileTelemetry(size_t num_images, CompileProgressObserver observer = {}, Now now = &Clock::now);
 ~CompileTelemetry();
 void flush();
 [[nodiscard]] CompileProgress snapshot() const noexcept;

private:
 struct alignas(64) StageProgress {
  std::atomic<size_t> done{0U};
  std::atomic<size_t> active_workers{0U};
 };
 void reset(size_t num_images, size_t prepared = 0, bool tensor = false) noexcept;
 void add_label_done(size_t count) noexcept;
 void add_pixel_done(size_t count) noexcept;
 void enter_labels() noexcept;
 void enter_pixels() noexcept;
 void begin_label_worker() noexcept;
 void end_label_worker() noexcept;
 void begin_pixel_worker() noexcept;
 void end_pixel_worker() noexcept;
 void enter_syncing() noexcept;
 void enter_finalizing() noexcept;
 void enter_publishing() noexcept;
 void set_dropped_instances(std::uint64_t count) noexcept;
 [[nodiscard]] CompileProgress snapshot(DatasetCompilePhase phase) const noexcept;
 void publish_semantic(DatasetCompilePhase phase) noexcept;
 void publish_counter(bool boundary = false) noexcept;
 StageProgress labels_;
 StageProgress pixels_;
 std::atomic<size_t> num_images_{0U}, verification_total_{}, verified_{};
 std::atomic<DatasetCompilePhase> phase_{DatasetCompilePhase::Planning};
 std::atomic<std::uint64_t> dropped_instances_{0U};
 CompileProgressObserver observer_{};
 std::mutex publication_mutex_;
 const Now now_ = &Clock::now;
 std::atomic<Clock::duration::rep> started_at_rep_;
 std::unique_ptr<detail::CompileProgressDelivery<CompileProgress>> delivery_;
 friend class DatasetCompiler;
 friend struct compiler_internal::ProgressCounter;
};
enum class CompileDiagnosticKind : uint8_t {
 kDroppedInstanceAfterResize,
 kSourceBoundingBoxMismatch,
};
struct CompileDiagnostic {
 CompileDiagnosticKind kind = CompileDiagnosticKind::kDroppedInstanceAfterResize;
 std::string annotation_path;
 std::string class_name;
 size_t line = 0;
 uint32_t source_width = 0;
 uint32_t source_height = 0;
 uint32_t target_width = 0;
 uint32_t target_height = 0;
 size_t source_foreground = 0;
 // CLEANUP-IGNORE: Diagnostic bounding boxes are fixed ABI facts, unrelated to reflected settings paths.
 std::array<double, 4> declared_bbox{};
 // CLEANUP-IGNORE: The measured mask box is a separate compiler diagnostic fact with the same fixed extent.
 std::array<double, 4> mask_bbox{};
};
struct CompilerConfig {
 mmltk::backend::imaging::resample::ImageResizeMode resize_mode = mmltk::backend::imaging::resample::ImageResizeMode::Stretch;
 mmltk::backend::imaging::resample::RgbResizeMethod resize_method = mmltk::backend::imaging::resample::RgbResizeMethod::Native;
 bool perceptual_downscale = false;
 // CLEANUP-IGNORE: Compiler input/output paths remain backend execution facts with canonical reflected limits.
 MMLTK_MAX_PATH_BYTES std::string source_dir;
 MMLTK_MAX_PATH_BYTES std::string output_dir;
 MMLTK_MAX_NAME_BYTES std::string split;
 MMLTK_MINIMUM(std::uint32_t, 1U) MMLTK_MAXIMUM(std::uint32_t, MAX_IMAGE_EXTENT) uint32_t target_width = 432;
 MMLTK_MINIMUM(std::uint32_t, 1U) MMLTK_MAXIMUM(std::uint32_t, MAX_IMAGE_EXTENT) uint32_t target_height = 432;
 // CLEANUP-IGNORE: Compiler worker controls are backend execution fields, distinct from training request controls.
 MMLTK_MINIMUM(int, -1) int num_workers = -1;
 MMLTK_MINIMUM(int, 0) int cuda_mask_batch_size = 0;
 MMLTK_MINIMUM(int, 0) int cuda_device_id = 0;
 MMLTK_MAX_ITEMS(mmltk::frameworks::reflection::kMaximumCpuIdentifiers) std::vector<int> worker_cpus {};
 std::vector<CompileDiagnostic>* diagnostics = nullptr;
 const DirectoryCompileObservation* observation = nullptr;
 CompileOutputOptions layout{};
};
MMLTK_REFLECT_FIELDS(CompilerConfig)
enum class CompilerConfigViolation : std::uint8_t {
 MissingStorage,
 InvalidStorage,
 InvalidWorkerCpu,
};
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<CompilerConfig>());
[[nodiscard]] inline std::expected<void, CompilerConfigViolation> validate_compiler_config(const CompilerConfig& config) noexcept {
 if (config.source_dir.empty() || config.output_dir.empty()) { return std::unexpected(CompilerConfigViolation::MissingStorage); }
 if (!valid_compile_output(config.layout) || mmltk::frameworks::reflection::validate_reflected_fields(config)) { return std::unexpected(CompilerConfigViolation::InvalidStorage); }
 if (!mmltk::frameworks::reflection::unique_nonnegative_identifiers(config.worker_cpus)) { return std::unexpected(CompilerConfigViolation::InvalidWorkerCpu); }
 return {};
}
[[nodiscard]] inline constexpr std::string_view compiler_config_validation_message(const CompilerConfigViolation violation) noexcept {
 switch (violation) {
  case CompilerConfigViolation::MissingStorage: return "dataset compilation requires source and output directories";
  case CompilerConfigViolation::InvalidStorage: return "dataset compilation field violates its reflected application policy";
  case CompilerConfigViolation::InvalidWorkerCpu: return "dataset compilation worker CPUs must be unique non-negative identifiers";
 }
 return "invalid dataset compiler configuration";
}
struct DatasetCompileSplitPlan {
 std::string split;
 std::uint32_t image_count = 0;
 bool operator==(const DatasetCompileSplitPlan&) const = default;
};
struct DatasetCompilePlan {
 CompilerConfig config;
 catalog::ClassCatalog class_catalog;
 std::uint8_t source_category_base = 0;
 std::vector<DatasetCompileSplitPlan> splits;
 [[nodiscard]] size_t total_steps() const noexcept {
  size_t total = 0;
  const bool joint = config.layout.format == CompileFormat::Tensor13;
  for (const auto& split : splits) total += joint ? split.image_count : directory_steps(split.image_count, false);
  return joint && !splits.empty() ? directory_steps(total, true) : total;
 }

private:
 friend class DatasetCompiler;
 std::shared_ptr<detail::DirectoryPublication> publication;
};
class DatasetCompiler {
public:
 static DatasetCompilePlan prepare(
  CompilerConfig config, const std::vector<std::string>& splits, mmltk::common::concurrency::CancellationObservation cancellation = {}, CompiledPublicationDirectory* staging = nullptr);
 // Only the call sealing the complete tensor generation returns its producer snapshot.
 static std::optional<common::io::FileSnapshot> compile(
  const DatasetCompilePlan& plan, size_t split_index, CompileTelemetry* telemetry = nullptr, mmltk::common::concurrency::CancellationObservation cancellation = {});
};
}  // namespace mmltk::backend::data
