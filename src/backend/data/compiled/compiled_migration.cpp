#include "compiled_migration.h"
#include "detail/compiled_publication.h"
#include "detail/tensor_compilation.h"
#include "common/io/file_digest.h"
#include "common/io/file_memory.h"
#include "common/io/staging_directory.h"
#include "common/math/checked_arithmetic.h"
#include "compile_execution.h"
#include "compile_pixel_workspace.h"
#include "pch_std.h"
#include "storage/compiled_slot_storage.h"
#include "storage/file_work_queue.h"
#include "pch_linux.h"
#include "compiled_dataset.h"
#include "compiled_file_utils.h"
#include "compiled_object_manifest.h"
#include "storage/storage_reservation.h"

namespace mmltk::backend::data {
namespace {
/// Use the tensor wire records and publication primitives for dataset conversion.
using namespace tensor;
/// Keep a descriptor open for bounded reads throughout migration.
using common::io::FileHandle;
/// Capture source identity and size for subsequent change checks.
using common::io::FileSnapshot;
/// Compute integrity digests over the encoded byte ranges.
using common::io::sha256_bytes;
/// Guard accumulated workspace and storage charges against overflow.
using common::math::checked_add;
/// Reject values outside the destination index type.
using common::math::checked_cast;
/// Resolve source and publication paths in the filesystem.
namespace fs = std::filesystem;
/// Observe cancellation across admission, transfer and verification.
using Cancellation = common::concurrency::CancellationObservation;
}  // namespace

/// Keep a split and its backing generation available until publication commits.
struct detail::MigrationInput final {
  /// Identify the logical partition to retain or replace.
  Split split;
  /// Record the file or coordinator identity at admission.
  FileSnapshot snapshot;
  /// Own the input descriptor for legacy splits and compiler journals.
  FileHandle file;
  /// Hold the parsed index or the retained tensor generation.
  CompiledDataset dataset;
  /// Borrow the ordered pixel inputs for compiler journals only.
  std::span<const TensorPixelSource> pixels;

  /// Load a named legacy split for interruptible copying.
  MigrationInput(const CompiledSplitSource& source, Cancellation stop)
      : split(split_id(source.split)), file(FileHandle::open_nonblocking(source.path)) {
    open(source.path, stop);
  }

  /// Accept a sealed journal only with a unique path and one pixel source per slot.
  MigrationInput(const SealedTensorSplit& source, Cancellation stop)
      : split(split_id(source.split)),
        file(FileHandle::open_nonblocking(source.artifact.path())),
        pixels(source.pixels) {
    const auto seal = source.artifact.sealed_snapshot();
    if (pixels.empty() || FileSnapshot::ReadSymbolicLink(source.artifact.path()))
      throw std::runtime_error("invalid sealed tensor journal");
    open(source.artifact.path(), stop, &seal);
    if (pixels.size() != dataset.slot_count())
      throw std::logic_error("tensor source membership changed");
  }

  /// Reuse an unchanged partition from the previous generation after checking its split.
  MigrationInput(Split id, const fs::path& path, Cancellation stop,
                 const std::shared_ptr<const Object>& previous)
      : split(id),
        snapshot(previous->snapshot()),
        dataset(CompiledDataset::open(CompiledFile(previous->view(path)),
                                      CompiledDataset::AccessPattern::Sequential,
                                      {.cancellation = stop})) {
    if (dataset.object()->split() != split)
      throw std::runtime_error("previous split generation differs");
    check();
  }

private:
  /// Check an optional seal and load the format 12 index without mapping payloads.
  void open(const fs::path& path, Cancellation stop, const FileSnapshot* seal = nullptr) {
    snapshot = FileSnapshot::Read(file.get(), path);
    if (seal && *seal != snapshot)
      throw std::runtime_error("sealed tensor journal changed before migration");
    // Source journals and explicit copies are format 12. Retain their one
    // descriptor for interruptible bounded reads instead of mapping payloads.
    dataset.path_ = path;
    dataset.load_index(std::numeric_limits<std::size_t>::max(),
                       CompiledDataset::AccessPattern::Sequential, {.cancellation = stop}, &file);
    check();
  }

public:
  /// Return the checked byte position of a slot's annotation block.
  std::size_t label_offset(std::uint32_t slot) const {
    return dataset.layout_.checked_label_offset(dataset.image_entry(slot));
  }

  /// Fill an exactly sized annotation buffer in cancellable chunks.
  void read_labels(std::uint32_t slot, std::span<std::byte> buffer, Cancellation stop) const {
    const auto offset = label_offset(slot);
    if (buffer.size() != dataset.image_entry(slot).label_bytes)
      throw std::logic_error("migration annotation extent differs");
    for (std::size_t i = 0; i < buffer.size();) {
      const auto bytes = std::min(CompiledDataset::read_chunk_bytes, buffer.size() - i);
      file.pread_all(buffer.data() + i, bytes, offset + i, nullptr, stop);
      i += bytes;
    }
  }

  /// Interpret caller-owned label bytes using the slot metadata and class catalog.
  ImageAnnotations annotations(std::uint32_t slot, std::span<const std::byte> buffer) const {
    return annotation_view(dataset.image_entry(slot), buffer, dataset.class_catalog().get());
  }

  /// Reject changed inputs or a sealed journal that lost its unique name.
  void check() const {
    if (dataset.object())
      return dataset.object()->require_unchanged();
    snapshot.RequireUnchanged(file.get(), dataset.path());
    if (!pixels.empty()) {
      struct stat status{};
      if (::fstat(file.get(), &status) || status.st_nlink != 1 ||
          !common::io::same_staged_node(file.get(), AT_FDCWD, dataset.path().c_str()))
        throw std::runtime_error("sealed journal lost its unique name");
    }
  }
};

namespace {
/// Refer to the retained split reader during planning and writing.
using Input = detail::MigrationInput;

/// Keep source, capacity and output decisions together for one publication attempt.
struct Plan final {
  /// Describe the generation and the placement of all splits.
  Manifest manifest;
  /// Accumulate metadata and payload extents per output shard.
  std::vector<ShardIndex> indexes;
  /// Own the admitted readers until final source verification.
  std::vector<Input> inputs;
  /// Borrow reserved shard targets from the destination owner.
  std::span<const Destination> destinations;
  /// Store encoded class metadata shared by the samples.
  Bytes semantics;
  /// Accumulate sizes, counts and coordinator evidence for the caller.
  TensorPublication publication;
};

/// Abort migration at an explicit cancellation boundary.
void cancel(Cancellation stop) {
  throw_if_compiled_validation_cancelled(0, stop);
}

/// Reject duplicate sources or incompatible geometry and catalog order before admission.
void add_input(Plan& plan, Input input) {
  const auto split = input.split;
  if (std::ranges::any_of(plan.inputs, [&](const Input& existing) {
        return existing.split == split ||
               (!input.dataset.object() && existing.snapshot == input.snapshot);
      }))
    throw std::runtime_error("duplicate migration split or input identity");
  const auto& dataset = input.dataset;
  const auto& header = dataset.header();
  auto& manifest = plan.manifest;
  auto& c = manifest.control;
  if (plan.inputs.empty()) {
    const auto encoded = encode_compiled_catalog(*dataset.class_catalog());
    manifest.catalog.resize(encoded.size());
    std::memcpy(manifest.catalog.data(), encoded.data(), encoded.size());
    plan.semantics = encode_semantics(*dataset.class_catalog());
    c.width = header.image_width;
    c.height = header.image_height;
    c.resize = static_cast<std::uint8_t>(header.resize_mode);
  } else if (c.width != header.image_width || c.height != header.image_height ||
             c.resize != static_cast<std::uint8_t>(header.resize_mode) ||
             !plan.inputs.front().dataset.class_catalog()->ordered_equal(*dataset.class_catalog()))
    throw std::runtime_error("tensor source catalog or geometry differs");
  if (dataset.eligible_count() != header.num_images)
    throw std::runtime_error("source eligible population differs");
  input.check();
  plan.inputs.push_back(std::move(input));
}

/// Assign rows within available capacity and finalize shard layouts and byte charges.
void prepare(Plan& plan, const CompileOutputOptions& options,
             detail::StorageReservationPool& coordinator, Cancellation stop) {
  auto& manifest = plan.manifest;
  auto& c = manifest.control;
  c.backend = options.backend;
  const auto count = plan.destinations.size();
  plan.indexes.resize(count);
  std::vector<std::uint64_t> useful(count), charged(count), available(count);
  const auto stride = plan.inputs.front().dataset.header().image_stride;
  for (std::size_t i = 0; i < count; ++i) {
    auto& h = plan.indexes[i].header;
    const auto& destination = plan.destinations[i];
    h.alignment = destination.alignment;
    h.object = c.object;
    h.shard = manifest.members[i].shard;
    h.flags = c.resize;
    h.generation = c.generation;
    auto& m = manifest.members[i];
    m.filesystem = destination.filesystem;
    m.alignment = h.alignment;
    m.base = destination.base;
    available[i] =
        destination.backend == CompileBackend::File
            ? Destination::usable(
                  detail::StorageReservationPool(destination.path, {}, &coordinator).remaining())
            : destination.available;
    charged[i] =
        ShardIndex::fixed_bytes(manifest.catalog.size(), plan.semantics.size(), h.alignment);
  }
  for (const auto& input : plan.inputs) {
    const auto& dataset = input.dataset;
    const auto& header = dataset.header();
    auto& split = manifest.splits.emplace_back(Membership{
      input.split, 0, header.num_slots, header.num_images, 0, 0, manifest.locations.size()});
    plan.publication.images += header.num_images;
    auto& split_bytes = plan.publication.split_bytes.emplace_back(0);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> regions;
    std::vector<std::byte> labels;
    for (std::uint32_t slot = 0; slot < header.num_slots; ++slot) {
      throw_if_compiled_validation_cancelled(slot, stop);
      const auto& entry = dataset.image_entries()[slot];
      const bool active = entry.eligible();
      if (entry.status != ImageStatus::Inactive && !active)
        throw std::runtime_error("unknown format-12 slot status");
      const Source source{entry.source_image_id, entry.num_runs, 0,
                          entry.num_instances,   entry.source,   entry.has_source_image_id,
                          entry.label_bytes};
      if (!SourceRecord::valid_identity(source) ||
          std::ranges::any_of(entry._reserved, [](auto byte) { return byte != 0; }))
        throw std::runtime_error("invalid compiled source identity");
      if (!active && (entry.label_bytes || entry.num_instances || entry.num_runs))
        throw std::runtime_error("inactive source contains unresolved annotations");
      if (active) {
        CompiledRecordChecks::metadata(entry, header, slot);
        (void)dataset.pixel_offset(slot);
        if (!dataset.object()) {
          (void)input.label_offset(slot);
          regions.emplace_back(entry.pixel_offset + 0U, entry.pixel_offset + stride);
          if (entry.label_bytes)
            regions.emplace_back(entry.label_offset + 0U, entry.label_offset + entry.label_bytes);
        }
        split.max_instances = std::max<std::uint32_t>(
            split.max_instances, static_cast<std::uint32_t>(entry.num_instances));
        split.max_labels = std::max<std::uint32_t>(split.max_labels,
                                                   static_cast<std::uint32_t>(entry.label_bytes));
      }
      const auto pixels = active ? stride : 0;
      const auto numeric = active ? width<NumericIdentity>() + source.label_bytes : 0;
      std::size_t selected = count;
      std::uint64_t addition{};
      for (std::size_t i = 0; i < count; ++i) {
        const auto cost = plan.indexes[i].row_growth(pixels, numeric);
        if (charged[i] > available[i] || cost > available[i] - charged[i])
          continue;
        if (selected == count || useful[i] < useful[selected] ||
            (useful[i] == useful[selected] && charged[i] < charged[selected])) {
          selected = i;
          addition = cost;
        }
      }
      if (selected == count)
        throw detail::InsufficientStorage("insufficient disjoint tensor shard capacity");
      auto& index = plan.indexes[selected];
      charged[selected] += addition;
      useful[selected] += pixels + numeric;
      split_bytes += addition;
      const auto status = static_cast<std::uint16_t>(entry.status);
      manifest.locations.push_back(
          {slot, static_cast<std::uint32_t>(selected), input.split, status, index.samples.size()});
      auto& sample = index.samples.emplace_back();
      sample.sample_id = slot;
      sample.split = input.split;
      sample.status = status;
      sample.width = c.width;
      sample.height = c.height;
      sample.row_stride = c.width * 4ULL;
      sample.plane_stride = sample.row_stride * c.height;
      sample.original_width = entry.original_width;
      sample.original_height = entry.original_height;
      auto& record = index.sources.emplace_back();
      record.source = source;
      const auto name = std::format(
          "{}/{}", split_name(input.split),
          entry.has_source_image_id ? std::uint64_t(entry.source_image_id) : std::uint64_t(slot));
      if (name.size() > record.name.size())
        throw std::logic_error("tensor source name overflow");
      std::ranges::copy(name, record.name.begin());
      sample.source_string_bytes = static_cast<std::uint32_t>(name.size());
      index.targets.emplace_back();
      // A joint header is present only for nonempty joint payloads. Derive
      // its count from the recorded byte length without touching the runs.
      if (entry.label_bytes > annotation_layout(entry.num_instances, entry.num_runs).used_bytes) {
        if (dataset.object())
          record.source.joints = dataset.object()->select(slot).numeric.source.joints;
        else {
          labels.resize(entry.label_bytes);
          input.read_labels(slot, labels, stop);
          record.source.joints = checked_cast<std::uint32_t>(
              input.annotations(slot, labels).joints.size(), "tensor joint count exceeds format");
        }
      }
    }
    std::ranges::sort(regions);
    for (std::size_t n = 1; n < regions.size(); ++n)
      if (regions[n].first < regions[n - 1].second)
        throw std::runtime_error("overlapping legacy image or annotation extent");
  }
  for (std::size_t i = 0; i < count; ++i) {
    auto& index = plan.indexes[i];
    index.layout(manifest.catalog.size(), plan.semantics.size(), stride);
    manifest.members[i].bytes = index.header.object_bytes;
    if (index.samples.empty())
      charged[i] = checked_add(charged[i], ShardIndex::table_bytes(0, index.header.alignment, true),
                               "tensor empty shard overflow");
    if (charged[i] != index.header.object_bytes)
      throw std::logic_error("tensor placement charge differs from member layout");
    if (index.header.object_bytes > available[i])
      throw detail::InsufficientStorage("insufficient tensor metadata or payload space");
  }
  manifest.plan();
  manifest.verify_rows(plan.indexes, stop);
  std::size_t metadata = c.bytes;
  for (const auto& index : plan.indexes)
    metadata = extent_end(metadata, index.section(Kind::Images).offset, COMPILED_METADATA_CAPACITY);
  if (c.object_bytes > options.byte_budget)
    throw detail::InsufficientStorage("complete tensor object exceeds configured byte budget");
  plan.publication.bytes = c.object_bytes;
  plan.publication.generation = c.generation;
}

/// Read back the requested extent in cancellable scratch-sized chunks and reject a digest mismatch.
void verify_copy(const BlockTarget& file, std::uint64_t offset, const Digest& expected,
                 std::uint64_t bytes, std::span<std::uint8_t> scratch, Cancellation stop) {
  common::io::Sha256Hasher digest;
  while (bytes) {
    cancel(stop);
    const auto count = std::min<std::size_t>(bytes, scratch.size());
    auto region = std::span(scratch).first(count);
    file.read(offset, region, stop);
    digest.Update(region);
    offset += count;
    bytes -= count;
  }
  if (digest.Finish() != expected)
    throw std::runtime_error("tensor readback differs from the source");
}

/// Retain one arena lease from encoded input through physical output completion.
struct RowWork {
  /// Borrow the split owning this slot's labels.
  const Input* input{};
  /// Borrow the admitted encoded image description.
  const detail::TensorPixelSource* source{};
  /// Identify the target row and its reserved extents.
  Selection selected{};
  /// Plan decode and conversion work for this image geometry.
  detail::CompilePixelWorkspacePlan pixel;
  /// Budget the descriptor, work buffers and padded outputs together.
  detail::CompileResources demand{};
  /// Hold the execution credits and workspace for the entire row.
  detail::CompileAllowance allowance;
  /// Track completion until the worker releases this row.
  detail::CompileExecution::Completion completion;
  /// View the arena region for the padded planar image.
  std::span<std::uint8_t> image;
  /// View the region reserved for encoded target columns.
  std::span<std::uint8_t> columns;
  /// Hold the source image bytes in the leased arena.
  std::span<std::uint8_t> encoded;
  /// Supply temporary storage to the pixel conversion lane.
  std::span<std::byte> scratch;
  /// Retain journal bytes until the targets have been encoded.
  std::span<std::byte> labels;

  /// Check source size and image geometry before computing the full resource request.
  RowWork(const Input& owner, Selection selection)
      : input(&owner),
        source(&owner.pixels[selection.sample.sample_id]),
        selected(selection),
        pixel(detail::compile_pixel_workspace_plan(source->header, source->policy)),
        demand(pixel.resources()) {
    if (!source->encoded_bytes || FileSnapshot::Read(source->path).bytes != source->encoded_bytes ||
        pixel.destination().capacity_bytes != selected.image.useful)
      throw std::logic_error("invalid tensor pixel source geometry");
    demand.descriptors = 1;
    demand.bytes =
        checked_add(demand.bytes, compiled_align_up(selected.numeric.source.label_bytes, 64),
                    "annotation workspace overflow");
    demand.bytes = checked_add(demand.bytes, compiled_align_up(source->encoded_bytes, 64),
                               "encoded workspace overflow");
    demand.bytes = checked_add(demand.bytes, selected.image.padded, "pixel workspace overflow");
    demand.bytes = checked_add(demand.bytes, selected.targets.padded, "numeric workspace overflow");
  }

  /// Partition the leased arena and read the source and labels with cancellation.
  void read(Cancellation stop) {
    auto file = FileHandle::open_nonblocking(source->path);
    const auto snapshot = FileSnapshot::Read(file.get(), source->path);
    if (snapshot.bytes != source->encoded_bytes)
      throw std::runtime_error("admitted image length changed");
    auto arena = allowance.workspace();
    auto bytes = std::span(reinterpret_cast<std::uint8_t*>(arena.data()), arena.size());
    image = bytes.first(selected.image.padded);
    columns = bytes.subspan(image.size(), selected.targets.padded);
    labels = arena.subspan(image.size() + columns.size(), selected.numeric.source.label_bytes);
    input->read_labels(static_cast<std::uint32_t>(selected.sample.sample_id), labels, stop);
    const auto offset = image.size() + columns.size() + compiled_align_up(labels.size(), 64);
    encoded = bytes.subspan(offset, source->encoded_bytes);
    scratch = arena.subspan(offset + compiled_align_up(encoded.size(), 64), pixel.bytes());
    file.pread_all(encoded.data(), encoded.size(), 0, nullptr, stop);
    snapshot.RequireUnchanged(file.get(), source->path);
  }

  /// Convert the image and annotations into the selected padded tensor ranges.
  void render(detail::CompilePixelWorkspace& lane, ShardIndex& index,
              const detail::TensorWorkers& workers, Cancellation stop) {
    cancel(stop);
    if (sha256_bytes(encoded) != source->digest)
      throw std::runtime_error("admitted image changed before tensor materialization");
    const auto slot =
        checked_cast<std::uint32_t>(selected.sample.sample_id, "tensor slot overflow");
    if (workers.task)
      workers.task(slot, false);
    const auto& dataset = input->dataset;
    const auto annotations = input->annotations(slot, labels);
    (void)admit_compiled_annotations(dataset.image_entry(slot), annotations, dataset.header(), slot,
                                     stop);
    encode_targets(selected.numeric, annotations, index.header.alignment, columns);
    detail::CompilePixelObserver observer;
    std::exception_ptr observer_error;
    if (workers.observe)
      observer = [&](const auto& value) {
        try {
          workers.observe(slot, selected, value);
        } catch (...) {
          observer_error = std::current_exception();
        }
      };
    auto* row_data = reinterpret_cast<float*>(image.data());
    lane.write(
        pixel, encoded, source->header, scratch, {row_data, pixel.destination()}, +[] {}, observer);
    if (observer_error)
      std::rethrow_exception(observer_error);
    if (!std::ranges::all_of(std::span(row_data, selected.image.useful / sizeof(float)),
                             [](float x) { return std::isfinite(x); }))
      throw std::runtime_error("nonfinite tensor pixel");
    std::ranges::fill(image.subspan(selected.image.useful), 0);
    index.checksums[selected.sample.integrity_index] = sha256_bytes(image);
    index.checksums[selected.sample.integrity_index + 1] = sha256_bytes(columns);
    if (workers.task)
      workers.task(slot, true);
  }
};

/// Run bounded waves that can shrink to one exceptional row without starving its admission.
void materialize(Plan& plan, ShardIndex& index, BlockTarget& file, detail::TensorWorkers& workers,
                 Cancellation stop) {
  auto& execution = workers.execution;
  auto pixels = execution.open_class(detail::CompileWorkClass::Pixels);
  std::vector<detail::CompilePixelWorkspace> lanes(execution.workers());
  std::vector<RowWork> wave;
  wave.reserve(lanes.size());
  const auto drain = [&](std::exception_ptr failure = {}) {
    for (auto& row : wave) {
      try {
        row.completion.wait();
      } catch (...) {
        if (!failure)
          failure = std::current_exception();
      }
      row.completion = {};
    }
    if (failure)
      std::rethrow_exception(failure);
  };
  for (std::size_t i = 0; i < index.samples.size();) {
    wave.clear();
    while (i < index.samples.size() && wave.size() < lanes.size()) {
      cancel(stop);
      const auto& sample = index.samples[i];
      const auto input = std::ranges::find(plan.inputs, sample.split, &Input::split);
      if (input == plan.inputs.end())
        throw std::logic_error("missing input for tensor row");
      if (!sample.status || input->pixels.empty()) {
        ++i;
        continue;
      }
      const auto& manifest = plan.manifest;
      auto& row = wave.emplace_back(
          *input, index.select(manifest.locations.at(manifest.membership(sample.split).first +
                                                     sample.sample_id),
                               manifest.control));
      if (wave.size() == 1)
        row.allowance = execution.reserve(row.demand);
      else if (auto allowance = execution.try_reserve(row.demand))
        row.allowance = std::move(*allowance);
      else {
        wave.pop_back();
        break;
      }
      ++i;
    }
    try {
      for (auto& row : wave)
        row.completion = workers.files.submit(
            {.work = [&row, stop] { row.read(stop); }, .bytes = row.source->encoded_bytes});
      drain();
      for (auto& row : wave)
        row.completion = execution.submit(
            {.kind = detail::CompileTaskKind::Pixels,
             .resources = row.demand,
             .work = [&row, &lanes, &index, &workers, stop](
                         std::size_t lane,
                         const auto&) { row.render(lanes.at(lane), index, workers, stop); },
             .allowance = row.allowance,
             .finite_consumer = true,
             .retain_workspace = false});
      drain();
      for (auto& row : wave)
        row.completion =
            workers.files.submit({.work =
                                      [&file, &row, stop] {
                                        file.write(row.selected.image.offset, row.image, stop);
                                        file.write(row.selected.targets.offset, row.columns, stop);
                                      },
                                  .bytes = row.image.size() + row.columns.size()});
      drain();
      if (workers.completed)
        for (std::size_t n = 0; n < wave.size(); ++n)
          workers.completed();
    } catch (...) {
      drain(std::current_exception());
    }
  }
}

/// Write and verify one shard while reporting copied and checked slot totals.
void write_shard(Plan& plan, std::uint32_t number, Cancellation stop,
                 const MigrationProgress& progress, std::uint64_t& copied, std::uint64_t& completed,
                 BlockTarget& file, detail::TensorWorkers* workers) {
  auto& manifest = plan.manifest;
  auto& index = plan.indexes.at(number);
  const auto& h = index.header;
  auto& member = manifest.members[number];
  auto& destination = plan.destinations[number];
  if (workers)
    materialize(plan, index, file, *workers, stop);
  const auto copy_done = [&] {
    ++copied;
    if (progress.copied)
      progress.copied(copied, plan.publication.slots);
    cancel(stop);
  };
  constexpr std::size_t window = 65536;
  detail::CompileAllowance verification;
  Bytes storage;
  if (workers)
    verification =
        workers->execution.reserve({.bytes = window + h.alignment,
                                    .supplied_workspace = true,
                                    .completion_workspace = true,
                                    .workspace_class = detail::CompileWorkClass::Output});
  else
    storage.resize(window + h.alignment);
  auto work = workers ? std::span(reinterpret_cast<std::uint8_t*>(verification.workspace().data()),
                                  window + h.alignment)
                      : std::span(storage);
  auto scratch = work.first(window), padding = work.subspan(window);
  std::ranges::fill(padding, 0);
  std::vector<std::byte> labels;
  Bytes columns;
  for (const auto& sample : index.samples) {
    cancel(stop);
    if (sample.status) {
      const auto input = std::ranges::find(plan.inputs, sample.split, &Input::split);
      if (input == plan.inputs.end())
        throw std::logic_error("missing planned tensor source");
      if (!input->pixels.empty()) {
        if (!workers)
          throw std::logic_error("missing tensor compiler workers");
        copy_done();
        continue;
      }
      const auto& source = input->dataset;
      const auto slot = checked_cast<std::uint32_t>(sample.sample_id, "tensor slot overflow");
      const auto selected = index.select(
          manifest.locations.at(manifest.membership(sample.split).first + slot), manifest.control);
      if (const auto& previous = source.object()) {
        // Replacing only one logical split retains the others by verified
        // bounded offline copy, including when the old member is a raw region.
        const auto prior = previous->select(slot);
        const auto& origin = previous->shard(prior.location.shard).file;
        auto& buffer = scratch;
        const auto copy = [&](const Extent& original_extent, const Extent& output) {
          if (original_extent.useful != output.useful)
            throw std::runtime_error("tensor replacement shape changed");
          common::io::Sha256Hasher original, replacement;
          for (std::size_t offset = 0; offset < original_extent.padded;) {
            const auto count =
                std::min<std::uint64_t>(original_extent.padded - offset, buffer.size());
            const auto bytes = std::span(buffer).first(count);
            origin.read(original_extent.offset + offset, bytes, stop);
            original.Update(bytes);
            if (offset < original_extent.useful) {
              const auto useful =
                  bytes.first(std::min<std::uint64_t>(original_extent.useful - offset, count));
              file.write(output.offset + offset, useful, stop);
              replacement.Update(useful);
            }
            offset += count;
          }
          if (original.Finish() != original_extent.digest)
            throw std::runtime_error("previous tensor payload is corrupt");
          const auto tail = std::span(padding).first(output.padded - output.useful);
          if (!tail.empty())
            file.write(output.offset + output.useful, tail, stop);
          replacement.Update(tail);
          return replacement.Finish();
        };
        index.checksums[sample.integrity_index] = copy(prior.image, selected.image);
        index.checksums[sample.integrity_index + 1] = copy(prior.targets, selected.targets);
      } else {
        const auto& entry = source.image_entry(slot);
        labels.resize(entry.label_bytes);
        input->read_labels(slot, labels, stop);
        const auto annotations = input->annotations(slot, labels);
        (void)admit_compiled_annotations(entry, annotations, source.header(), slot, stop);
        columns.resize(selected.targets.padded);
        encode_targets(selected.numeric, annotations, h.alignment, columns);
        common::io::Sha256Hasher hash;
        const auto first = source.pixel_offset(slot);
        for (std::size_t offset = 0; offset < sample.image_useful_bytes;) {
          cancel(stop);
          const auto bytes = scratch.first(
              std::min<std::size_t>(scratch.size(), sample.image_useful_bytes - offset));
          input->file.pread_all(bytes.data(), bytes.size(), first + offset, nullptr, stop);
          for (std::size_t i = 0; i < bytes.size(); i += sizeof(float)) {
            float value;
            std::memcpy(&value, bytes.data() + i, sizeof(value));
            if (!std::isfinite(value))
              throw std::runtime_error("nonfinite compiled source pixel");
          }
          hash.Update(bytes);
          file.write(selected.image.offset + offset, bytes, stop);
          offset += bytes.size();
        }
        const auto tail = padding.first(sample.image_padded_bytes - sample.image_useful_bytes);
        hash.Update(tail);
        index.checksums[sample.integrity_index] = hash.Finish();
        index.checksums[sample.integrity_index + 1] = sha256_bytes(columns);
        if (!tail.empty())
          file.write(selected.image.offset + sample.image_useful_bytes, tail, stop);
        file.write(selected.targets.offset, columns, stop);
      }
    }
    copy_done();
  }
  const auto& semantics = index.section(Kind::Semantics);
  auto table = plan.semantics;
  table.resize(semantics.padded_bytes);
  file.write(semantics.offset, table, stop);
  index.checksums.back() = sha256_bytes(table);
  const auto metadata = index.encode(manifest.catalog);
  member.header = h.header_sha256;
  file.write(0, metadata, stop);
  file.flush();
  const auto verify = [&] {
    verify_copy(file, 0, sha256_bytes(metadata), metadata.size(), scratch, stop);
    verify_copy(file, semantics.offset, index.checksums.back(), table.size(), scratch, stop);
    for (std::size_t row = 0; row < index.samples.size(); ++row) {
      const auto& sample = index.samples[row];
      if (sample.status) {
        const auto& target = index.targets[row];
        verify_copy(file, sample.image_offset, index.checksums[sample.integrity_index],
                    sample.image_padded_bytes, scratch, stop);
        verify_copy(file, target.offset, index.checksums[sample.integrity_index + 1],
                    target.padded_bytes, scratch, stop);
      }
      ++completed;
      if (progress.verified)
        progress.verified(completed, plan.publication.slots);
      cancel(stop);
    }
  };
  if (workers)
    workers->files.submit({.work = verify, .bytes = member.bytes}).wait();
  else
    verify();
  cancel(stop);
  file.commit(destination, member);
  const auto reopened =
      BlockTarget::open(file.path(), manifest.control.backend, h.object, h.generation, member);
  (void)ShardIndex::read(reopened, manifest.control, manifest.catalog, stop);
}

/// Preserve untouched splits, reserve capacity and commit a verified generation under the
/// publication lock.
TensorPublication write_tensor(Plan& plan, detail::PublicationLock& owner, Destinations& admitted,
                               detail::StorageReservationPool& ledger, Cancellation stop,
                               const MigrationProgress& progress,
                               const detail::TensorCompilation* compiler) {
  const auto& options = admitted.options();
  if (options.format != CompileFormat::Tensor13)
    throw std::invalid_argument("invalid tensor layout or shard count");
  admitted.check();
  plan.destinations = admitted.targets();
  detail::DirectPublication publication(owner);
  const auto& root = publication.root();
  const auto locator = root / coordinator_name;
  detail::protect_destinations(admitted, root);
  if (!compiler)
    for (const auto& input : plan.inputs)
      detail::protect_destinations(admitted, input.dataset.path());
  auto& manifest = plan.manifest;
  auto& c = manifest.control;
  c.object = new_uuid();
  c.generation = 1;
  std::shared_ptr<const Object> prior;
  if (fs::exists(locator)) {
    const auto live = LiveManifest::open(root, stop);
    const auto& old = live->manifest();
    c.object = old.control.object;
    c.generation = checked_add(old.control.generation, 1, "tensor generation overflow");
    prior = Object::index(live, live->path(old.splits.front().split), stop);
    for (const auto& split : old.splits) {
      if (std::ranges::find(plan.inputs, split.split, &Input::split) == plan.inputs.end())
        add_input(plan, Input(split.split, live->path(split.split), stop, prior));
    }
  }
  for (const auto& item : fs::directory_iterator(root)) {
    if (item.path().extension() == ".bin" && !split_alias(item.path(), false))
      throw std::runtime_error("tensor publication would hide a legacy split");
  }
  for (const auto& input : plan.inputs) {
    const auto alias = root / (split_name(input.split) + ".bin");
    if (!split_alias(alias, true))
      throw std::runtime_error("refusing to replace an existing legacy file or unrelated split");
  }
  // Existing generations and any retained compiler scratch are already charged
  // by statvfs. Reserve all growth before touching any new payload.
  detail::StorageReservationPool coordinator(root, {}, &ledger);
  for (const auto& input : plan.inputs)
    plan.publication.slots =
        extent_end(plan.publication.slots, input.dataset.slot_count(), UINT32_MAX);
  manifest.members.reserve(plan.destinations.size());
  manifest.paths.reserve(plan.destinations.size());
  for (const auto& target : plan.destinations) {
    auto& member = manifest.members.emplace_back();
    member.shard = new_uuid();
    manifest.paths.push_back(member_path(target, member.shard));
  }
  const auto controls = Manifest::coordinator_bytes(manifest.catalog.size(), plan.inputs.size(),
                                                    plan.publication.slots, manifest.paths);
  const auto pair = common::math::checked_multiply(compiled_align_up(controls, PAGE_SIZE), 2,
                                                   "tensor replacement footprint overflow");
  auto control_space = coordinator.reserve(
      checked_add(pair, 2 * PAGE_SIZE + (1ULL << 20), "tensor controls overflow"),
      "tensor coordinator and working space");
  prepare(plan, options, coordinator, stop);
  if (controls != c.bytes)
    throw std::logic_error("tensor control footprint changed");
  if (compiler)
    compiler->admit_companion(plan.publication);
  std::vector<detail::StorageReservationPool::Reservation> reservations(plan.destinations.size());
  for (std::size_t i = 0; i < plan.destinations.size(); ++i) {
    auto& target = plan.destinations[i];
    if (target.backend == CompileBackend::RawRegion)
      continue;
    detail::StorageReservationPool volume(target.path, {}, &coordinator);
    reservations[i] =
        volume.reserve(checked_add(manifest.members[i].bytes, Destination::working_margin,
                                   "tensor reservation overflow"),
                       "tensor shard and working space");
  }
  cancel(stop);
  control_space.reconcile(publication.write_intent(manifest, stop));
  std::uint64_t copied{}, completed{};
  for (const auto* report : {&progress.copied, &progress.verified})
    if (*report) {
      (*report)(0, plan.publication.slots);
      cancel(stop);
      publication.check();
    }
  std::vector<BlockTarget> files;
  files.reserve(manifest.members.size());
  for (std::uint32_t i = 0; i < manifest.members.size(); ++i) {
    cancel(stop);
    publication.check();
    auto& file = files.emplace_back(admitted.begin(i, c.object, c.generation, manifest.members[i]));
    if (!file.raw())
      reservations[i].reconcile(file.descriptor());
  }
  for (std::uint32_t i = 0; i < manifest.members.size(); ++i)
    write_shard(plan, i, stop, progress, copied, completed, files[i],
                compiler ? &compiler->workers : nullptr);
  if (copied != plan.publication.slots || completed != plan.publication.slots)
    throw std::logic_error("tensor publication lost samples");
  publication.stage(manifest, prior.get(), stop, [&](std::size_t i) { plan.inputs.at(i).check(); });
  if (prior)
    prior->require_unchanged();
  if (compiler)
    compiler->before_commit();
  for (const auto& file : files)
    file.require_unchanged();
  for (const auto& target : plan.destinations)
    if (target.backend == CompileBackend::File)
      target.check();
  for (const auto& input : plan.inputs)
    input.check();
  cancel(stop);
  plan.publication.coordinator = publication.commit(stop);
  return std::move(plan.publication);
}
}  // namespace

TensorPublication migrate_compiled_dataset(std::span<const CompiledSplitSource> requested,
                                           const fs::path& output,
                                           const CompileOutputOptions& options, Cancellation stop,
                                           const MigrationProgress& progress) {
  cancel(stop);
  if (requested.empty() || requested.size() > 3 || output.empty() ||
      options.format != CompileFormat::Tensor13)
    throw std::invalid_argument("invalid tensor source or output");
  detail::PublicationLock owner(output);
  owner.check();
  Destinations targets(options);
  Plan plan;
  for (const auto& source : requested) {
    add_input(plan, Input(source, stop));
    detail::protect_compilation_paths(source.path, owner.output());
  }
  detail::StorageReservationPool ledger(owner.output());
  return write_tensor(plan, owner, targets, ledger, stop, progress, nullptr);
}

TensorPublication detail::compile_tensor(std::span<const SealedTensorSplit> requested,
                                         const TensorCompilation& compilation, Cancellation stop) {
  cancel(stop);
  if (requested.empty() || requested.size() > 3)
    throw std::invalid_argument("invalid tensor split count");
  compilation.output.check();
  Plan plan;
  for (const auto& source : requested)
    add_input(plan, Input(source, stop));
  return write_tensor(plan, compilation.output, compilation.destinations, compilation.storage, stop,
                      compilation.workers.progress, &compilation);
}
}  // namespace mmltk::backend::data
