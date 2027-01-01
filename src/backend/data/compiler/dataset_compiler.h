#pragma once
#include "compile_output_options.h"
#include "frameworks/reflection/reflected_declarations.h"
#include "backend/imaging/resample/image_resize.h"
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <mutex>
#include <optional>
#include "common/io/file_digest.h"
#include <memory>
#include "execution/detail/compile_execution_observer.h"
#include <string>
#include <string_view>
#include <type_traits>
#include "backend/data/catalog/class_catalog.h"
#include <utility>
#include <vector>
#include "common/types/cancellation_observation.h"
#include "mmltk/frameworks/reflection/materializer.h"
#include "backend/data/compiled/compiled_format.h"
#include "dataset_compile_phase.h"
#include "dataset_compile_progress.h"

namespace mmltk::backend::data {
class CompiledPublicationDirectory;

namespace detail {
template <class Value>
class CompileProgressDelivery;
struct DirectoryPublication;
enum class CompileTaskKind : std::uint8_t;
struct CompileExecutionSnapshot;
struct CompilePixelObservation;
}  // namespace detail

/// Observe directory compilation without affecting task identity or work admission.
struct DirectoryCompileObservation {
  /// Borrow caller state for the lifetime of the observation callbacks.
  void* context = nullptr;
  /// Report the task kind, image index and whether the task has completed.
  void (*task)(void*, detail::CompileTaskKind, std::uint32_t, bool completed) = nullptr;
  /// Deliver a named execution snapshot to the caller.
  void (*execution)(void*, std::string_view, const detail::CompileExecutionSnapshot&) = nullptr;
  /// Inspect pixel preparation for the identified source image.
  void (*pixel)(void*, std::uint32_t, const detail::CompilePixelObservation&) = nullptr;
  /// Select the execution observations requested by the caller.
  detail::CompileExecutionObservationDemand execution_demand =
      detail::CompileExecutionObservationDemand::all();
};

/// Keep stage counter coordination private to the directory compiler.
namespace compiler_internal {
struct ProgressCounter;
}

/// Count two steps per image plus one final step, adding one verification step per image for tensor
/// output.
[[nodiscard]] constexpr std::size_t directory_steps(std::size_t images, bool tensor) noexcept {
  return images * (tensor ? 3U : 2U) + 1U;
}

/// Snapshot aggregate work, per-track progress and timing for one compilation.
struct CompileProgress {
  /// Count completed work steps including any finalization credit.
  size_t done = 0;
  /// Give the full number of steps for the current scope.
  size_t total = 0;
  /// Measure whole seconds since the progress clock was reset.
  std::uint64_t elapsed_seconds = 0;
  /// Estimate whole seconds of remaining work from observed progress.
  std::uint64_t remaining_seconds = 0;
  /// Report completed steps per elapsed second using integer precision.
  std::uint64_t throughput_per_second = 0;
  /// Identify the stage associated with this observation.
  DatasetCompilePhase phase = DatasetCompilePhase::Labels;
  /// Expose acquisition, label and pixel progress independently.
  DatasetCompileTracks tracks{};
  /// Sum active workers across label and pixel stages.
  size_t active_workers = 0;
  /// Count annotations dropped while transforming the source geometry.
  std::uint64_t dropped_instances = 0;
};

/// Pair a bounded time-to-completion estimate with measured throughput.
struct ProgressEstimate final {
  /// Estimate seconds left, saturating at the representable maximum.
  std::uint64_t remaining_seconds = 0U;
  /// Give whole steps completed per second.
  std::uint64_t throughput_per_second = 0U;
  /// Compare both components of the progress estimate.
  bool operator==(const ProgressEstimate&) const = default;
};

/// Estimate throughput and remaining time using elapsed seconds, returning zeroes before measurable
/// progress.
[[nodiscard]] ProgressEstimate estimate_progress(std::uint64_t completed, std::uint64_t total,
                                                 std::uint64_t elapsed_seconds) noexcept;

/// Supply a nonthrowing callback with caller-owned state for progress delivery.
struct CompileProgressObserver final {
  /// Keep the callback context valid through final delivery.
  void* context = nullptr;
  /// Accept a borrowed progress snapshot without throwing.
  void (*report)(void*, const CompileProgress&) noexcept = nullptr;

  /// Invoke an installed reporter synchronously with its original context.
  void operator()(const CompileProgress& progress) const noexcept { report(context, progress); }
};

/// Collect stage counters and publish consistent compiler observations through optional delivery.
class CompileTelemetry {
public:
  /// Measure elapsed time against a monotonic clock.
  using Clock = std::chrono::steady_clock;
  /// Provide a nonthrowing time source for repeatable progress sampling.
  using Now = Clock::time_point (*)() noexcept;
  /// Start the progress clock with no delivery observer.
  CompileTelemetry() noexcept;
  /// Initialize image totals and arrange delivery when a reporter is present.
  explicit CompileTelemetry(size_t num_images, CompileProgressObserver observer = {},
                            Now now = &Clock::now);
  /// Release the progress delivery owner and its queued resources.
  ~CompileTelemetry();
  /// Wait for previously submitted progress observations to finish delivery.
  void flush();
  /// Read a point-in-time report for the currently recorded phase.
  [[nodiscard]] CompileProgress snapshot() const noexcept;

private:
  /// Separate the hot counters of each stage into aligned storage.
  struct alignas(64) StageProgress {
    /// Track the number of contributions finished by this stage.
    std::atomic<size_t> done{0U};
    /// Count workers currently participating in the stage.
    std::atomic<size_t> active_workers{0U};
  };

  /// Restart timing and counters with optional prepared-image credit and tensor verification.
  void reset(size_t num_images, size_t prepared = 0, bool tensor = false) noexcept;
  /// Replace the diagnostic count of discarded annotations.
  void set_dropped_instances(std::uint64_t count) noexcept;
  /// Compute totals and timing using the supplied phase for presentation.
  [[nodiscard]] CompileProgress snapshot(DatasetCompilePhase phase) const noexcept;
  /// Serialize a phase transition and submit its associated snapshot.
  void publish_semantic(DatasetCompilePhase phase) noexcept;
  /// Publish counter changes with optional boundary delivery.
  void publish_counter(bool boundary = false) noexcept;
  /// Accumulate preparation of annotation rows independently of pixels.
  StageProgress labels_;
  /// Accumulate image transformation independently of label work.
  StageProgress pixels_;
  /// Define the admitted population used to compute total work.
  std::atomic<size_t> num_images_{0U};
  /// Count images requiring verification, or zero for legacy files.
  std::atomic<size_t> verification_total_{};
  /// Measure completed tensor verification in image-equivalent steps.
  std::atomic<size_t> verified_{};
  /// Retain the last published stage for concurrent snapshot readers.
  std::atomic<DatasetCompilePhase> phase_{DatasetCompilePhase::Planning};
  /// Share the dropped annotation count with observing threads.
  std::atomic<std::uint64_t> dropped_instances_{0U};
  /// Retain the reporter and its borrowed context while delivery is enabled.
  CompileProgressObserver observer_{};
  /// Serialize phase and counter notifications from concurrent workers.
  std::mutex publication_mutex_;
  /// Read the selected clock consistently across resets and estimates.
  const Now now_ = &Clock::now;
  /// Store the starting time in native clock ticks for atomic reads.
  std::atomic<Clock::duration::rep> started_at_rep_;
  /// Own the optional queue that delivers snapshots to the observer.
  std::unique_ptr<detail::CompileProgressDelivery<CompileProgress>> delivery_;
  friend class DatasetCompiler;
  friend struct compiler_internal::ProgressCounter;
};
/// Classify a recoverable issue found while compiling source annotations.
enum class CompileDiagnosticKind : uint8_t {
  /// Report a source instance that loses its support at the target resolution.
  kDroppedInstanceAfterResize,
  /// Report disagreement between supplied box coordinates and the source mask.
  kSourceBoundingBoxMismatch,
};

/// Locate one annotation issue and record the geometry needed to inspect it.
struct CompileDiagnostic {
  /// Select which source or resize discrepancy was observed.
  CompileDiagnosticKind kind = CompileDiagnosticKind::kDroppedInstanceAfterResize;
  /// Identify the annotation file containing the affected record.
  std::string annotation_path;
  /// Name the category associated with the affected object.
  std::string class_name;
  /// Identify the one-based line in the source annotation file.
  size_t line = 0;
  /// Give the original canvas width in pixels.
  uint32_t source_width = 0;
  /// Give the original canvas height in pixels.
  uint32_t source_height = 0;
  /// Give the compiled canvas width in pixels.
  uint32_t target_width = 0;
  /// Give the compiled canvas height in pixels.
  uint32_t target_height = 0;
  /// Count pixels covered by the source mask before projection.
  size_t source_foreground = 0;
  // CLEANUP-IGNORE: Diagnostic bounding boxes are fixed ABI facts, unrelated to reflected settings paths.
  /// Retain the four source coordinates supplied for the bounding box.
  std::array<double, 4> declared_bbox{};
  // CLEANUP-IGNORE: The measured mask box is a separate compiler diagnostic fact with the same fixed extent.
  /// Retain the four bounds measured from the original mask.
  std::array<double, 4> mask_bbox{};
};

/// Combine directory inputs, image conversion, worker placement and output storage choices.
struct CompilerConfig {
  /// Choose how the source rectangle maps to the target canvas.
  mmltk::backend::imaging::resample::ImageResizeMode resize_mode =
      mmltk::backend::imaging::resample::kDefaultResizeMode;
  /// Select the RGB sampling algorithm used for image conversion.
  mmltk::backend::imaging::resample::RgbResizeMethod resize_method =
      mmltk::backend::imaging::resample::kDefaultResizeMethod;
  /// Request perceptual filtering for supported reductions.
  bool perceptual_downscale = mmltk::backend::imaging::resample::kDefaultPerceptualDownscale;
  // CLEANUP-IGNORE: Compiler input/output paths remain backend execution facts with canonical reflected limits.
  /// Name the input dataset directory containing the selected partitions.
  MMLTK_MAX_PATH_BYTES std::string source_dir;
  /// Name the directory receiving compiled artifacts.
  MMLTK_MAX_PATH_BYTES std::string output_dir;
  /// Identify the partition being compiled within the input dataset.
  MMLTK_MAX_NAME_BYTES std::string split;
  /// Set a positive output width within the image extent limit.
  MMLTK_MINIMUM(std::uint32_t, 1U)
  MMLTK_MAXIMUM(std::uint32_t, MAX_IMAGE_EXTENT) uint32_t target_width = 432;
  /// Set a positive output height within the image extent limit.
  MMLTK_MINIMUM(std::uint32_t, 1U)
  MMLTK_MAXIMUM(std::uint32_t, MAX_IMAGE_EXTENT) uint32_t target_height = 432;
  // CLEANUP-IGNORE: Compiler worker controls are backend execution fields, distinct from training request controls.
  /// Limit workers to eligible CPUs, using the full domain for zero or minus one.
  MMLTK_MINIMUM(int, -1) int num_workers = -1;
  /// Carry the requested nonnegative mask batch size for CUDA processing.
  MMLTK_MINIMUM(int, 0) int cuda_mask_batch_size = 0;
  /// Select a nonnegative CUDA device ordinal for compilation.
  MMLTK_MINIMUM(int, 0) int cuda_device_id = 0;
  /// Restrict execution to distinct nonnegative CPU identifiers when supplied.
  MMLTK_MAX_ITEMS(mmltk::frameworks::reflection::kMaximumCpuIdentifiers)
  std::vector<int> worker_cpus{};
  /// Borrow an optional list for best-effort diagnostics appended in image and line order.
  std::vector<CompileDiagnostic>* diagnostics = nullptr;
  /// Borrow optional task and execution hooks during compilation.
  const DirectoryCompileObservation* observation = nullptr;
  /// Configure the format, placement and capacity admitted before writing.
  CompileOutputOptions layout{};
};
MMLTK_REFLECT_FIELDS(CompilerConfig)
struct BenchmarkCompilerConfig;

/// Copy shared storage and image conversion choices after checking field compatibility against the
/// compiler schema.
template <class Config, class Request>
  requires(std::same_as<Config, CompilerConfig> || std::same_as<Config, BenchmarkCompilerConfig>)
void apply_compile_options(Config& config, const Request& request) {
  // Check each selection against the flat compiler schema without reflecting execution state.
  const auto copy = [&](auto select) {
    constexpr auto member = select.template operator()<CompilerConfig>();
    static_assert(!frameworks::reflection::materialized_member_name<member>().empty());
    /// Require matching source and destination member types for each selected option.
    using Value = std::remove_reference_t<decltype(std::declval<CompilerConfig&>().*member)>;
    constexpr Value Request::* source = select.template operator()<Request>();
    constexpr Value Config::* destination = select.template operator()<Config>();
    config.*destination = request.*source;
  };
  copy([]<class T> { return &T::layout; });
  copy([]<class T> { return &T::perceptual_downscale; });
  copy([]<class T> { return &T::resize_mode; });
  copy([]<class T> { return &T::resize_method; });
}
/// Distinguish the configuration constraint that prevented directory compilation.
enum class CompilerConfigViolation : std::uint8_t {
  /// Require both a source and an output path.
  MissingStorage,
  /// Flag incompatible output settings or a reflected field outside its limits.
  InvalidStorage,
  /// Reject repeated or negative processor identifiers.
  InvalidWorkerCpu,
};
static_assert(mmltk::frameworks::reflection::ingress_policies_are_valid<CompilerConfig>());

/// Check required paths, layout constraints and worker identifiers without performing filesystem
/// admission.
[[nodiscard]] inline std::expected<void, CompilerConfigViolation> validate_compiler_config(
    const CompilerConfig& config) noexcept {
  if (config.source_dir.empty() || config.output_dir.empty()) {
    return std::unexpected(CompilerConfigViolation::MissingStorage);
  }
  if (!valid_compile_output(config.layout) ||
      mmltk::frameworks::reflection::validate_reflected_fields(config)) {
    return std::unexpected(CompilerConfigViolation::InvalidStorage);
  }
  if (!mmltk::frameworks::reflection::unique_nonnegative_identifiers(config.worker_cpus)) {
    return std::unexpected(CompilerConfigViolation::InvalidWorkerCpu);
  }
  return {};
}

/// Return the diagnostic text associated with a configuration violation.
[[nodiscard]] inline constexpr std::string_view compiler_config_validation_message(
    const CompilerConfigViolation violation) noexcept {
  switch (violation) {
    case CompilerConfigViolation::MissingStorage:
      return "dataset compilation requires source and output directories";
    case CompilerConfigViolation::InvalidStorage:
      return "dataset compilation field violates its reflected application policy";
    case CompilerConfigViolation::InvalidWorkerCpu:
      return "dataset compilation worker CPUs must be unique non-negative identifiers";
  }
  return "invalid dataset compiler configuration";
}

/// Retain the name and declared population of one admitted partition.
struct DatasetCompileSplitPlan {
  /// Select the numbered asset directory for this partition.
  std::string split;
  /// Count the expected input images before compilation.
  std::uint32_t image_count = 0;
  /// Compare both partition identity and image count.
  bool operator==(const DatasetCompileSplitPlan&) const = default;
};

/// Keep scanning results and shared publication state for all requested partitions.
struct DatasetCompilePlan {
  /// Retain the effective compiler settings used to admit the plan.
  CompilerConfig config;
  /// Share the ordered categories and keypoint schemas across partitions.
  catalog::ClassCatalog class_catalog;
  /// Record the input category numbering origin for normalization.
  std::uint8_t source_category_base = 0;
  /// Keep partition populations in the requested compilation order.
  std::vector<DatasetCompileSplitPlan> splits;

  /// Sum work across partitions, charging one finalization step for the entire tensor generation.
  [[nodiscard]] size_t total_steps() const noexcept {
    size_t total = 0;
    const bool joint = config.layout.format == CompileFormat::Tensor13;
    for (const auto& split : splits)
      total += joint ? split.image_count : directory_steps(split.image_count, false);
    return joint && !splits.empty() ? directory_steps(total, true) : total;
  }

private:
  friend class DatasetCompiler;
  /// Share the output lock, capacity ledger and staged journals between split calls.
  std::shared_ptr<detail::DirectoryPublication> publication;
};

/// Plan a directory dataset once and compile each admitted partition by index.
class DatasetCompiler {
public:
  /// Scan and admit the requested splits with cancellation and optional outer staging ownership.
  static DatasetCompilePlan prepare(
      CompilerConfig config, const std::vector<std::string>& splits,
      mmltk::common::concurrency::CancellationObservation cancellation = {},
      CompiledPublicationDirectory* staging = nullptr);
  /// Compile one planned split and return producer evidence only from the call sealing the complete
  /// tensor generation.
  static std::optional<common::io::FileSnapshot> compile(
      const DatasetCompilePlan& plan, size_t split_index, CompileTelemetry* telemetry = nullptr,
      mmltk::common::concurrency::CancellationObservation cancellation = {});
};
}  // namespace mmltk::backend::data
