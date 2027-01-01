#include "compiled_slot_storage.h"
#include "compiled/compiled_file_utils.h"
#include "staged_artifact.h"
#include "common/io/file_memory.h"
#include "common/math/checked_arithmetic.h"
#include <sys/mman.h>
#include <algorithm>
#include <array>
#include <stdexcept>
#include <utility>
import mmltk.common.logging.profile_utils;

namespace mmltk::backend::data::detail {
/// Coordinate per-image label writing with exclusive access to prepared pixels.
struct CompiledSlotStorage::Slot {
  /// Serialize updates to this slot's annotation storage.
  std::mutex labels;
  /// Borrow the mapped floating-point destination once the run is prepared.
  float* pixels = nullptr;
  /// Prevent overlapping CPU writers from using the same pixel range.
  bool pixel_borrowed = false;
};

/// Group consecutive slots sharing one checked file extent and optional mapping.
struct CompiledSlotStorage::PixelRun {
  /// Identify the first logical image in the run.
  std::uint32_t first;
  /// Locate the start of the run in the staged file in bytes.
  std::size_t offset;
  /// Measure the complete run's storage in bytes.
  std::size_t bytes;
  /// Retain the file view while any slot in this run can expose pixels.
  common::io::MappedByteRegion mapping;
  /// Keep per-slot locks and writer state at stable addresses.
  std::array<Slot, COMPILED_PIXEL_RUN_SLOTS> slots;

  /// Record the initial slot and its physical extent before mapping.
  PixelRun(std::uint32_t first_slot, std::size_t start, std::size_t length)
      : first(first_slot), offset(start), bytes(length) {}

  /// Calculate a slot's absolute byte position from the run base and image stride.
  [[nodiscard]] std::size_t pixel_offset(std::uint32_t slot, std::size_t stride) const noexcept {
    return offset + (slot - first) * stride;
  }
};

CompiledSlotStorage::CompiledSlotStorage(StagedArtifact& artifact, const FileLayout& layout,
                                         TensorPixelSources* sources)
    : artifact_(artifact), sources_(sources), layout_(layout), initial_count_(layout.num_slots) {
  if (sources_)
    sources_->resize(initial_count_);
  // The initial population already owns one checked dense region. Map it in
  // stable, bounded runs, including its exact partial tail.
  for (std::size_t first = 0; first < initial_count_; first += COMPILED_PIXEL_RUN_SLOTS) {
    const auto count = std::min(COMPILED_PIXEL_RUN_SLOTS, initial_count_ - first);
    const auto slot = static_cast<std::uint32_t>(first);
    runs_.push_back(std::make_unique<PixelRun>(slot, layout.dense_pixel_offset(slot),
                                               count * layout.image_stride));
  }
}

CompiledSlotStorage::~CompiledSlotStorage() {
  quiesce();
}

std::uint32_t CompiledSlotStorage::reserve_slot() {
  const std::lock_guard lock(mutex_);
  if (closed_)
    throw std::logic_error("compiled slot admission after seal");
  const auto slot = layout_.num_slots;
  auto next = layout_;
  next.set_slot_count(common::math::checked_add(slot, 1U, "compiled slot overflow"));
  if ((slot - initial_count_) % COMPILED_PIXEL_RUN_SLOTS == 0) {
    const auto bytes = common::math::checked_multiply(COMPILED_PIXEL_RUN_SLOTS, next.image_stride,
                                                      "compiled pixel run overflow");
    const auto offset = next.reserve_extent(bytes, PAGE_SIZE);
    runs_.push_back(std::make_unique<PixelRun>(slot, offset, bytes));
  }
  if (sources_)
    sources_->emplace_back();
  layout_ = next;
  return slot;
}

FileLayout CompiledSlotStorage::layout() const {
  const std::lock_guard lock(mutex_);
  return layout_;
}

void CompiledSlotStorage::assign_record(std::uint32_t index, ImageEntry& entry) {
  const std::lock_guard lock(mutex_);
  if (closed_)
    throw std::logic_error("compiled record assignment after seal");
  assign_record_locked(index, entry);
}

void CompiledSlotStorage::assign_record_locked(std::uint32_t index, ImageEntry& entry) {
  entry.pixel_offset = run_locked(index).pixel_offset(index, layout_.image_stride);
  layout_.assign_labels(entry);
}

CompiledSlotStorage::PixelRun& CompiledSlotStorage::run_locked(std::uint32_t index) {
  if (index >= layout_.num_slots)
    throw std::out_of_range("compiled storage slot");
  const auto initial_runs =
      (size_t{initial_count_} + COMPILED_PIXEL_RUN_SLOTS - 1) / COMPILED_PIXEL_RUN_SLOTS;
  const auto position = index < initial_count_
                            ? index / COMPILED_PIXEL_RUN_SLOTS
                            : initial_runs + (index - initial_count_) / COMPILED_PIXEL_RUN_SLOTS;
  return *runs_[position];
}

CompiledSlotStorage::Slot& CompiledSlotStorage::slot_locked(std::uint32_t index) {
  auto& run = run_locked(index);
  return run.slots[index - run.first];
}

void CompiledSlotStorage::record_source(std::uint32_t index, std::filesystem::path path,
                                        std::span<const std::uint8_t> encoded,
                                        const CompilePixelWorkspacePlan& plan) {
  auto digest = common::io::sha256_bytes(encoded);
  const std::lock_guard lock(mutex_);
  if (closed_ || !sources_)
    throw std::logic_error("tensor pixel planning has closed");
  sources_->at(index) = {std::move(path), digest, encoded.size(), plan.header(), plan.policy()};
}

void CompiledSlotStorage::prepare_pixels(std::uint32_t index) {
  if (planning())
    return;
  auto custody = operation(index);
  const std::lock_guard preparation(preparation_);
  std::unique_lock lock(mutex_);
  auto& run = run_locked(index);
  auto& value = run.slots[index - run.first];
  if (value.pixels)
    return;
  const auto stride = layout_.image_stride;
  const auto offset = run.pixel_offset(index, stride);
  lock.unlock();
  artifact_.allocate_range(offset, stride);
  const auto map_start = run.offset & ~(PAGE_SIZE - 1);
  if (!run.mapping.address()) {
    const auto bytes = run.offset - map_start + run.bytes;
    auto* address =
        ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, artifact_.file().get(),
               common::math::checked_cast<off_t>(map_start, "compiled mapping offset overflow"));
    if (address == MAP_FAILED)
      throw common::io::errno_error("compiled pixel run mmap failed");
    run.mapping.adopt(address, bytes);
    (void)::madvise(address, bytes, MADV_HUGEPAGE);
  }
  lock.lock();
  value.pixels = reinterpret_cast<float*>(static_cast<std::byte*>(run.mapping.address()) +
                                          (offset - map_start));
}

CompiledSlotStorage::PixelLease::PixelLease(CompiledSlotStorage* owner, Slot* slot, float* data)
    : owner_(owner), slot_(slot), data_(data) {
}

CompiledSlotStorage::PixelLease::PixelLease(PixelLease&& other) noexcept
    : owner_(std::exchange(other.owner_, nullptr)),
      slot_(std::exchange(other.slot_, nullptr)),
      data_(std::exchange(other.data_, nullptr)) {
}

CompiledSlotStorage::PixelLease& CompiledSlotStorage::PixelLease::operator=(
    PixelLease&& other) noexcept {
  if (this != &other) {
    // CLEANUP-IGNORE: Pixel-storage and terminal-retirement leases release different owners and transfer different identity fields.
    release();
    owner_ = std::exchange(other.owner_, nullptr);
    slot_ = std::exchange(other.slot_, nullptr);
    data_ = std::exchange(other.data_, nullptr);
  }
  return *this;
}

CompiledSlotStorage::PixelLease::~PixelLease() {
  release();
}

void CompiledSlotStorage::PixelLease::release() noexcept {
  if (!owner_)
    return;
  const std::lock_guard lock(owner_->mutex_);
  if (slot_)
    slot_->pixel_borrowed = false;
  if (--owner_->borrowers_ == 0 && owner_->closed_)
    owner_->changed_.notify_all();
  owner_ = nullptr;
}

CompiledSlotStorage::PixelLease CompiledSlotStorage::pixels(std::uint32_t index) {
  const std::lock_guard lock(mutex_);
  if (!closed_) {
    auto& slot = slot_locked(index);
    if (slot.pixels && !slot.pixel_borrowed) {
      slot.pixel_borrowed = true;
      ++borrowers_;
      return PixelLease(this, &slot, slot.pixels);
    }
  }
  throw std::logic_error("compiled pixels lack exclusive prepared custody");
}

CompiledSlotStorage::PixelLease CompiledSlotStorage::operation(std::uint32_t index) {
  const std::lock_guard lock(mutex_);
  if (closed_)
    throw std::logic_error("compiled slot operation after seal");
  (void)slot_locked(index);
  ++borrowers_;
  return PixelLease(this, nullptr, nullptr);
}

CompiledSlotStorage::LabelLease::LabelLease(CompiledSlotStorage& owner, std::uint32_t index,
                                            PixelLease custody, std::unique_lock<std::mutex> lock)
    : owner_(&owner), index_(index), custody_(std::move(custody)), lock_(std::move(lock)) {
}

CompiledSlotStorage::LabelLease& CompiledSlotStorage::LabelLease::operator=(
    LabelLease&& other) noexcept {
  if (this != &other) {
    // Release the old slot's mutex while its run still has counted custody.
    lock_ = std::move(other.lock_);
    custody_ = std::move(other.custody_);
    owner_ = other.owner_;
    index_ = other.index_;
  }
  return *this;
}

CompiledSlotStorage::LabelLease CompiledSlotStorage::labels(std::uint32_t index) {
  auto custody = operation(index);
  std::unique_lock lock(mutex_);
  auto& value = slot_locked(index);
  lock.unlock();
  return LabelLease(*this, index, std::move(custody), std::unique_lock(value.labels));
}

void CompiledSlotStorage::LabelLease::append(ImageEntry& entry,
                                             CompiledLabelWorkspace::OutputLease output,
                                             std::uint64_t ordinal_base) {
  {
    const std::lock_guard lock(owner_->mutex_);
    owner_->assign_record_locked(index_, entry);
  }
  write(entry, std::move(output), ordinal_base);
}

void CompiledSlotStorage::LabelLease::write(const ImageEntry& entry,
                                            CompiledLabelWorkspace::OutputLease output,
                                            std::uint64_t ordinal_base) {
  std::unique_lock lock(owner_->mutex_);
  const auto& layout = owner_->layout_;
  const auto offset = layout.checked_label_offset(entry);
  if (entry.pixel_offset != owner_->run_locked(index_).pixel_offset(index_, layout.image_stride))
    throw std::logic_error("compiled output addresses a different slot");
  lock.unlock();
  if (entry.label_bytes)
    owner_->artifact_.allocate_range(offset, entry.label_bytes);
  write_compiled_annotations(owner_->artifact_.file(), entry,
                             {output.labels, output.runs, output.joint_spans, output.joints},
                             ordinal_base);
}

void CompiledSlotStorage::LabelLease::settle_ordinals(const ImageEntry& entry, std::uint64_t base,
                                                      bool incomplete) {
  const auto offset = owner_->layout().checked_label_offset(entry);
  if (entry.num_instances * sizeof(PackedInstance) > entry.label_bytes)
    throw std::logic_error("compiled ordinal records exceed their selected extent");
  write_compiled_label_ordinals(owner_->artifact_.file(), offset, entry.num_instances, {}, base,
                                incomplete);
}

void CompiledSlotStorage::quiesce() {
  std::unique_lock lock(mutex_);
  closed_ = true;
  changed_.wait(lock, [&] { return borrowers_ == 0; });
  decltype(runs_){}.swap(runs_);
}

void CompiledSlotStorage::write_metadata(
    const FileHeader& header, std::span<const std::byte> catalog, std::span<const ImageEntry> index,
    common::concurrency::CancellationObservation cancellation) {
  {
    const std::lock_guard lock(mutex_);
    if (!closed_ || !runs_.empty() || header.num_slots != layout_.num_slots ||
        header.index_offset != layout_.index_offset || header.total_file_size != layout_.total_size)
      throw std::logic_error("compiled metadata requires a settled payload layout");
  }
  const auto layout = validate_compiled_file_sections(header, header.total_file_size);
  if (index.size_bytes() != layout.index_size || catalog.size() != header.catalog_bytes)
    throw std::logic_error("compiled metadata extent differs");
  const std::array ranges{common::io::FileHandle::Range{0, sizeof(header) + catalog.size()},
                          common::io::FileHandle::Range{layout.index_offset, layout.index_size}};
  artifact_.allocate_ranges(ranges, cancellation);
  artifact_.resize_sparse(header.total_file_size, nullptr, cancellation);
  auto& file = artifact_.file();
  {
    common::logging::ScopedProfile profile{"compiler.write_header"};
    write_compiled_header(file, header, catalog);
  }
  common::logging::ScopedProfile profile{"compiler.write_index"};
  auto bytes = std::as_bytes(index);
  for (size_t offset = 0; offset < bytes.size();) {
    throw_if_compiled_validation_cancelled(0, cancellation);
    const auto count = std::min(bytes.size() - offset, size_t{16} << 20);
    file.pwrite_all(bytes.data() + offset, count, layout.index_offset + offset);
    offset += count;
  }
}

void CompiledSlotStorage::seal(const FileHeader& header, std::span<const std::byte> catalog,
                               std::span<const ImageEntry> index,
                               common::concurrency::CancellationObservation cancellation,
                               std::function_ref<void()> before_sync,
                               std::function_ref<void()> after_sync) {
  write_metadata(header, catalog, index, cancellation);
  auto& output = artifact_.file();
  before_sync();
  output.sync_data();
  after_sync();
  verify_compiled_metadata(output, header, catalog);
  artifact_.close();
}
}  // namespace mmltk::backend::data::detail
