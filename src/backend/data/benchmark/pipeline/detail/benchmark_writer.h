#pragma once  // backend.data private implementation boundary
#include "compiled/compiled_block_target.h"
#include "benchmark_trace.h"
#include "storage/staged_artifact.h"
#include "compile_execution.h"
#include "images/benchmark_image_facts.h"
#include "images/benchmark_image_input.h"
#include "compile_resources.h"
#include "detail/compiled_label_workspace.h"
#include "compile_pixel_workspace.h"
#include "storage/compiled_slot_storage.h"
#include <array>
#include <cstdint>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <span>
#include <memory>
#include <optional>
#include <utility>
#include <stdexcept>
#include <string>
#include <vector>
#include "compiled/compiled_format.h"
#include "compiled/compiled_file_utils.h"
#include "backend/imaging/resample/image_resize.h"
#include "common/types/cancellation_observation.h"

namespace mmltk::backend::data::benchmark_internal {
/// Carries borrowed descriptor and workspace credit into split operations.
using mmltk::backend::data::detail::CompileAllowance;
/// Describes the admission requirements of prepared image inputs.
using mmltk::backend::data::detail::CompileResources;
/// Identifies work classes used for standalone pixel execution.
using mmltk::backend::data::detail::CompileTaskKind;
class BenchmarkCompilePipeline;
struct BenchmarkLabelChunk;

/// Identifies a source of cached images referenced by split-local indices.
struct CachedImageSource {
  /// Locates encoded files by their source image IDs.
  std::filesystem::path root;
};

/// Joins a source image's identity and geometry with the expected compiled label count.
struct EncodedImageRecord {
  /// Identifies an image within its source directory independently of output position.
  std::uint64_t source_image_id = 0;
  /// Gives original width in pixels or zero before geometry is established.
  std::uint32_t source_width = 0;
  /// Gives original height in pixels or zero before geometry is established.
  std::uint32_t source_height = 0;
  /// Counts expected stored instances for final annotation consistency checks.
  std::uint16_t label_count = 0;
  /// Selects a cache root from the containing split's source table.
  std::uint16_t source_index = 0;
  /// Preserves dataset provenance in the compiled index.
  AnnotationSource annotation_source = AnnotationSource::Generic;
};

/// Groups selected image metadata, source roots and class order for one output split.
struct PreparedBenchmarkSplit {
  /// Names the split used for staged files and progress reporting.
  std::string name;
  /// Orders class names by their compiled category index.
  std::vector<std::string> class_names;
  /// Owns the cache roots addressed by image records.
  std::vector<CachedImageSource> sources;
  /// Lists the selected membership independently of physical allocation order.
  std::vector<EncodedImageRecord> images;
  /// Counts stored instances across selected images.
  std::size_t labels = 0;
  /// Counts mask run pairs across selected images.
  std::size_t runs = 0;
};

/// Transfers a sealed staged file and its metadata to the publication owner.
struct BenchmarkSealedSplit final {
  /// Owns the sealed file awaiting publication or tensor conversion.
  detail::StagedArtifact artifact;
  /// Describes the intended path, compiled header and shared class catalog.
  CompiledDatasetInfo info;
  /// Carries verified source records for deferred tensor pixel generation.
  detail::TensorPixelSources pixels{};
};
class ProgressReporter;

/// Pairs a borrowed reporter context with completion and withdrawal notifications.
struct BenchmarkWriteProgressEvent final {
  /// Binds a reporter that the caller must retain until all writer work settles.
  [[nodiscard]] static BenchmarkWriteProgressEvent bind(ProgressReporter& reporter) noexcept;
  /// Borrows callback state shared by completion and invalidation notifications.
  void* context = nullptr;
  /// Credits one newly completed physical image.
  void (*image_completed)(void*) = nullptr;
  /// Withdraws the supplied count of previously credited images.
  void (*images_invalidated)(void*, std::uint64_t) = nullptr;

  /// Reports one completed image when a callback is installed.
  void operator()() const {
    if (image_completed != nullptr) {
      image_completed(context);
    }
  }

  /// Indicates whether individual completions have a receiver.
  [[nodiscard]] explicit operator bool() const noexcept { return image_completed != nullptr; }
};

/// Observes a cache root and source-local image ID for the duration of the callback.
using BenchmarkImageReadObserver = std::function<void(const std::filesystem::path&, std::uint64_t)>;

/// Combines borrowed membership and worker settings with staging, pixel policy and observation
/// hooks.
struct BenchmarkWriteRequest {
  /// Borrows the membership and catalog to process for this operation.
  const PreparedBenchmarkSplit& split;
  /// Names the destination associated with the staged split.
  std::filesystem::path output_path;
  /// Specifies the square output edge in pixels from one through the compiled image extent limit.
  std::uint32_t resolution = 0;
  /// Requests standalone worker count, clamped to useful images and CPUs with a minimum of one.
  int num_workers = 0;
  /// Borrows CPU identifiers for standalone affinity, defaulting to the allowed set.
  std::span<const int> worker_cpus{};
  /// Permits replacing an existing destination during direct publication.
  bool overwrite = false;
  /// Observes caller interruption throughout conversion, sealing and publication.
  mmltk::common::concurrency::CancellationObservation cancel_requested = {};
  /// Reports credited images and withdrawals to a caller-retained context.
  BenchmarkWriteProgressEvent progress{};
  /// Selects perceptual processing for downscaling the decoded image.
  bool perceptual_downscale = mmltk::backend::imaging::resample::kDefaultPerceptualDownscale;
  /// Controls how source geometry fits the square target.
  mmltk::backend::imaging::resample::ImageResizeMode resize_mode =
      mmltk::backend::imaging::resample::kDefaultResizeMode;
  /// Chooses the RGB resampling algorithm used to plan conversion.
  mmltk::backend::imaging::resample::RgbResizeMethod resize_method =
      mmltk::backend::imaging::resample::kDefaultResizeMethod;
  /// Observes opened or retained image input outside writer locks.
  BenchmarkImageReadObserver image_opened{};
  /// Observes each requested checked conversion plan outside writer locks.
  BenchmarkImageReadObserver pixel_preparing{};
  /// Borrows shared execution through all writer work or selects standalone scheduling when null.
  BenchmarkCompilePipeline* execution = nullptr;
  /// Observes physical extent preparation outside source and facts locks.
  BenchmarkImageReadObserver extent_preparing{};
  /// Selects optional conversion and split synchronization observations.
  BenchmarkTraceSink trace{};
  /// Redirects staging to the tensor journal and defers final pixel materialization when its path
  /// is supplied.
  tensor::Destinations::Journal journal{};
};
// Physical slots are stable across sparse growth. Calls on different
// slots may overlap; execution lends an exclusive pixel context and arena.
// The owner must drain pixel calls before finalization, repair, or destruction.
struct BenchmarkPixelInput;

/// Owns stable sparse slots whose distinct pixel calls may overlap with exclusive lane scratch and
/// must drain before repair, sealing or destruction.
class BenchmarkSplitWriter final {
public:
  /// Identifies a selected label payload whose source ordinals need final adjustment.
  struct LabelSettlement {
    /// Selects the physical annotation entry to adjust.
    std::uint32_t slot = 0;
    /// Indicates that the selected source's ordinal information is incomplete.
    bool ordinal_incomplete = false;
    /// Supplies the offset applied to the selected source ordinals.
    std::uint64_t ordinal_base = 0;
  };

  /// Creates sparse staging from the initial catalog and membership, optionally accepting actual
  /// header dimensions.
  explicit BenchmarkSplitWriter(const BenchmarkWriteRequest&, bool use_actual_dimensions = false);
  /// Releases staging and local services after the caller drains borrowed pipeline work.
  ~BenchmarkSplitWriter();
  /// Prevents a second owner of staged payloads and slot leases.
  BenchmarkSplitWriter(const BenchmarkSplitWriter&) = delete;
  /// Keeps active writer bindings attached to the original staged file.
  BenchmarkSplitWriter& operator=(const BenchmarkSplitWriter&) = delete;
  /// Returns the registered cache root and source image ID without requiring pixel readiness. Slot
  /// assignment and label publication can progress independently.
  [[nodiscard]] std::pair<std::filesystem::path, std::uint64_t> identity(std::size_t) const;
  /// Reserves a stable physical slot independently of pixel readiness and checks source and slot
  /// index limits.
  [[nodiscard]] std::uint32_t allocate_slot(EncodedImageRecord, const CachedImageSource&);
  /// Overrides the read directory for one slot without changing its registered identity.
  void input_root(std::uint32_t, const std::filesystem::path&);
  /// Clears published annotation metadata under the slot lease while preserving pixels.
  void invalidate_labels(std::uint32_t);
  /// Applies ordinal adjustments under per-slot leases and waits for physical work to finish before
  /// releasing the borrowed batch.
  void settle_labels(std::span<const LabelSettlement>);
  /// Copies the current annotation entry for a physical slot.
  [[nodiscard]] ImageEntry entry(std::uint32_t) const;
  /// Seals distinct, nonempty finished slots under unchanged geometry and catalog settings,
  /// transferring staging ownership.
  [[nodiscard]] BenchmarkSealedSplit seal_slots(const BenchmarkWriteRequest&,
                                                std::span<const std::uint32_t>);
  /// Prepares a physical slot's pixel extent after the optional observation callback.
  void prepare_pixels(std::uint32_t);
  /// Consumes pinned annotations, validating class, extent and image identity before publishing the
  /// slot entry.
  void write_label_output(std::uint32_t, ImageEntry, detail::CompiledLabelWorkspace::OutputLease,
                          std::uint64_t ordinal_base = 0);
  /// Copies supplied annotations into owned pinned storage and waits for their physical write.
  void write_labels(std::uint32_t slot, ImageEntry entry, ImageAnnotations,
                    std::uint64_t ordinal_base = 0);
  /// Opens or retains current image input and checks its header and policy, returning null for
  /// finished slots and identifying failed image reads.
  [[nodiscard]] std::shared_ptr<BenchmarkPixelInput> prepare_pixel(
      std::size_t slot, std::size_t lane, BenchmarkSourcePublication publication = {},
      CompileAllowance allowance = {}, std::shared_ptr<const BenchmarkEncodedImage> payload = {},
      std::shared_ptr<const detail::CompilePixelWorkspacePlan> plan = {});
  /// Builds immutable workspace requirements for the checked header and fixed pixel policy.
  [[nodiscard]] std::shared_ptr<const detail::CompilePixelWorkspacePlan> prepare_pixel_plan(
      std::size_t slot, const BenchmarkImageHeader&) const;
  /// Shares the prepared input's existing resource allowance.
  [[nodiscard]] CompileAllowance pixel_input_allowance(const BenchmarkPixelInput&) const;
  /// Returns the logical encoded size in bytes for a prepared image.
  [[nodiscard]] std::size_t pixel_input_bytes(const BenchmarkPixelInput&) const;
  /// Returns the checked conversion grant required by this input's workspace plan.
  [[nodiscard]] CompileResources pixel_resources(const BenchmarkPixelInput&) const;
  /// Adds encoded bytes rounded up to 64-byte alignment to conversion demand with overflow checks.
  [[nodiscard]] CompileResources preload_resources(const BenchmarkPixelInput&) const;
  /// Preloads encoded bytes on a file service by splitting their storage from the shared admitted
  /// conversion arena.
  void preload_pixel(BenchmarkPixelInput&, CompileAllowance&);
  /// Uses exclusive scratch and a sufficient grant to write pixels or verify deferred tensor
  /// inputs, reporting decode failures with source identity.
  void write_pixel(std::size_t slot, std::size_t lane, const std::shared_ptr<BenchmarkPixelInput>&,
                   CompileAllowance, detail::CompilePixelWorkspace&);
  /// Completes an unfinished slot synchronously using standalone extent preparation and one
  /// conversion lane.
  void write_pixel(std::size_t slot, std::size_t lane);
  /// Fills remaining requested slots using shared execution or bounded standalone batches, joining
  /// work before propagating errors.
  void write_remaining(const BenchmarkWriteRequest&);
  /// Returns cached directory credit without disturbing completed products.
  void release_input_directory();
  /// Drops cached directory and pixel readiness for a registered root, reporting previously
  /// completed images as withdrawn.
  void invalidate_source(const std::filesystem::path&);
  /// Clears one slot's header and pixel readiness and withdraws any credited completion.
  void invalidate_image(std::size_t slot);
  /// Reports physical staging allocation in bytes from filesystem block accounting and throws on
  /// inspection failure.
  [[nodiscard]] std::uint64_t allocated_bytes() const;
  /// Returns original width and height in pixels once a checked header is available.
  [[nodiscard]] std::optional<std::pair<std::uint32_t, std::uint32_t>> header_dimensions(
      std::size_t slot) const;
  /// Reports whether this slot completed conversion or deferred-input verification.
  [[nodiscard]] bool image_complete(std::size_t slot) const;
  /// Returns original pixel dimensions and throws if the slot is unfinished.
  [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> dimensions(std::size_t slot) const;
  /// Counts all currently completed physical slots.
  [[nodiscard]] std::size_t completed() const noexcept;
  /// Verifies selected membership and annotations before transferring the sealed file with physical
  /// IDs and payload addresses intact.
  [[nodiscard]] BenchmarkSealedSplit seal(const BenchmarkWriteRequest&);
  /// Waits for sealing and durably publishes the staged split under the requested overwrite policy.
  void finish(const BenchmarkWriteRequest&);

private:
  struct Impl;
  /// Owns synchronized slot facts, staged storage, cached descriptors and optional standalone
  /// services.
  std::unique_ptr<Impl> impl_;
};

/// Publishes a split with known dimensions and valid source indices, failing at sealing if any
/// image requires a missing label payload.
void write_benchmark_split(const BenchmarkWriteRequest& request);
/// Joins all accepted split seals before returning both results in request order or propagating the
/// first observed error.
[[nodiscard]] std::array<BenchmarkSealedSplit, 2> seal_benchmark_splits(
    BenchmarkCompilePipeline&, const std::function<BenchmarkSealedSplit(std::size_t)>&);
}  // namespace mmltk::backend::data::benchmark_internal
