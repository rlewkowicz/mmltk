#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/pch_linux.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include <cassert>
#include "src/pch_std.h"
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/common/concurrency/worker_pool.h"
#include <mutex>
namespace mmltk::backend::data {
CompiledDataset CompiledDataset::open(const std::filesystem::path& path, const AccessPattern access, const CompiledDatasetOpenOptions& options) {
 auto store = try_open(path, std::numeric_limits<std::size_t>::max(), access, options);
 if (!store) { throw std::system_error{store.error(), "compiled dataset source open failed: " + path.string()}; }
 return std::move(*store);
}
std::expected<CompiledDataset, std::error_code> CompiledDataset::open_source(const std::filesystem::path& path, const std::size_t image_limit, const CompiledDatasetOpenOptions& options) {
 return try_open(path, image_limit, AccessPattern::Random, options);
}
std::expected<CompiledDataset, std::error_code> CompiledDataset::try_open(
 const std::filesystem::path& path, const std::size_t image_limit, const AccessPattern access, const CompiledDatasetOpenOptions& options,const common::io::FileHandle* migration) {
 throw_if_compiled_validation_cancelled(0, options.cancellation);
 CompiledDataset store;
 store.path_=path;
 if (!migration) {
  auto mapping=common::io::MappedFile::try_open_readonly(path.string());
  if (!mapping) return std::unexpected{mapping.error()};
  store.mapping_=std::move(*mapping);
 }
 const auto read=[&](void* target,std::size_t bytes,std::size_t offset) {
  if (migration) migration->pread_all(target,bytes,offset,nullptr,options.cancellation);
  else std::memcpy(target,store.mapping_.data()+offset,bytes);
 };
 if (!migration && tensor::is_coordinator({store.mapping_.data(), store.mapping_.size()})) {
  store.object_ = options.generation ? options.generation->view(path) : tensor::Object::open(path, options.cancellation);
  if (!store.mapping_.matches_file(path)) throw std::runtime_error("tensor coordinator changed while opening");
  store.mapping_ = {};
  const auto& object = *store.object_;
  store.catalog_ = std::make_shared<const catalog::ClassCatalog>(decode_compiled_catalog(std::as_bytes(std::span(object.manifest().catalog))));
  store.header_ = object.header(*store.catalog_);
  if (store.header_.num_images > image_limit) throw std::runtime_error("compiled dataset exceeds the caller image limit");
  store.layout_.image_stride = store.header_.image_stride;
  store.layout_.max_label_bytes = store.header_.max_label_bytes;
  store.image_entries_.resize(store.header_.num_slots);
 } else {
 if (options.generation) throw std::runtime_error("admitted tensor split replaced with a legacy file");
 const auto length=migration?migration->size():store.mapping_.size();
 if (length < sizeof(mmltk::backend::data::FileHeader)) { throw std::runtime_error("compiled dataset is smaller than its header"); }
 read(&store.header_,sizeof(store.header_),0);
 store.layout_ = validate_compiled_file_sections(store.header_,length);
 if (store.header_.num_images > image_limit) throw std::runtime_error("compiled dataset exceeds the caller image limit");
 const int advice = access == AccessPattern::Normal ? MADV_NORMAL : access == AccessPattern::Sequential ? MADV_SEQUENTIAL : MADV_RANDOM;
 if (!migration) store.mapping_.advise_aligned_range(store.layout_.data_offset, store.layout_.index_offset - store.layout_.data_offset, advice);
 store.image_entries_.resize(store.header_.num_slots);
 // Keep even the resident-index copy interruptible at a bounded read boundary.
 for (std::size_t offset = 0; offset < store.layout_.index_size; offset += read_chunk_bytes) {
  throw_if_compiled_validation_cancelled(0, options.cancellation);
  const auto bytes = std::min(read_chunk_bytes, store.layout_.index_size - offset);
  read(reinterpret_cast<std::byte*>(store.image_entries_.data())+offset,bytes,store.layout_.index_offset+offset);
 }
 }
 std::mutex totals_mutex;
 std::atomic_size_t observed{0};
 const auto observe = [&](std::size_t count) noexcept {
  if (!options.progress) return;
  try {
   options.progress(observed.fetch_add(count, std::memory_order_relaxed) + count, store.header_.num_slots);
  } catch (...) {}
 };
 const auto summarize = [&](std::size_t begin, std::size_t end) {
  std::size_t eligible = 0, labels = 0, runs = 0, pending = 0;
  for (auto slot = begin; slot != end; ++slot) {
   throw_if_compiled_validation_cancelled(0, options.cancellation);
   if (store.object_) store.image_entries_[slot] = store.object_->entry(static_cast<std::uint32_t>(slot));
   const auto& entry = store.image_entries_[slot];
   if (entry.eligible()) {
    ++eligible;
    labels += entry.num_instances;
    runs += entry.num_runs;
   }
   if (options.progress && (++pending == 4096U || slot + 1U == end)) {
    observe(pending);
    pending = 0;
   }
  }
  std::scoped_lock lock(totals_mutex);
  store.eligible_count_ += eligible;
  store.label_count_ += labels;
  store.run_count_ += runs;
 };
 observe(0);
 if (options.workers)
  options.workers->parallel_for<std::size_t>(0, store.header_.num_slots, -1, summarize);
 else
  summarize(0, store.header_.num_slots);
 throw_if_compiled_validation_cancelled(0, options.cancellation);
 if (store.object_ && store.eligible_count_ != store.header_.num_images) throw std::runtime_error("tensor eligible population differs");
 if (!store.object_) {
  std::vector<std::byte> owned;
  std::span<const std::byte> catalog_bytes;
  if (migration) {
   owned.resize(store.header_.catalog_bytes);
   if (!owned.empty()) read(owned.data(),owned.size(),sizeof(FileHeader));
   catalog_bytes=owned;
  } else catalog_bytes={reinterpret_cast<const std::byte*>(store.mapping_.data())+sizeof(FileHeader),store.header_.catalog_bytes};
  store.catalog_=std::make_shared<const catalog::ClassCatalog>(compiled_class_catalog(store.header_,catalog_bytes));
 }
 return store;
}
FileHeader read_compiled_header(const std::string& path, std::shared_ptr<const tensor::Object>* selected) {
 const auto file = common::io::FileHandle::open_nonblocking(path);
 std::array<std::uint8_t,8> prefix{};
 file.pread_all(prefix.data(), prefix.size(), 0);
 if (!tensor::is_coordinator(prefix)) {
  if (selected) selected->reset();
  return read_compiled_header(file);
 }
 auto object = tensor::Object::open(path);
 const auto header = object->header(decode_compiled_catalog(std::as_bytes(std::span(object->manifest().catalog))));
 object->snapshot().RequireUnchanged(file.get(),path);
 if (selected) *selected = std::move(object);
 return header;
}
CompiledDatasetInfo inspect_compiled_dataset(const std::filesystem::path& path, std::shared_ptr<const tensor::Object>* generation, common::concurrency::CancellationObservation stop) {
 const auto file = common::io::FileHandle::open_nonblocking(path);
 std::array<std::uint8_t, 8> prefix{};
 file.pread_all(prefix.data(), prefix.size(), 0);
 if (!tensor::is_coordinator(prefix)) return inspect_legacy_dataset(path);
 const auto snapshot = common::io::FileSnapshot::Read(file.get(),path);
 const auto object = generation && *generation && (*generation)->snapshot()==snapshot ? (*generation)->view(path) : tensor::Object::open(path,stop);
 if (object->snapshot()!=snapshot) throw std::runtime_error("tensor generation changed during inspection");
 if (generation) *generation=object;
 const auto catalog = std::make_shared<const catalog::ClassCatalog>(decode_compiled_catalog(std::as_bytes(std::span(object->manifest().catalog))));
 const auto header = object->header(*catalog);
 return {path, header.num_images, header.image_width, header.image_height, header.channels, header.max_instances_per_image, catalog};
}
const std::filesystem::path& CompiledDataset::path() const noexcept { return path_; }
void CompiledDataset::require_matching_path(const std::filesystem::path& selected) const {
 if (!catalog_) throw std::invalid_argument("shared compiled source has not been opened");
 if (!selected.empty() && !(object_ ? object_->matches(selected) : mapping_.matches_file(selected))) throw std::invalid_argument("shared compiled source differs from the requested path");
}
const mmltk::backend::data::FileHeader& CompiledDataset::header() const noexcept { return header_; }
std::span<const std::byte> CompiledDataset::source_metadata_bytes() const noexcept {
 if (!catalog_) return {};
 if (object_) return object_->identity();
 return {reinterpret_cast<const std::byte*>(mapping_.data()), sizeof(FileHeader) + header_.catalog_bytes};
}
std::span<const std::string> CompiledDataset::class_names() const noexcept { return catalog_ ? catalog_->names() : std::span<const std::string>{}; }
std::span<const mmltk::backend::data::ImageEntry> CompiledDataset::image_entries() const noexcept { return image_entries_; }
bool CompiledDataset::masks_available() const {
 // Opening never reads labels just to answer an unused summary.
 // An explicit query still preserves present-empty mask meaning.
 for (const auto slot : eligible_slots())
  for (const auto& label : image_labels(slot))
   if (label.has_mask()) return true;
 return false;
}
const ImageEntry& CompiledDataset::image_entry(std::uint32_t slot) const {
 if (!eligible(slot)) throw std::out_of_range("compiled image slot is not eligible");
 return image_entries_[slot];
}
std::span<const std::byte> CompiledDataset::label_payload(std::uint32_t slot) const {
 const auto& entry = image_entry(slot);
 if (object_) {
  const auto selected = object_->select(slot);
  if (!entry.label_bytes) return {};
  return std::as_bytes(object_->cpu_bytes(selected.location.shard, entry.label_offset, entry.label_bytes));
 }
 const auto offset = layout_.checked_label_offset(entry);
 return {reinterpret_cast<const std::byte*>(mapping_.data() + offset), entry.label_bytes};
}
ImageAnnotations CompiledDataset::annotations(std::uint32_t slot) const { return annotation_view(image_entry(slot), label_payload(slot), catalog_.get()); }
std::span<const PackedInstance> CompiledDataset::image_labels(std::uint32_t slot) const { return annotations(slot).labels; }
std::span<const RLEPair> CompiledDataset::instance_rle(std::uint32_t slot, const PackedInstance& instance) const { return annotations(slot).instance_rle(instance); }
std::size_t CompiledDataset::pixel_offset(std::uint32_t slot) const {
 if (object_) return object_->select(slot).image.offset;
 return layout_.checked_pixel_offset(image_entry(slot));
}
const float* CompiledDataset::image_pixels(std::uint32_t slot) const {
 if (object_) {
  const auto selected = object_->select(slot);
  return reinterpret_cast<const float*>(object_->cpu_bytes(selected.location.shard, selected.image.offset, selected.image.useful).data());
 }
 return reinterpret_cast<const float*>(mapping_.data() + pixel_offset(slot));
}
mmltk::backend::imaging::resample::ImageResizeGeometry CompiledDataset::geometry(const std::uint32_t compiled_index) const {
 const mmltk::backend::data::ImageEntry& entry = image_entry(compiled_index);
 return mmltk::backend::imaging::resample::compute_image_resize_geometry(entry.original_width, entry.original_height, header_.image_width, header_.image_height, header_.resize_mode);
}
std::size_t CompiledDataset::gather_chunks(std::size_t images, std::size_t stride, std::size_t pitch) {
 const auto bytes = mmltk::common::math::checked_multiply(images, mmltk::common::math::checked_add(stride, pitch, "compiled read extent overflow"), "compiled batch extent overflow");
 return bytes / read_chunk_bytes + (bytes % read_chunk_bytes != 0);
}
CompiledDataset::UsedRangeCursor CompiledDataset::used_ranges(std::span<const CompiledImageRead> reads, std::optional<std::size_t> label_pitch, bool advice) const {
 UsedRangeCursor cursor;
 cursor.source_ = this;
 cursor.reads_ = reads;
 cursor.label_pitch_ = label_pitch.value_or(0);
 cursor.section_ = label_pitch ? ReadSection::Labels : ReadSection::Pixels;
 cursor.advice_ = advice;
 cursor.normalize();
 return cursor;
}
void CompiledDataset::UsedRangeCursor::normalize() {
 while (source_) {
  if (image_ == reads_.size()) {
   if (section_ == ReadSection::Pixels) {
    source_ = nullptr;
    return;
   }
   section_ = ReadSection::Pixels;
   image_ = 0;
   offset_ = 0;
   continue;
  }
  const auto& entry = source_->image_entry(reads_[image_].index);
  if (section_ == ReadSection::Labels && entry.label_bytes == 0) {
   if (!source_->object_) (void)source_->layout_.checked_label_offset(entry);
   ++image_;
   continue;
  }
  if (advice_ && offset_ == 0 && image_ != 0 && reads_[image_ - 1].index == reads_[image_].index) {
   ++image_;
   continue;
  }
  return;
 }
}
std::optional<CompiledDataset::UsedRange> CompiledDataset::UsedRangeCursor::next(std::size_t limit) {
 if (!limit || limit > read_chunk_bytes) throw std::invalid_argument("compiled read chunk limit is invalid");
 std::optional<UsedRange> result;
 while (source_) {
  const auto& read = reads_[image_];
  const bool labels = section_ == ReadSection::Labels;
  const auto& entry = source_->image_entry(read.index);
  const auto size = labels ? entry.label_bytes : source_->layout_.image_stride;
  if (labels && size > label_pitch_) throw std::out_of_range("compiled labels exceed destination pitch");
  const auto& object = source_->object_;
  const auto shard = object ? object->select(read.index).location.shard : 0;
  const auto source_offset = (object ? (labels ? entry.label_offset : entry.pixel_offset) :
   (labels ? source_->layout_.checked_label_offset(entry) : source_->layout_.checked_pixel_offset(entry))) + offset_;
  const auto destination_offset = common::math::checked_add(
   labels ? mmltk::common::math::checked_multiply(read.destination_offset / source_->layout_.image_stride, label_pitch_, "compiled label destination overflow") : read.destination_offset, offset_,
   "compiled read destination overflow");
  if (result && (result->section != section_ || result->shard != shard || result->source_offset + result->bytes != source_offset ||
                 (!advice_ && (result->destination_offset > destination_offset || destination_offset - result->destination_offset != result->bytes))))
   break;
  const auto bytes = std::min(size - offset_, limit - (result ? result->bytes : 0U));
  if (result)
   result->bytes += bytes;
  else
   result = UsedRange{section_, source_offset, destination_offset, bytes, shard};
  offset_ += bytes;
  if (offset_ == size) {
   ++image_;
   offset_ = 0;
  }
  normalize();
  if (result->bytes == limit) break;
 }
 return result;
}
void CompiledDataset::prepare_range(const UsedRange& range, bool prefault) const {
 if (object_) {
  const auto bytes = object_->cpu_bytes(range.shard, range.source_offset, range.bytes);
  const auto start = range.source_offset & ~(PAGE_SIZE - 1);
  if (::madvise(const_cast<std::uint8_t*>(bytes.data()) - (range.source_offset - start), range.source_offset - start + range.bytes,
    prefault ? MADV_POPULATE_READ : MADV_WILLNEED)) throw common::io::errno_error("tensor range advice");
  return;
 }
 layout_.check_data_extent(range.source_offset, range.bytes, 1);
 mapping_.advise_aligned_range(range.source_offset, range.bytes, prefault ? MADV_POPULATE_READ : MADV_WILLNEED);
}
void CompiledDataset::gather_range(const UsedRange& range, const ImageDestination destination) const {
 if (!destination.write) throw std::invalid_argument("compiled image destination has no writer");
 if (!object_) layout_.check_data_extent(range.source_offset, range.bytes, 1);
 if (range.destination_offset > destination.capacity || range.bytes > destination.capacity - range.destination_offset) throw std::out_of_range("compiled read exceeds source or destination");
 if (object_) return destination.write(destination.context, range.destination_offset, std::as_bytes(object_->cpu_bytes(range.shard, range.source_offset, range.bytes)));
 destination.write(destination.context, range.destination_offset, {reinterpret_cast<const std::byte*>(mapping_.data() + range.source_offset), range.bytes});
}
bool CompiledDataset::read_images(const std::span<const CompiledImageRead> reads, const std::span<std::byte> destination, const std::atomic<bool>& cancelled, const bool prefault) const {
 return read_images_to(reads,
  ImageDestination{
   destination.data(), destination.size(), [](void* data, std::size_t offset, std::span<const std::byte> bytes) { std::memcpy(static_cast<std::byte*>(data) + offset, bytes.data(), bytes.size()); }
  },
  cancelled, prefault);
}
bool CompiledDataset::read_images_to(const std::span<const CompiledImageRead> reads, const ImageDestination destination, const std::atomic<bool>& cancelled, const bool prefault) const {
 if (!destination.write) throw std::invalid_argument("compiled image destination has no writer");
 const auto stride = static_cast<std::size_t>(header_.image_stride);
 for (const auto& read : reads) {
  if (!eligible(read.index) || read.destination_offset > destination.capacity || stride > destination.capacity - read.destination_offset)
   throw std::out_of_range("compiled image read exceeds source or destination");
 }
 auto advice = used_ranges(reads, {}, true);
 while (const auto range = advice.next()) {
  if (cancelled.load(std::memory_order_acquire)) return false;
  prepare_range(*range, false);
 }
 auto gather = used_ranges(reads);
 while (const auto range = gather.next()) {
  if (cancelled.load(std::memory_order_acquire)) return false;
  if (prefault) prepare_range(*range, true);
  gather_range(*range, destination);
 }
 return !cancelled.load(std::memory_order_acquire);
}
}  // namespace mmltk::backend::data
