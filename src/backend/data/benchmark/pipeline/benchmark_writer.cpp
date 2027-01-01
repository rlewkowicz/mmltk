#include "acquisition/detail/benchmark_cache.h"
#include "image_decoder.h"
#include "detail/benchmark_trace.h"
#include "storage/staged_artifact.h"
#include "storage/storage_reservation.h"
#include "compile_execution.h"
#include "compile_observation.h"
#include "compile_pixel_workspace.h"
#include "compile_resources.h"
#include "compile_workspace.h"
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include "acquisition/detail/benchmark_storage.h"
#include "detail/benchmark_pipeline.h"
#include "annotations/benchmark_labels.h"
#include "common/system/cpu_affinity.h"
#include <algorithm>
#include <array>
#include <exception>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <iterator>
#include <ranges>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>
#include <deque>
#include "catalog/class_catalog.h"
#include "storage/compiled_slot_storage.h"
#include "storage/file_work_queue.h"
#include "compiled_file.h"
#include "backend/imaging/resample/image_resize.h"
#include "common/types/cancellation_observation.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
// CLEANUP-IGNORE: This implementation imports the concrete data owners named by its independent compilation unit.
import mmltk.common.logging.mmltk_logging;
import mmltk.common.logging.profile_utils;
#include "images/benchmark_images.h"
#include "images/benchmark_image_decoder.h"
#include "detail/benchmark_writer.h"

namespace mmltk::backend::data::benchmark_internal {
/// Carries descriptor credit and admitted storage between writer operations.
using mmltk::backend::data::detail::CompileAllowance;
/// Describes file handles and workspace bytes required before conversion.
using mmltk::backend::data::detail::CompileResources;
/// Identifies pixel tasks submitted to the shared execution owner.
using mmltk::backend::data::detail::CompileTaskKind;
/// Supplies cancellation observations for writer and file work.
namespace common_concurrency = mmltk::common::concurrency;
/// Provides owned descriptors and path-aware filesystem errors.
namespace common_io = mmltk::common::io;
/// Checks slot narrowing, byte alignment and allocation arithmetic.
namespace common_math = mmltk::common::math;

namespace {
/// Manages sparse payload extents and synchronized per-slot leases.
using detail::CompiledSlotStorage;

/// Projects identity, dimensions and label count into an eligible compiled image entry.
[[nodiscard]] ImageEntry benchmark_image_entry(const EncodedImageRecord& image) {
  ImageEntry entry{};
  entry.status = ImageStatus::Eligible;
  entry.num_instances = image.label_count;
  entry.has_source_image_id = 1;
  entry.source_image_id = image.source_image_id;
  entry.source = image.annotation_source;
  entry.original_width = image.source_width;
  entry.original_height = image.source_height;
  return entry;
}
}  // namespace

/// Retains a physical image and its checked conversion plan through pixel work.
struct BenchmarkPixelInput {
  /// Keeps the captured source revision and its optional mutation lease alive.
  BenchmarkSourcePublication publication;
  /// Shares encoded bytes or the file identity needed to reopen them.
  std::shared_ptr<const BenchmarkEncodedImage> payload;
  /// Shares the immutable requirements for this header and pixel policy.
  std::shared_ptr<const detail::CompilePixelWorkspacePlan> workspace;

  /// Takes custody of the source publication and optional encoded input before planning.
  BenchmarkPixelInput(BenchmarkSourcePublication source,
                      std::shared_ptr<const BenchmarkEncodedImage> image)
      : publication(std::move(source)), payload(std::move(image)) {}
};

/// Owns staging, slot facts and input directory credit for a single split.
struct BenchmarkSplitWriter::Impl {
  /// Stores source membership and measured dimensions by stable physical index.
  std::deque<EncodedImageRecord> images;
  /// Maps compact source indices to cache roots.
  std::vector<CachedImageSource> sources;
  /// Marks successfully converted or verified tensor-planning inputs.
  std::deque<std::uint8_t> complete;
  /// Distinguishes a checked header from dimensions supplied by metadata alone.
  std::deque<std::uint8_t> header_known;

  /// Clears header and completion flags and reports whether credited work was withdrawn.
  [[nodiscard]] bool withdraw_pixels(std::size_t slot) {
    const bool invalidated = complete.at(slot) != 0;
    complete[slot] = header_known[slot] = 0;
    return invalidated;
  }

  /// Stores the latest published annotation entry for each physical image.
  std::deque<ImageEntry> entries;
  /// Overrides individual read locations without changing physical identities.
  std::deque<std::filesystem::path> input_roots;
  /// Serializes changes to membership, label entries and pixel readiness.
  mutable std::mutex facts_mutex;
  /// Borrows the compile pipeline when output and image admission are shared.
  BenchmarkCompilePipeline* execution = nullptr;
  /// Owns the single-lane controller for standalone output operations.
  std::unique_ptr<detail::CompileExecution> standalone_execution;
  /// Owns the standalone file service joined before releasing staged resources.
  std::unique_ptr<detail::FileWorkQueue> standalone_files;
  /// Initializes standalone output once when labels or sealing require it.
  std::once_flag standalone_output;
  /// Retains the first requested CPU for standalone output affinity.
  std::optional<int> output_cpu;
  /// Borrows the scheduler backing output workspace reservations.
  detail::CompileExecution* output_execution = nullptr;
  /// Borrows the pipeline or locally owned queue servicing label and seal work.
  detail::FileWorkQueue* files = nullptr;
  /// Charges the staging descriptor to shared execution.
  CompileAllowance writer_handles;
  /// Retains separate descriptor credit while an input directory remains cached.
  CompileAllowance directory_handles;
  /// Serializes relative opens and retirement of the cached directory.
  std::mutex directory_mutex;
  /// Owns the open cache directory reused by consecutive reads.
  common_io::FileHandle directory;
  /// Identifies the root associated with the cached descriptor.
  std::filesystem::path directory_root;
  /// Reclaims directory credit when execution pressure makes release useful.
  std::unique_ptr<detail::CompileExecution::Readiness> directory_pressure;
  /// Owns the temporary sparse file until sealing transfers it.
  detail::StagedArtifact staging;
  /// Collects verified encoded input paths and plans for deferred tensor materialization.
  detail::TensorPixelSources pixel_sources;
  /// Coordinates growing payload extents and physical leases on the staged file.
  std::unique_ptr<CompiledSlotStorage> slots_storage;
  /// Fixes target dimensions, resize geometry, method and perceptual processing.
  const detail::CompilePixelPolicy pixel_policy;
  /// Preserves class order for final catalog consistency checks.
  std::vector<std::string> class_names;
  /// Holds encoded catalog bytes used by both layout and metadata writes.
  std::vector<std::byte> catalog_bytes;
  /// Observes interruption during input checks, conversion and output work.
  common_concurrency::CancellationObservation cancellation;
  /// Reports newly credited and withdrawn image completions.
  BenchmarkWriteProgressEvent progress;
  /// Routes selected conversion measurements with physical image and slot identifiers.
  BenchmarkTraceSink trace;
  /// Observes an accepted image input before its plan is checked.
  BenchmarkImageReadObserver image_opened;
  /// Observes each requested conversion plan outside the facts lock.
  BenchmarkImageReadObserver pixel_preparing;
  /// Observes output preparation before the physical extent is reserved.
  BenchmarkImageReadObserver extent_preparing;
  /// Allows decoded header dimensions to replace supplied annotation dimensions.
  bool actual_dimensions;
  /// Counts unpadded bytes per square three-channel float output.
  std::size_t stride;

  /// Copies initial membership, validates class and image limits and creates sparse staging under
  /// the requested journal.
  Impl(const BenchmarkWriteRequest& request, bool actual)
      : images(request.split.images.begin(), request.split.images.end()),
        sources(request.split.sources),
        complete(images.size()),
        header_known(images.size()),
        pixel_policy{request.resolution, request.resolution, request.resize_mode,
                     request.perceptual_downscale, request.resize_method},
        class_names(request.split.class_names),
        cancellation(request.cancel_requested),
        progress(request.progress),
        image_opened(request.image_opened),
        pixel_preparing(request.pixel_preparing),
        extent_preparing(request.extent_preparing),
        actual_dimensions(actual),
        stride(
            common_math::checked_cast<std::size_t>(static_cast<std::uint64_t>(pixel_policy.width) *
                                                       pixel_policy.height * 3U * sizeof(float),
                                                   "benchmark image stride overflow")) {
    if (request.trace)
      try {
        trace = request.trace;
      } catch (...) {
      }
    catalog_bytes =
        encode_compiled_catalog(catalog::ClassCatalog(class_names, COMPILED_CLASS_NAME_CAPACITY));
    if (class_names.empty() || class_names.size() > MAX_CLASSES)
      throw std::runtime_error("benchmark split exceeds the compiled class limit");
    execution = request.execution;
    if (!request.worker_cpus.empty())
      output_cpu = request.worker_cpus.front();
    if (execution) {
      output_execution = &execution->execution();
      files = &execution->files();
      writer_handles = output_execution->reserve(CompileResources::handles(1));
    }
    if (pixel_policy.width == 0 || pixel_policy.width > MAX_IMAGE_EXTENT)
      throw std::runtime_error("benchmark pixel membership is incomplete");
    const auto layout = compute_file_layout(
        common_math::checked_cast<std::uint32_t>(images.size(), "benchmark image count overflow"),
        stride, catalog_bytes.size());
    if (request.journal.directory < 0)
      (void)common_io::ensure_parent_directory(request.output_path);
    const auto& scratch = request.journal.path.empty() ? request.output_path : request.journal.path;
    detail::StorageReservationPool storage(scratch, {},
                                           execution ? &execution->storage() : nullptr);
    staging = detail::StagedArtifact::create(storage, scratch, 0, "benchmark sparse staging",
                                             ".tmp.XXXXXX", 0644, request.journal.directory);
    slots_storage = std::make_unique<CompiledSlotStorage>(
        staging, layout, request.journal.path.empty() ? nullptr : &pixel_sources);
    entries.resize(images.size());
    input_roots.resize(images.size());
    if (execution)
      directory_pressure = std::make_unique<detail::CompileExecution::Readiness>(
          execution->execution(), detail::CompileChange::Pressure,
          [this](auto&, auto) { reclaim_directory(); });
  }

  /// Withdraws directory notifications and joins only the local service after the caller drains
  /// shared work.
  ~Impl() {
    directory_pressure.reset();
    if (standalone_files)
      standalone_files->join();
  }

  /// Derives worker workspace bounds from the target policy and normal encoded input window.
  [[nodiscard]] detail::CompileExecutionLimits standalone_pixel_limits(std::size_t workers) const {
    auto plan = detail::compile_workspace_plan(workers, pixel_policy.width, pixel_policy.perceptual,
                                               0, 0, BenchmarkEncodedImage::normal_window_bytes,
                                               pixel_policy.method);
    return {.workspace_plan = std::make_shared<detail::CompileWorkspacePlan>(std::move(plan))};
  }

  /// Releases the directory, descriptor credit and root under the caller's directory lock.
  void close_directory() {
    directory = {};
    directory_handles = {};
    directory_root.clear();
  }

  /// Closes the cached directory when its returned credit can relieve scheduler pressure.
  void reclaim_directory() {
    const std::lock_guard lock(directory_mutex);
    if (execution && directory.get() >= 0 &&
        execution->execution().reclamation_useful({}, directory_handles))
      close_directory();
  }

  /// Borrows shared file service or lazily creates standalone output without changing pixel worker
  /// limits.
  detail::FileWorkQueue& output() {
    if (execution)
      return *files;
    // Pixel-only standalone sessions retain their existing useful-worker bound.
    // Initialize the reusable output owner only when a controller writes labels,
    // settles provenance, or seals this writer.
    std::call_once(standalone_output, [&] {
      const auto label_bytes = detail::CompiledLabelWorkspace::required_bytes(0);
      detail::CompileExecutionLimits limits;
      const std::array<detail::CompileWorkspaceProfile, 1> profiles{{{label_bytes, 0}}};
      limits.workspace_plan = std::make_shared<detail::CompileWorkspacePlan>(
          detail::CompileWorkspacePlan::prepare(1, profiles, 0, label_bytes));
      standalone_execution = std::make_unique<detail::CompileExecution>(
          1, output_cpu ? std::span<const int>(&*output_cpu, 1) : std::span<const int>{}, limits,
          cancellation);
      standalone_files = std::make_unique<detail::FileWorkQueue>(*standalone_execution, 2);
      output_execution = standalone_execution.get();
      files = standalone_files.get();
    });
    return *files;
  }

  /// Maps final membership to physical slots, rejecting missing identities and optionally
  /// unfinished or inconsistent dimensions.
  [[nodiscard]] std::vector<std::size_t> slots(const PreparedBenchmarkSplit& split,
                                               bool finished = false) const {
    std::vector<std::size_t> result;
    result.reserve(split.images.size());
    for (const auto& image : split.images) {
      std::optional<std::uint32_t> bound;
      const auto& root = split.sources.at(image.source_index).root;
      if (execution)
        bound = execution->image_slot(root, image.source_image_id);
      const std::lock_guard lock(facts_mutex);
      if (!bound) {
        for (std::size_t i = 0; i < images.size(); ++i)
          if (images[i].source_image_id == image.source_image_id &&
              sources.at(images[i].source_index).root == root) {
            bound = static_cast<std::uint32_t>(i);
            break;
          }
      }
      if (!bound)
        throw std::runtime_error("benchmark final image is absent");
      const auto slot = *bound;
      if (finished) {
        if (!complete[slot])
          throw std::runtime_error("benchmark publication has unfinished pixels");
        if (std::pair{images[slot].source_width, images[slot].source_height} !=
            std::pair{image.source_width, image.source_height})
          throw std::runtime_error("benchmark labels and pixels disagree on source dimensions");
      }
      result.push_back(slot);
    }
    return result;
  }
};

BenchmarkSplitWriter::BenchmarkSplitWriter(const BenchmarkWriteRequest& request, bool actual)
    : impl_(std::make_unique<Impl>(request, actual)) {
}

BenchmarkSplitWriter::~BenchmarkSplitWriter() = default;

std::pair<std::filesystem::path, std::uint64_t> BenchmarkSplitWriter::identity(
    std::size_t slot) const {
  const std::lock_guard lock(impl_->facts_mutex);
  const auto& image = impl_->images.at(slot);
  return {impl_->sources.at(image.source_index).root, image.source_image_id};
}

std::uint32_t BenchmarkSplitWriter::allocate_slot(EncodedImageRecord image,
                                                  const CachedImageSource& source) {
  auto& state = *impl_;
  const std::lock_guard lock(state.facts_mutex);
  const auto slot =
      common_math::checked_cast<std::uint32_t>(state.images.size(), "benchmark slot overflow");
  auto found = std::ranges::find(state.sources, source.root, &CachedImageSource::root);
  if (found == state.sources.end()) {
    image.source_index = common_math::checked_cast<std::uint16_t>(
        state.sources.size(), "benchmark source count overflow");
    state.sources.push_back(source);
  } else
    image.source_index = common_math::checked_cast<std::uint16_t>(
        std::distance(state.sources.begin(), found), "benchmark source index overflow");
  if (state.slots_storage->reserve_slot() != slot)
    throw std::logic_error("benchmark storage slot identity differs");
  state.images.push_back(image);
  state.complete.push_back(0);
  state.header_known.push_back(0);
  state.entries.emplace_back();
  state.input_roots.emplace_back();
  return slot;
}

void BenchmarkSplitWriter::input_root(std::uint32_t slot, const std::filesystem::path& root) {
  const std::lock_guard lock(impl_->facts_mutex);
  impl_->input_roots.at(slot) = root;
}

ImageEntry BenchmarkSplitWriter::entry(std::uint32_t slot) const {
  const std::lock_guard lock(impl_->facts_mutex);
  return impl_->entries.at(slot);
}

void BenchmarkSplitWriter::invalidate_labels(std::uint32_t slot) {
  auto custody = impl_->slots_storage->labels(slot);
  const std::lock_guard lock(impl_->facts_mutex);
  impl_->entries.at(slot) = {};
}

void BenchmarkSplitWriter::settle_labels(std::span<const LabelSettlement> settlements) {
  if (std::ranges::none_of(settlements, [](const auto& value) {
        return value.ordinal_base || value.ordinal_incomplete;
      }))
    return;
  const auto transform = [this, settlements] {
    for (const auto& settlement : settlements) {
      if (!settlement.ordinal_base && !settlement.ordinal_incomplete)
        continue;
      if (impl_->cancellation.requested())
        throw std::runtime_error("dataset compilation cancelled");
      auto labels = impl_->slots_storage->labels(settlement.slot);
      const auto selected = entry(settlement.slot);
      labels.settle_ordinals(selected, settlement.ordinal_base, settlement.ordinal_incomplete);
    }
  };
  impl_->output().submit({.work = transform}).wait();
}

void BenchmarkSplitWriter::prepare_pixels(std::uint32_t slot) {
  if (impl_->extent_preparing) {
    const auto [root, id] = identity(slot);
    impl_->extent_preparing(root, id);
  }
  impl_->slots_storage->prepare_pixels(slot);
}

void BenchmarkSplitWriter::write_labels(std::uint32_t slot, ImageEntry entry,
                                        ImageAnnotations annotations, std::uint64_t ordinal_base) {
  set_annotation_extent(entry, annotations.labels.size(), annotations.runs.size(),
                        std::to_string(entry.source_image_id));
  // Direct controller callers also hand physical I/O an owned pinned payload.
  auto& files = impl_->output();
  detail::CompiledLabelWorkspace workspace;
  workspace.prepare(
      0,
      impl_->output_execution->reserve(
          {.bytes = detail::CompiledLabelWorkspace::required_bytes(0, entry.label_bytes),
           .supplied_workspace = true,
           .completion_workspace = true,
           .workspace_class = detail::CompileWorkClass::Output}),
      entry.label_bytes);
  workspace.labels.resize(annotations.labels.size());
  workspace.runs.resize(annotations.runs.size());
  std::ranges::copy(annotations.labels, workspace.labels.begin());
  std::ranges::copy(annotations.runs, workspace.runs.begin());
  auto output =
      std::make_shared<detail::CompiledLabelWorkspace::OutputLease>(workspace.release_output());
  const auto write = [this, slot, entry, output, ordinal_base] {
    write_label_output(slot, entry, std::move(*output), ordinal_base);
  };
  files.submit({.work = write}).wait();
}

void BenchmarkSplitWriter::write_label_output(std::uint32_t slot, ImageEntry entry,
                                              detail::CompiledLabelWorkspace::OutputLease output,
                                              std::uint64_t ordinal_base) {
  auto& state = *impl_;
  throw_if_benchmark_cancelled(state.cancellation);
  entry.status = ImageStatus::Eligible;
  set_annotation_extent(entry, output.labels.size(), output.runs.size(),
                        std::to_string(entry.source_image_id));
  FileHeader checks{};
  checks.num_classes = common_math::checked_cast<std::uint32_t>(state.class_names.size(),
                                                                "benchmark class count overflow");
  checks.max_instances_per_image = UINT16_MAX;
  checks.image_width = state.pixel_policy.width;
  checks.image_height = state.pixel_policy.height;
  (void)admit_compiled_annotations(entry, {output.labels, output.runs}, checks, slot,
                                   state.cancellation);
  {
    const std::lock_guard lock(state.facts_mutex);
    if (state.images.at(slot).source_image_id != entry.source_image_id)
      throw std::runtime_error("benchmark label identity or canvas differs from pixels");
  }
  auto labels = state.slots_storage->labels(slot);
  labels.append(entry, std::move(output), ordinal_base);
  {
    const std::lock_guard lock(state.facts_mutex);
    state.entries[slot] = entry;
  }
}

std::shared_ptr<BenchmarkPixelInput> BenchmarkSplitWriter::prepare_pixel(
    std::size_t slot, std::size_t lane, BenchmarkSourcePublication publication,
    CompileAllowance allowance, std::shared_ptr<const BenchmarkEncodedImage> payload,
    std::shared_ptr<const detail::CompilePixelWorkspacePlan> plan) {
  auto& state = *impl_;
  EncodedImageRecord image;
  std::filesystem::path source_root;
  {
    const std::lock_guard lock(state.facts_mutex);
    image = state.images.at(slot);
    source_root = state.input_roots.at(slot).empty() ? state.sources.at(image.source_index).root
                                                     : state.input_roots.at(slot);
  }
  if (image_complete(slot))
    return {};
  throw_if_benchmark_cancelled(state.cancellation);
  BenchmarkImageDecoder header_decoder;
  (void)lane;
  auto input = std::make_shared<BenchmarkPixelInput>(std::move(publication), std::move(payload));
  try {
    if (!input->payload || input->payload->encoded().empty()) {
      common_io::FileHandle file;
      {
        const std::lock_guard lock(state.directory_mutex);
        if (state.directory_root != source_root) {
          state.close_directory();
          CompileAllowance directory_handles;
          if (state.execution) {
            auto granted =
                state.execution->execution().try_reserve(CompileResources::handles(1), allowance);
            if (!granted)
              throw std::logic_error("benchmark image input lost its directory continuation");
            directory_handles = std::move(*granted);
          }
          const auto& root = source_root;
          const int descriptor =
              ::open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
          if (descriptor < 0)
            throw common_io::errno_error("cannot open cached benchmark image directory",
                                         root.string());
          common_io::FileHandle directory(descriptor);
          state.directory_root = source_root;
          state.directory = std::move(directory);
          state.directory_handles = std::move(directory_handles);
        }
        std::array<char, 24> relative{};
        (void)format_cached_image_relative_path(image.source_image_id, relative);
        const int descriptor =
            ::openat(state.directory.get(), relative.data(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (descriptor < 0) {
          if (errno == ENOENT)
            throw BenchmarkImageError("cached benchmark image is missing");
          throw common_io::errno_error("cannot open cached benchmark image", relative.data());
        }
        file = common_io::FileHandle(descriptor);
      }
      const CachedImageValidator header = [&](std::uint64_t,
                                              std::span<const std::uint8_t> encoded) {
        return header_decoder.read_header(encoded, state.actual_dimensions ? 0 : image.source_width,
                                          state.actual_dimensions ? 0 : image.source_height);
      };
      auto opened = BenchmarkEncodedImage::open(
          std::move(file), image.source_image_id, header, state.cancellation, nullptr, allowance,
          input->payload, std::numeric_limits<std::uint32_t>::max());
      if (input->payload && opened && !input->payload->same_file(*opened))
        throw BenchmarkImageError("cached benchmark image changed its admitted inode");
      input->payload = std::move(opened);
      if (!input->payload)
        throw BenchmarkImageError("cached benchmark image is missing or has an invalid size");
    }
    const auto& header = input->payload->header();
    if (!state.actual_dimensions && ((image.source_width && image.source_width != header.width) ||
                                     (image.source_height && image.source_height != header.height)))
      throw BenchmarkImageError("benchmark image dimensions do not match annotations");
    if (state.image_opened)
      state.image_opened(source_root, image.source_image_id);
    if (!plan)
      plan = prepare_pixel_plan(slot, header);
    if (plan->header() != header)
      throw BenchmarkImageError("benchmark pixel input changed its prepared header");
    if (plan->policy() != state.pixel_policy)
      throw std::logic_error("benchmark pixel preparation changed its output policy");
    input->workspace = std::move(plan);
    throw_if_benchmark_cancelled(state.cancellation);
    {
      const std::lock_guard lock(state.facts_mutex);
      state.images[slot].source_width = header.width;
      state.images[slot].source_height = header.height;
      state.header_known[slot] = 1;
    }
    // The mapping owns its inode after the local image file closes. The cached
    // directory retains its separate child grant while capacity is available.
    allowance.retire_descriptors();
    // Pressure may predate the cache or the return of its parent's continuation.
    state.reclaim_directory();
  } catch (const std::exception& error) {
    {
      const std::lock_guard lock(state.directory_mutex);
      state.close_directory();
    }
    if (!dynamic_cast<const BenchmarkImageError*>(&error) &&
        !dynamic_cast<const InvalidImageError*>(&error))
      throw;
    throw_if_benchmark_cancelled(state.cancellation);
    throw BenchmarkImageReadError(image.source_index, image.source_image_id, error.what());
  }
  return input;
}

CompileAllowance BenchmarkSplitWriter::pixel_input_allowance(
    const BenchmarkPixelInput& input) const {
  return input.payload->allowance();
}

std::size_t BenchmarkSplitWriter::pixel_input_bytes(const BenchmarkPixelInput& input) const {
  return input.payload->size();
}

CompileResources BenchmarkSplitWriter::pixel_resources(const BenchmarkPixelInput& input) const {
  return input.workspace->resources();
}

CompileResources BenchmarkSplitWriter::preload_resources(const BenchmarkPixelInput& input) const {
  auto resources = pixel_resources(input);
  // Keep the following decoder/resizer arena naturally aligned.
  const auto encoded = common_math::checked_add(pixel_input_bytes(input), std::size_t{63},
                                                "benchmark preload alignment overflow") /
                       64 * 64;
  resources.bytes = common_math::checked_add(resources.bytes, static_cast<std::uint64_t>(encoded),
                                             "benchmark preload workspace overflow");
  return resources;
}

void BenchmarkSplitWriter::preload_pixel(BenchmarkPixelInput& input, CompileAllowance& allowance) {
  const auto bytes = preload_resources(input).bytes - pixel_resources(input).bytes;
  auto encoded = allowance.split_storage(bytes);
  input.payload = input.payload->preload(std::move(encoded), impl_->cancellation);
}

std::shared_ptr<const detail::CompilePixelWorkspacePlan> BenchmarkSplitWriter::prepare_pixel_plan(
    std::size_t slot, const BenchmarkImageHeader& header) const {
  std::filesystem::path root;
  std::uint64_t id = 0;
  {
    const std::lock_guard lock(impl_->facts_mutex);
    if (impl_->pixel_preparing) {
      const auto& image = impl_->images.at(slot);
      id = image.source_image_id;
      root = impl_->input_roots.at(slot).empty() ? impl_->sources.at(image.source_index).root
                                                 : impl_->input_roots.at(slot);
    }
  }
  throw_if_benchmark_cancelled(impl_->cancellation);
  if (impl_->pixel_preparing)
    impl_->pixel_preparing(root, id);
  auto plan = std::make_shared<const detail::CompilePixelWorkspacePlan>(
      detail::compile_pixel_workspace_plan(header, impl_->pixel_policy));
  throw_if_benchmark_cancelled(impl_->cancellation);
  return plan;
}

void BenchmarkSplitWriter::write_pixel(std::size_t slot, std::size_t lane) {
  auto input = prepare_pixel(slot, lane);
  if (!input)
    return;
  detail::CompileExecution execution(1, {}, impl_->standalone_pixel_limits(1), impl_->cancellation);
  detail::CompilePixelWorkspace workspace;
  detail::FileWorkQueue files(execution, 1);
  files
      .submit({.work =
                   [&] {
                     prepare_pixels(common_math::checked_cast<std::uint32_t>(
                         slot, "benchmark pixel slot overflow"));
                   }})
      .wait();
  execution.run(CompileTaskKind::Pixels, pixel_resources(*input), [&](std::size_t) {
    write_pixel(slot, lane, input, execution.current_allowance(), workspace);
  });
}

void BenchmarkSplitWriter::write_pixel(std::size_t slot, std::size_t lane,
                                       const std::shared_ptr<BenchmarkPixelInput>& input,
                                       CompileAllowance allowance,
                                       detail::CompilePixelWorkspace& scratch) {
  if (!input || image_complete(slot))
    return;
  auto& state = *impl_;
  (void)lane;
  const auto& header = input->payload->header();
  const auto& plan = *input->workspace;
  if (plan.policy() != state.pixel_policy)
    throw std::logic_error("benchmark pixel output policy changed after preparation");
  auto memory = allowance.workspace();
  if (memory.size() < plan.bytes())
    throw std::logic_error("benchmark pixels have no admitted arena");
  throw_if_benchmark_cancelled(state.cancellation);
  try {
    if (state.slots_storage->planning()) {
      // Keep the production decoder's repair/quarantine decision on this exact
      // input, while leaving the final tensor untouched until selection settles.
      ImageDecoder decoder;
      (void)decoder.decode_rgb(input->payload->encoded(), header,
                               memory.first(ImageDecoder::plan(header).bytes()));
      std::filesystem::path path;
      {
        const std::lock_guard lock(state.facts_mutex);
        const auto& image = state.images.at(slot);
        const auto& root = state.input_roots.at(slot).empty()
                               ? state.sources.at(image.source_index).root
                               : state.input_roots.at(slot);
        path = cached_image_path(root, image.source_image_id);
      }
      state.slots_storage->record_source(
          common_math::checked_cast<std::uint32_t>(slot, "benchmark slot overflow"),
          std::move(path), input->payload->encoded(), plan);
    } else {
      auto destination = state.slots_storage->pixels(
          common_math::checked_cast<std::uint32_t>(slot, "benchmark pixel slot overflow"));
      detail::CompilePixelObserver observer;
      if (state.trace.accepts("compile.pixel"))
        observer = [&](const detail::CompilePixelObservation& value) {
          trace_benchmark_event(state.trace, "compile.pixel", [&] {
            auto fields = benchmark_observation_fields(value);
            const std::lock_guard lock(state.facts_mutex);
            const auto& image = state.images.at(slot);
            fields["source"] = image.source_index;
            fields["image_id"] = image.source_image_id;
            fields["slot"] = slot;
            return fields;
          });
        };
      scratch.write(
          plan, input->payload->encoded(), header, memory, {destination.data(), plan.destination()},
          +[] {}, observer);
    }
  } catch (const ImageDecodeError& error) {
    throw_if_benchmark_cancelled(state.cancellation);
    const std::lock_guard lock(state.facts_mutex);
    const auto& image = state.images.at(slot);
    throw BenchmarkImageReadError(image.source_index, image.source_image_id, error.what());
  }
  BenchmarkWriteProgressEvent progress;
  {
    const std::lock_guard lock(state.facts_mutex);
    state.complete[slot] = 1;
    progress = state.progress;
  }
  if (progress)
    progress();
}

std::uint64_t BenchmarkSplitWriter::allocated_bytes() const {
  struct stat status{};
  if (::fstat(impl_->staging.file().get(), &status) != 0)
    throw common_io::errno_error("cannot inspect benchmark staging allocation");
  return common_math::checked_multiply(
      common_math::checked_cast<std::uint64_t>(status.st_blocks, "benchmark allocation overflow"),
      std::uint64_t{512}, "benchmark allocation overflow");
}

std::optional<std::pair<std::uint32_t, std::uint32_t>> BenchmarkSplitWriter::header_dimensions(
    std::size_t slot) const {
  const std::lock_guard lock(impl_->facts_mutex);
  if (!impl_->header_known.at(slot))
    return std::nullopt;
  const auto& image = impl_->images.at(slot);
  return std::pair{image.source_width, image.source_height};
}

bool BenchmarkSplitWriter::image_complete(std::size_t slot) const {
  const std::lock_guard lock(impl_->facts_mutex);
  return impl_->complete.at(slot) != 0;
}

std::pair<std::uint32_t, std::uint32_t> BenchmarkSplitWriter::dimensions(std::size_t slot) const {
  const std::lock_guard lock(impl_->facts_mutex);
  if (!impl_->complete.at(slot))
    throw std::logic_error("benchmark image dimensions requested before pixel completion");
  const auto& image = impl_->images.at(slot);
  return {image.source_width, image.source_height};
}

std::size_t BenchmarkSplitWriter::completed() const noexcept {
  const std::lock_guard lock(impl_->facts_mutex);
  return std::ranges::count(impl_->complete, std::uint8_t{1});
}

void BenchmarkSplitWriter::invalidate_image(std::size_t slot) {
  bool invalidated;
  BenchmarkWriteProgressEvent progress;
  {
    const std::lock_guard lock(impl_->facts_mutex);
    invalidated = impl_->withdraw_pixels(slot);
    progress = impl_->progress;
  }
  if (invalidated && progress.images_invalidated)
    progress.images_invalidated(progress.context, 1);
}

void BenchmarkSplitWriter::release_input_directory() {
  const std::lock_guard lock(impl_->directory_mutex);
  impl_->close_directory();
}

void BenchmarkSplitWriter::invalidate_source(const std::filesystem::path& root) {
  {
    const std::lock_guard lock(impl_->directory_mutex);
    if (impl_->directory_root == root)
      impl_->close_directory();
  }
  std::uint64_t invalidated = 0;
  BenchmarkWriteProgressEvent progress;
  {
    const std::lock_guard lock(impl_->facts_mutex);
    progress = impl_->progress;
    for (std::size_t i = 0; i < impl_->images.size(); ++i) {
      if (impl_->sources.at(impl_->images[i].source_index).root == root)
        invalidated += impl_->withdraw_pixels(i);
    }
  }
  if (invalidated && progress.images_invalidated)
    progress.images_invalidated(progress.context, invalidated);
}

void BenchmarkSplitWriter::write_remaining(const BenchmarkWriteRequest& request) {
  {
    const std::lock_guard lock(impl_->facts_mutex);
    impl_->progress = request.progress;
  }
  auto slots = impl_->slots(request.split);
  std::erase_if(slots, [&](std::size_t slot) { return image_complete(slot); });
  if (slots.empty())
    return;
  if (impl_->execution) {
    impl_->execution->write_remaining(*this, request.split, slots);
    return;
  }
  const auto cpus = request.worker_cpus.empty()
                        ? mmltk::common::system::allowed_cpu_set()
                        : std::vector<int>(request.worker_cpus.begin(), request.worker_cpus.end());
  const int workers = std::max(
      1, std::min({request.num_workers,
                   common_math::checked_cast<int>(cpus.size(), "benchmark CPU count overflow"),
                   common_math::checked_cast<int>(slots.size(), "benchmark slot count overflow")}));
  detail::CompileExecution execution(workers, cpus, impl_->standalone_pixel_limits(workers),
                                     request.cancel_requested);
  detail::FileWorkQueue files(execution, execution.workers());
  std::vector<std::unique_ptr<detail::CompilePixelWorkspace>> workspaces;
  for (std::size_t i = 0; i < execution.workers(); ++i)
    workspaces.push_back(std::make_unique<detail::CompilePixelWorkspace>());
  std::vector<detail::CompileExecution::Completion> active;
  active.reserve(execution.workers());
  try {
    for (const auto slot : slots) {
      // The existing strict standalone writer admits each immutable header before
      // its actual workspace request; submitted pixels may finish independently.
      auto input = prepare_pixel(slot, 0);
      if (!input)
        continue;
      files
          .submit({.work =
                       [&] {
                         prepare_pixels(common_math::checked_cast<std::uint32_t>(
                             slot, "benchmark pixel slot overflow"));
                       }})
          .wait();
      active.push_back(
          execution.submit({.kind = CompileTaskKind::Pixels,
                            .resources = pixel_resources(*input),
                            .work =
                                [this, slot, input, &workspaces](
                                    std::size_t lane, const CompileAllowance& allowance) {
                                  write_pixel(slot, lane, input, allowance, *workspaces[lane]);
                                },
                            .retain_workspace = false}));
      if (active.size() == execution.workers()) {
        for (const auto& work : active)
          work.wait();
        active.clear();
      }
    }
    for (const auto& work : active)
      work.wait();
  } catch (...) {
    execution.cancel();
    try {
      execution.join();
    } catch (...) {
    }
    throw;
  }
}

BenchmarkSealedSplit BenchmarkSplitWriter::seal(const BenchmarkWriteRequest& request) {
  auto& state = *impl_;
  if (request.split.images.empty())
    throw std::runtime_error("benchmark final annotations are incomplete");
  const auto slots = state.slots(request.split, true);
  for (std::size_t i = 0; i < slots.size(); ++i) {
    throw_if_compiled_validation_cancelled(i, request.cancel_requested);
    const auto physical_slot =
        common_math::checked_cast<std::uint32_t>(slots[i], "benchmark slot overflow");
    const auto expected = benchmark_image_entry(request.split.images[i]);
    if (!state.entries[physical_slot].eligible()) {
      if (expected.num_instances)
        throw std::runtime_error("benchmark final label payload missing");
      write_label_output(physical_slot, expected, {});
    }
    const auto entry = state.entries[physical_slot];
    if (entry.num_instances != expected.num_instances ||
        entry.original_width != expected.original_width ||
        entry.original_height != expected.original_height || entry.source != expected.source ||
        entry.has_source_image_id != expected.has_source_image_id ||
        entry.source_image_id != expected.source_image_id)
      throw std::runtime_error("benchmark final annotation facts differ from the published slot");
  }
  std::vector<std::uint32_t> selected(slots.begin(), slots.end());
  return seal_slots(request, selected);
}

BenchmarkSealedSplit BenchmarkSplitWriter::seal_slots(const BenchmarkWriteRequest& request,
                                                      std::span<const std::uint32_t> slots) {
  auto& state = *impl_;
  const auto& policy = state.pixel_policy;
  if (request.resolution != policy.width || request.resize_mode != policy.mode ||
      request.resize_method != policy.method || request.split.class_names != state.class_names)
    throw std::runtime_error("benchmark final geometry or class catalog changed");
  if (slots.empty())
    throw std::runtime_error("required benchmark split contains no healthy images: " +
                             request.split.name);
  state.slots_storage->quiesce();
  auto layout = state.slots_storage->layout();
  layout.max_label_bytes = 0;
  std::vector<ImageEntry> index(state.images.size());
  std::uint32_t maximum = 0;
  auto class_catalog = std::make_shared<const catalog::ClassCatalog>(state.class_names,
                                                                     COMPILED_CLASS_NAME_CAPACITY);
  for (std::size_t i = 0; i < slots.size(); ++i) {
    throw_if_compiled_validation_cancelled(i, request.cancel_requested);
    const auto slot = slots[i];
    const auto& entry = state.entries.at(slot);
    const auto& image = state.images.at(slot);
    if (index[slot].eligible() || !state.complete[slot] || !entry.eligible() ||
        entry.original_width != image.source_width || entry.original_height != image.source_height)
      throw std::runtime_error("benchmark publication has unfinished or contradictory sample " +
                               std::to_string(image.source_image_id));
    if (state.slots_storage->planning()) {
      auto& source = state.pixel_sources.at(slot);
      const auto published =
          cached_image_path(state.sources.at(image.source_index).root, image.source_image_id);
      if (std::filesystem::exists(published))
        source.path = published;
    }
    index[slot] = entry;
    layout.max_label_bytes = std::max(layout.max_label_bytes, size_t{entry.label_bytes});
    maximum = std::max<std::uint32_t>(maximum, entry.num_instances);
  }
  release_input_directory();
  const auto header = make_file_header(
      {common_math::checked_cast<std::uint32_t>(slots.size(), "benchmark image count overflow"),
       policy.width, policy.height, 3U, maximum, state.stride, policy.mode},
      class_catalog->names(), layout);
  detail::CompileObservationClock sync_clock{false};
  state.slots_storage->seal(
      header, state.catalog_bytes, index, request.cancel_requested,
      [&] {
        MMLTK_BENCHMARK_TRACE(request.trace, "benchmark.split_sync.started",
                              {"split", request.split.name}, {"bytes", layout.total_size});
        sync_clock = detail::CompileObservationClock{
          request.trace.accepts("benchmark.split_sync.completed")};
      },
      [&] {
        MMLTK_BENCHMARK_TRACE(request.trace, "benchmark.split_sync.completed",
                              {"split", request.split.name}, {"bytes", layout.total_size},
                              {"duration_ns", sync_clock.elapsed()});
      });
  throw_if_benchmark_cancelled(request.cancel_requested);
  CompiledDatasetInfo info{request.output_path, header, std::move(class_catalog)};
  return {std::move(state.staging), std::move(info), std::move(state.pixel_sources)};
}

void BenchmarkSplitWriter::finish(const BenchmarkWriteRequest& request) {
  auto& files = impl_->output();
  std::optional<BenchmarkSealedSplit> sealed;
  files.submit({.work = [&] { sealed = seal(request); }}).wait();
  sealed->artifact.publish(request.output_path, request.cancel_requested,
                           detail::StagedArtifact::Publication::DurableReplace, request.overwrite);
}

void write_benchmark_split(const BenchmarkWriteRequest& request) {
  for (const auto& image : request.split.images)
    if (!image.source_width || !image.source_height ||
        image.source_index >= request.split.sources.size())
      throw std::runtime_error("benchmark image metadata is incomplete");
  BenchmarkSplitWriter writer(request);
  writer.write_remaining(request);
  writer.finish(request);
}

std::array<BenchmarkSealedSplit, 2> seal_benchmark_splits(
    BenchmarkCompilePipeline& pipeline,
    const std::function<BenchmarkSealedSplit(std::size_t)>& seal) {
  std::array<BenchmarkSealedSplit, 2> results{};
  std::array<detail::CompileExecution::Completion, 2> completions;
  std::exception_ptr failure;
  for (std::size_t i = 0; i < results.size(); ++i) {
    try {
      completions[i] = pipeline.files().submit({.work = [&, i] { results[i] = seal(i); }});
    } catch (...) {
      if (!failure)
        failure = std::current_exception();
      break;
    }
  }
  for (const auto& completion : completions)
    if (completion) {
      try {
        completion.wait();
      } catch (...) {
        if (!failure)
          failure = std::current_exception();
      }
    }
  if (failure)
    std::rethrow_exception(failure);
  return results;
}
}  // namespace mmltk::backend::data::benchmark_internal
