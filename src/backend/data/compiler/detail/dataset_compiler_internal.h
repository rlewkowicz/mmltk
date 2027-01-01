#pragma once  // backend.data private implementation boundary
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include "image_decoder.h"
#include "compile_execution.h"
#include "detail/compiled_label_workspace.h"
#include <span>
#include <string>
#include <vector>
#include "catalog/class_catalog.h"
#include "compiled/compiled_file_layout.h"
#include "compiler/dataset_compiler.h"
#include "common/io/file_memory.h"
#include "storage/compiled_slot_storage.h"
#include "storage/file_work_queue.h"

namespace mmltk::backend::data::compiler_internal {
/// Abort directory processing when the supplied cancellation observation requests it.
void check_compilation_cancelled(mmltk::common::concurrency::CancellationObservation);

/// Collect the source vocabulary and partition populations before admitting output work.
struct DatasetScan {
  /// Share the normalized ordered class and keypoint declarations across inputs.
  catalog::ClassCatalog class_catalog;
  /// Preserve the source numbering origin for checking category identifiers.
  std::uint8_t source_category_base = 0;
  /// List each requested partition and its declared or scanned image count.
  std::vector<DatasetCompileSplitPlan> splits;
};

/// Return the compiled index together with label bounds and diagnostic totals.
struct LabelBlocks {
  /// Keep one compiled entry per numbered input in source order.
  std::vector<ImageEntry> index;
  /// Bound the instance storage required by the most populated image.
  std::uint32_t max_instances_per_image = 0;
  /// Accumulate annotations discarded during geometry conversion.
  std::uint64_t dropped_instances = 0;
};

/// Credit completed images to one optional telemetry stage.
struct ProgressCounter {
  /// Select which independently tracked counter receives this work.
  enum class Stage : std::uint8_t {
    /// Credit an image's annotation processing.
    kLabels,
    /// Credit an image's pixel conversion.
    kPixels
  };
  /// Bind the chosen stage or disable counting when telemetry is absent.
  ProgressCounter(CompileTelemetry* telemetry, Stage stage) noexcept;
  /// Add completed items atomically and notify at the stage's population boundary.
  void add_completed(size_t count) noexcept;

private:
  friend class ProgressBatch;
  /// Borrow the compiler telemetry receiving change notifications.
  CompileTelemetry* telemetry_;
  /// Point to the selected stage counters or remain null when disabled.
  CompileTelemetry::StageProgress* stage_;
};

/// Count an active worker for the lifetime of a progress batch.
class ProgressBatch {
public:
  /// Increment worker activity only when a live stage is supplied.
  explicit ProgressBatch(ProgressCounter* counter) noexcept;
  /// Prohibit copying a batch's single active-worker claim.
  ProgressBatch(const ProgressBatch&) = delete;
  /// Prevent reassignment from losing a live activity count.
  ProgressBatch& operator=(const ProgressBatch&) = delete;
  /// Release the active-worker count on every exit.
  ~ProgressBatch();
  /// Credit one completed item when tracking is enabled.
  void increment() noexcept;

private:
  /// Borrow the selected counter while the batch is active.
  ProgressCounter* counter_ = nullptr;
};

/// Own parser state and scratch across bounded label steps independently of the executing worker.
class DirectoryLabels final {
  struct Parser;
  struct Impl;
  /// Keep the normal-size parser ready for successive images.
  std::unique_ptr<Parser> parser_;
  /// Retain the current image's source views and charged continuation state.
  std::unique_ptr<Impl> impl_;

public:
  /// Allocate the reusable parser against the execution budget.
  explicit DirectoryLabels(detail::CompileExecution&);
  /// Release outstanding per-image state before freeing the parser.
  ~DirectoryLabels();
  /// Keep each parsing context and its allowances under a single owner.
  DirectoryLabels(const DirectoryLabels&) = delete;
  /// Prevent replacing an active continuation by copying another context.
  DirectoryLabels& operator=(const DirectoryLabels&) = delete;
  /// Size annotation storage from source width, longest line, label capacity and optional keypoint
  /// support.
  [[nodiscard]] static detail::CompileResources resources(
      std::uint32_t width, std::size_t maximum_line,
      std::size_t label_capacity = detail::CompiledLabelWorkspace::initial_capacity,
      bool keypoints = false);
  /// Start a numbered image using admitted storage and borrowed input, configuration and catalog
  /// through completion.
  void begin(std::uint32_t image_index, detail::CompileAllowance,
             std::span<const std::uint8_t> input, std::size_t maximum_line, const ImageHeader&,
             const CompilerConfig&, const catalog::ClassCatalog&, std::uint8_t category_base,
             std::filesystem::path annotation, std::filesystem::path image,
             std::size_t label_capacity);
  /// Advance cancellable parsing until the image extent is known, returning true even if a larger
  /// output lease is needed.
  [[nodiscard]] bool step(mmltk::common::concurrency::CancellationObservation);
  /// Borrow the measured image entry after processing finishes.
  [[nodiscard]] const ImageEntry& entry() const;
  /// Transfer packed labels to the writer or throw if validation did not complete within the lease.
  [[nodiscard]] detail::CompiledLabelWorkspace::OutputLease release_output();
  /// Drain diagnostic records into the caller's list, dropping any that cannot be appended.
  void take_diagnostics(std::vector<CompileDiagnostic>&);
  /// Discard the current image state while keeping reusable parser capacity.
  void reset() noexcept;
};

/// Set the ordinary encoded input window to 32 MiB.
inline constexpr std::size_t directory_encoded_window = 32U << 20;
/// Provision the standard parser for annotation lines up to 64 KiB.
inline constexpr std::size_t directory_line_window = 64U << 10;
/// Schedule numbered image and label work within shared execution and file queues and return the
/// completed index.
LabelBlocks compile_directory_images(const std::filesystem::path&, std::uint32_t images,
                                     const CompilerConfig&, const catalog::ClassCatalog&,
                                     std::uint8_t category_base, detail::CompiledSlotStorage&,
                                     detail::CompileExecution&, detail::FileWorkQueue&,
                                     ProgressCounter* labels, ProgressCounter* pixels,
                                     mmltk::common::concurrency::CancellationObservation);
/// Use all eligible processors for automatic sizing or clamp a positive request to the nonempty
/// domain.
int resolve_num_workers(int configured_workers, std::span<const int> worker_cpus);
/// Inspect requested partitions and their common class catalog while observing cancellation.
DatasetScan scan_dataset(const CompilerConfig& config, const std::vector<std::string>& splits,
                         mmltk::common::concurrency::CancellationObservation cancellation = {});
}  // namespace mmltk::backend::data::compiler_internal
