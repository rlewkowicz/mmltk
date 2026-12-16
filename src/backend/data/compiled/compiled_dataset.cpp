#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/pch_linux.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <sys/stat.h>
#include <utility>
#include "src/pch_std.h"
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/common/math/checked_arithmetic.h"
#include "src/common/concurrency/worker_pool.h"
#include <mutex>
namespace mmltk::backend::data {
namespace {
namespace fs = std::filesystem;
using common::concurrency::CancellationObservation;
using common::io::FileHandle;
using common::io::FileSnapshot;
std::shared_ptr<const tensor::LiveManifest> probe(const fs::path& path, FileHandle& file, const FileSnapshot& snapshot, CancellationObservation stop) {
 throw_if_compiled_validation_cancelled(0, stop);
 std::array<std::uint8_t, tensor::coordinator_magic.size()> prefix{};
 if (snapshot.bytes < prefix.size()) return {};
 file.pread_all(prefix.data(), prefix.size(), 0, nullptr, stop);
 if (prefix != tensor::coordinator_magic) return {};
 auto live = std::make_shared<const tensor::LiveManifest>(path.parent_path(), std::move(file), stop);
 if (live->snapshot() != snapshot) throw std::runtime_error("tensor coordinator changed during admission");
 return live;
}
fs::path root_key(const fs::path& root) { return fs::canonical(root.empty() ? fs::path{"."} : root); }
}  // namespace
CompiledFile::CompiledFile(const fs::path& path, CancellationObservation stop) : CompiledFile(path, FileHandle::open_nonblocking(path), stop) {}
CompiledFile::CompiledFile(const fs::path& path, FileHandle file, CancellationObservation stop) : path_(path), legacy_(std::move(file)), snapshot_(FileSnapshot::Read(legacy_.get(), path)) {
 if (auto live = probe(path, legacy_, snapshot_, stop)) object_ = tensor::Object::index(std::move(live), path, stop);
}
CompiledFile::CompiledFile(std::shared_ptr<const tensor::Object> object) : object_(std::move(object)) {
 if (!object_) throw std::invalid_argument("missing tensor selection");
 path_ = object_->path();
 snapshot_ = object_->snapshot();
}
std::expected<CompiledFile, std::error_code> CompiledFile::try_open(const fs::path& path, CancellationObservation stop) {
 throw_if_compiled_validation_cancelled(0, stop);
 FileHandle file(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
 if (file.get() < 0) return std::unexpected{std::error_code{errno, std::generic_category()}};
 struct stat status{};
 if (::fstat(file.get(), &status) != 0) return std::unexpected{std::error_code{errno, std::generic_category()}};
 if (!S_ISREG(status.st_mode)) return std::unexpected{std::make_error_code(std::errc::no_such_device)};
 return CompiledFile(path, std::move(file), stop);
}
bool CompiledFile::is_tensor_split(const fs::path& path, FileHandle file) {
 const auto snapshot = FileSnapshot::Read(file.get(), path);
 auto live = probe(path, file, snapshot, {});
 if (!live) return false;
 (void)live->split(path);
 return true;
}
const FileHandle& CompiledFile::file() const noexcept { return object_ ? object_->live()->file() : legacy_; }
void CompiledFile::require_unchanged() const {
 if (object_)
  object_->require_unchanged();
 else
  snapshot_.RequireUnchanged(legacy_.get(), path_);
}
FileHeader CompiledFile::header() const { return object_ ? object_->header() : read_compiled_header(legacy_); }
CompiledDatasetInfo CompiledFile::inspect() const {
 const auto h = header();
 if (object_) return {path_, h, object_->class_catalog()};
 (void)validate_compiled_file_sections(h, snapshot_.bytes);
 auto catalog = std::make_shared<const catalog::ClassCatalog>(read_compiled_catalog(legacy_, h));
 require_unchanged();
 return {path_, h, std::move(catalog)};
}
void CompiledSources::Root::retain(const fs::path& split) {
 // Keep one checked split per parent without collapsing symlinks or "..".
 const auto parent = split.parent_path();
 if (parent == live->path(live->manifest().splits.front().split).parent_path()) return;
 if (std::ranges::none_of(aliases, [&](const auto& alias) { return alias.parent_path() == parent; })) aliases.push_back(split);
}
void CompiledSources::Root::verify_aliases() const {
 for (const auto& alias : aliases) (void)live->split(alias);
}
void CompiledSources::require_unchanged() const {
 for (const auto& [root, entry] : roots_) {
  entry.verify_aliases();
  if (entry.indexed)
   entry.indexed->require_unchanged();
  else
   entry.live->require_unchanged();
 }
}
std::vector<fs::path> CompiledSources::enumerate(const fs::path& root, CancellationObservation stop, std::size_t limit) {
 throw_if_compiled_validation_cancelled(0, stop);
 require_unchanged();
 std::vector<fs::path> paths;
 const auto add = [&](const fs::path& path) {
  if (paths.size() == limit) throw std::runtime_error("compiled artifact split count is outside fixed capacity");
  paths.push_back(path);
 };
 if (fs::exists(root / tensor::coordinator_name)) {
  const auto key = root_key(root);
  auto found = roots_.find(key);
  if (found == roots_.end()) found = roots_.emplace(key, Root{tensor::LiveManifest::open(root, stop), {}}).first;
  const auto& live = *found->second.live;
  for (const auto& split : live.manifest().splits) {
   throw_if_compiled_validation_cancelled(0, stop);
   const auto path = root / live.path(split.split).filename();
   (void)live.split(path);
   add(path);
  }
  found->second.retain(paths.front());
 } else {
  for (const auto& entry : fs::directory_iterator(root)) {
   throw_if_compiled_validation_cancelled(0, stop);
   if (entry.is_regular_file() && entry.path().extension() == ".bin") add(entry.path());
  }
 }
 std::ranges::sort(paths);
 return paths;
}
CompiledFile CompiledSources::select(const fs::path& path, CancellationObservation stop) {
 throw_if_compiled_validation_cancelled(0, stop);
 const auto key = root_key(path.parent_path());
 // A parent alias may have been redirected to another admitted directory.
 // The selected root is checked by promotion or view acquisition below.
 for (const auto& [other, entry] : roots_) {
  entry.verify_aliases();
  if (other != key) entry.live->require_unchanged();
 }
 const auto found = roots_.find(key);
 if (found != roots_.end()) {
  auto& root = found->second;
  // An explicit legacy alias can share the parent directory without
  // replacing any coordinator-owned split. Never let a substituted member
  // fall through to format probing.
  const auto named = [&](const auto& split) { return root.live->path(split.split).filename() == path.filename(); };
  if (std::ranges::none_of(root.live->manifest().splits, named)) {
   CompiledFile alias(path, stop);
   root.live->require_unchanged();
   if (alias.object()) throw std::runtime_error("compiled split differs from the admitted coordinator");
   return alias;
  }
  auto selected = root.indexed ? root.indexed->view(path) : tensor::Object::index(root.live, path, stop);
  root.retain(selected->path());
  if (!root.indexed) root.indexed = selected;
  return CompiledFile(std::move(selected));
 }
 CompiledFile input(path, stop);
 if (const auto& object = input.object()) roots_.emplace(key, Root{object->live(), object});
 return input;
}
FileHeader read_compiled_header(const std::string& path) { return CompiledFile(path).header(); }
CompiledDatasetInfo inspect_compiled_dataset(const fs::path& path) { return CompiledFile(path).inspect(); }
CompiledDataset CompiledDataset::open(const fs::path& path, AccessPattern access, const CompiledDatasetOpenOptions& options) {
 auto input = CompiledFile::try_open(path, options.cancellation);
 if (!input) throw std::system_error(input.error(), "compiled dataset source open failed: " + path.string());
 return open(std::move(*input), access, options);
}
CompiledDataset CompiledDataset::open(CompiledFile input, AccessPattern access, const CompiledDatasetOpenOptions& options) {
 auto store = try_open(input, std::numeric_limits<std::size_t>::max(), access, options);
 if (!store) throw std::system_error(store.error(), "compiled dataset source open failed: " + input.path().string());
 return std::move(*store);
}
std::expected<CompiledDataset, std::error_code> CompiledDataset::open_source(const fs::path& path, std::size_t image_limit, const CompiledDatasetOpenOptions& options) {
 auto input = CompiledFile::try_open(path, options.cancellation);
 if (!input) return std::unexpected{input.error()};
 return try_open(*input, image_limit, AccessPattern::Random, options);
}
std::expected<CompiledDataset, std::error_code> CompiledDataset::try_open(CompiledFile& input, std::size_t image_limit, AccessPattern access, const CompiledDatasetOpenOptions& options) {
 throw_if_compiled_validation_cancelled(0, options.cancellation);
 CompiledDataset store;
 store.object_ = std::move(input.object_);
 if (!store.object_) {
  auto mapping = common::io::MappedFile::try_map_readonly(std::move(input.legacy_));
  if (!mapping) return std::unexpected{mapping.error()};
  store.mapping_ = std::move(*mapping);
 }
 store.path_ = std::move(input.path_);
 store.load_index(image_limit, access, options);
 return store;
}
const FileHandle& CompiledDataset::file() const noexcept { return object_ ? object_->live()->file() : mapping_.file(); }
void CompiledDataset::load_index(std::size_t image_limit, AccessPattern access, const CompiledDatasetOpenOptions& options, const FileHandle* migration) {
 throw_if_compiled_validation_cancelled(0, options.cancellation);
 const auto read = [&](void* target, std::size_t bytes, std::size_t offset) {
  if (migration)
   migration->pread_all(target, bytes, offset, nullptr, options.cancellation);
  else
   std::memcpy(target, mapping_.data() + offset, bytes);
 };
 if (object_) {
  catalog_ = object_->class_catalog();
  header_ = object_->header();
  layout_.image_stride = header_.image_stride;
  layout_.max_label_bytes = header_.max_label_bytes;
 } else {
  const auto length = migration ? migration->size() : mapping_.size();
  if (length < sizeof(FileHeader)) throw std::runtime_error("compiled dataset is smaller than its header");
  read(&header_, sizeof(header_), 0);
  layout_ = validate_compiled_file_sections(header_, length);
 }
 if (header_.num_images > image_limit) throw std::runtime_error("compiled dataset exceeds the caller image limit");
 image_entries_.resize(header_.num_slots);
 if (!object_) {
  const int advice = access == AccessPattern::Normal ? MADV_NORMAL : access == AccessPattern::Sequential ? MADV_SEQUENTIAL : MADV_RANDOM;
  if (!migration) mapping_.advise_aligned_range(layout_.data_offset, layout_.index_offset - layout_.data_offset, advice);
  // Keep even the resident-index copy interruptible at a bounded read boundary.
  for (std::size_t offset = 0; offset < layout_.index_size; offset += read_chunk_bytes) {
   throw_if_compiled_validation_cancelled(0, options.cancellation);
   const auto bytes = std::min(read_chunk_bytes, layout_.index_size - offset);
   read(reinterpret_cast<std::byte*>(image_entries_.data()) + offset, bytes, layout_.index_offset + offset);
  }
 }
 std::mutex totals_mutex;
 std::atomic_size_t observed{0};
 const auto observe = [&](std::size_t count) noexcept {
  if (!options.progress) return;
  try {
   options.progress(observed.fetch_add(count, std::memory_order_relaxed) + count, header_.num_slots);
  } catch (...) {}
 };
 const auto summarize = [&](std::size_t begin, std::size_t end) {
  std::size_t eligible = 0, labels = 0, runs = 0, pending = 0;
  for (auto slot = begin; slot != end; ++slot) {
   throw_if_compiled_validation_cancelled(0, options.cancellation);
   if (object_) image_entries_[slot] = object_->entry(static_cast<std::uint32_t>(slot));
   const auto& entry = image_entries_[slot];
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
  eligible_count_ += eligible;
  label_count_ += labels;
  run_count_ += runs;
 };
 observe(0);
 if (options.workers)
  options.workers->parallel_for<std::size_t>(0, header_.num_slots, -1, summarize);
 else
  summarize(0, header_.num_slots);
 throw_if_compiled_validation_cancelled(0, options.cancellation);
 if (object_ && eligible_count_ != header_.num_images) throw std::runtime_error("tensor eligible population differs");
 if (!object_) {
  std::vector<std::byte> owned;
  std::span<const std::byte> catalog_bytes;
  if (migration) {
   owned.resize(header_.catalog_bytes);
   if (!owned.empty()) read(owned.data(), owned.size(), sizeof(FileHeader));
   catalog_bytes = owned;
  } else
   catalog_bytes = {reinterpret_cast<const std::byte*>(mapping_.data()) + sizeof(FileHeader), header_.catalog_bytes};
  catalog_ = std::make_shared<const catalog::ClassCatalog>(compiled_class_catalog(header_, catalog_bytes));
 }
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
  for (const auto row = annotations(slot); const auto& label : row.labels)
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
bool CompiledDataset::raw() const noexcept { return object_ && object_->manifest().control.backend == CompileBackend::RawRegion; }
std::span<const float> CompiledDataset::cpu_pixels(std::uint32_t slot, std::vector<float>& scratch, std::stop_token stop) const {
 if (stop.stop_requested()) return {};
 const auto count = header_.image_stride / sizeof(float);
 if (!raw()) return {image_pixels(slot), count};
 const auto image = object_->select(slot).image;
 if (image.useful != count * sizeof(float)) throw std::runtime_error("raw pixel extent differs from shape");
 const auto& file = object_->shard(image.shard).file;
 file.require_unchanged();
 scratch.resize(count);
 struct Demand {
  std::stop_token stop;
  mutable bool observed{};
  bool cancelled() const noexcept { return observed = stop.stop_requested(); }
 } demand{stop};
 try {
  file.read(image.offset, {reinterpret_cast<std::uint8_t*>(scratch.data()), image.useful}, common::concurrency::CancellationObservation::Borrow(demand));
 } catch (const std::runtime_error&) {
  if (demand.observed) return {};
  throw;
 }
 file.require_unchanged();
 return scratch;
}
ImageAnnotations CompiledDataset::annotations(std::uint32_t slot) const {
 const auto& entry = image_entry(slot);
 if (!raw() || !entry.label_bytes) return annotation_view(entry, label_payload(slot), catalog_.get());
 const auto selected = object_->select(slot);
 const auto& file = object_->shard(selected.targets.shard).file;
 auto bytes = std::make_shared<std::vector<std::uint8_t>>(entry.label_bytes);
 file.require_unchanged();
 file.read(entry.label_offset, *bytes);
 file.require_unchanged();
 auto result = annotation_view(entry, std::as_bytes(std::span(*bytes)), catalog_.get());
 result.custody = std::move(bytes);
 return result;
}
// Span-only APIs require a durable file mapping. Raw callers keep the row owner.
std::span<const PackedInstance> CompiledDataset::image_labels(std::uint32_t slot) const { return annotation_view(image_entry(slot), label_payload(slot), catalog_.get()).labels; }
std::span<const RLEPair> CompiledDataset::instance_rle(std::uint32_t slot, const PackedInstance& instance) const {
 return annotation_view(image_entry(slot), label_payload(slot), catalog_.get()).instance_rle(instance);
}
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
  const auto source_offset =
   (object ? (labels ? entry.label_offset : entry.pixel_offset) : (labels ? source_->layout_.checked_label_offset(entry) : source_->layout_.checked_pixel_offset(entry))) + offset_;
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
 if (raw()) return;
 if (object_) {
  const auto bytes = object_->cpu_bytes(range.shard, range.source_offset, range.bytes);
  const auto start = range.source_offset & ~(PAGE_SIZE - 1);
  if (::madvise(const_cast<std::uint8_t*>(bytes.data()) - (range.source_offset - start), range.source_offset - start + range.bytes, prefault ? MADV_POPULATE_READ : MADV_WILLNEED))
   throw common::io::errno_error("tensor range advice");
  return;
 }
 layout_.check_data_extent(range.source_offset, range.bytes, 1);
 mapping_.advise_aligned_range(range.source_offset, range.bytes, prefault ? MADV_POPULATE_READ : MADV_WILLNEED);
}
void CompiledDataset::gather_range(const UsedRange& range, const ImageDestination destination) const {
 if (!destination.write) throw std::invalid_argument("compiled image destination has no writer");
 if (!object_) layout_.check_data_extent(range.source_offset, range.bytes, 1);
 if (range.destination_offset > destination.capacity || range.bytes > destination.capacity - range.destination_offset) throw std::out_of_range("compiled read exceeds source or destination");
 if (raw()) {
  const auto& file = object_->shard(range.shard).file;
  file.require_unchanged();
  std::array<std::uint8_t, 65536> chunk;
  for (std::size_t offset = 0; offset < range.bytes;) {
   auto part = std::span(chunk).first(std::min(chunk.size(), range.bytes - offset));
   file.read(range.source_offset + offset, part);
   destination.write(destination.context, range.destination_offset + offset, std::as_bytes(part));
   offset += part.size();
  }
  file.require_unchanged();
  return;
 }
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
