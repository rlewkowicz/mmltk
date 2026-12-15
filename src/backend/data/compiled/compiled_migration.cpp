#include "src/backend/data/compiled/compiled_migration.h"
#include <algorithm>
#include "src/backend/data/detail/compiled_slot_storage.h"
#include "src/backend/data/detail/file_work_queue.h"
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <limits>
#include <optional>
#include <utility>
#include <span>
#include <set>
#include <stdexcept>
#include <system_error>
#include <string>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include "src/backend/data/compiled/compiled_dataset.h"
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/backend/data/detail/storage_reservation.h"
#include "src/common/io/path_publication.h"
namespace mmltk::backend::data {
namespace {
using namespace tensor;
using common::io::FileHandle;
using common::io::FileSnapshot;
using common::io::sha256_bytes;
using common::math::checked_add;
using common::math::checked_cast;
using common::math::checked_multiply;
namespace fs = std::filesystem;
using Cancellation = common::concurrency::CancellationObservation;
}  // namespace
struct detail::MigrationInput final {
 Split split;
 FileSnapshot snapshot;
 FileHandle file;
 CompiledDataset dataset;
 std::span<const TensorPixelSource> pixels;
 MigrationInput(const CompiledSplitSource& source,Cancellation stop,const std::shared_ptr<const Object>& previous)
  : split(split_id(source.split)),file(FileHandle::open_nonblocking(source.path)),pixels(source.pixels) {
  snapshot=FileSnapshot::Read(file.get(),source.path);
  if (source.sealed && (FileSnapshot::ReadSymbolicLink(source.path) || *source.sealed!=snapshot))
   throw std::runtime_error("sealed tensor journal changed before migration");
  if (!pixels.empty() && !source.sealed) throw std::logic_error("missing sealed tensor journal identity");
  const CompiledDatasetOpenOptions options{.cancellation=stop,.generation=previous};
  auto opened=CompiledDataset::try_open(source.path,std::numeric_limits<std::size_t>::max(),CompiledDataset::AccessPattern::Sequential,options,previous?nullptr:&file);
  if (!opened) throw std::system_error(opened.error(),"open migration source");
  dataset=std::move(*opened);
  check();
 }
 std::size_t label_offset(std::uint32_t slot) const { return dataset.layout_.checked_label_offset(dataset.image_entry(slot)); }
 void read_labels(std::uint32_t slot,std::span<std::byte> buffer,Cancellation stop) const {
  const auto offset=label_offset(slot);
  if (buffer.size()!=dataset.image_entry(slot).label_bytes) throw std::logic_error("migration annotation extent differs");
  for (std::size_t i=0;i<buffer.size();) {
   const auto bytes=std::min(CompiledDataset::read_chunk_bytes,buffer.size()-i);
   file.pread_all(buffer.data()+i,bytes,offset+i,nullptr,stop);
   i+=bytes;
  }
 }
 ImageAnnotations annotations(std::uint32_t slot,std::span<const std::byte> buffer) const {
  return annotation_view(dataset.image_entry(slot),buffer,dataset.class_catalog().get());
 }
 void check() const {
  snapshot.RequireUnchanged(file.get(),dataset.path());
  if (!pixels.empty()) {
   struct stat status{};
   if (::fstat(file.get(),&status) || status.st_nlink!=1 || !common::io::same_staged_node(file.get(),AT_FDCWD,dataset.path().c_str()))
    throw std::runtime_error("sealed journal lost its unique name");
  }
  if (dataset.object()) dataset.object()->require_unchanged();
 }
};
namespace {
using Input=detail::MigrationInput;
struct Plan final {
 Manifest manifest;
 std::vector<ShardIndex> indexes;
 std::vector<Input> inputs;
 std::vector<Destination> destinations;
 Bytes semantics;
 TensorPublication publication;
};
void cancel(Cancellation stop) { throw_if_compiled_validation_cancelled(0, stop); }
void add_input(Plan& plan, const CompiledSplitSource& source, Cancellation stop, std::shared_ptr<const Object> previous = {}) {
 Input input(source,stop,previous);
 const auto split=input.split;
 if (std::ranges::any_of(plan.inputs,[&](const Input& existing){return existing.split==split || (!previous && existing.snapshot==input.snapshot);}))
  throw std::runtime_error("duplicate migration split or input identity");
 const auto& dataset=input.dataset;
 if (previous && (!dataset.object() || dataset.object()->split() != split)) throw std::runtime_error("previous split generation differs");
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
 } else if (c.width != header.image_width || c.height != header.image_height || c.resize != static_cast<std::uint8_t>(header.resize_mode) ||
            !plan.inputs.front().dataset.class_catalog()->ordered_equal(*dataset.class_catalog())) throw std::runtime_error("tensor source catalog or geometry differs");
 if (dataset.eligible_count() != header.num_images) throw std::runtime_error("source eligible population differs");
 input.check();
 if (!source.pixels.empty() && source.pixels.size()!=dataset.slot_count()) throw std::logic_error("tensor source membership changed");
 plan.inputs.push_back(std::move(input));
}
void prepare(Plan& plan, const CompileOutputOptions& options, Cancellation stop) {
 auto& manifest = plan.manifest;
 auto& c = manifest.control;
 c.backend = options.backend;
 const auto count = plan.destinations.size();
 plan.indexes.resize(count);
 manifest.members.resize(count);
 std::vector<std::uint64_t> useful(count), charged(count);
 const auto stride = plan.inputs.front().dataset.header().image_stride;
 for (std::size_t i = 0; i < count; ++i) {
  auto& h = plan.indexes[i].header;
  const auto& destination = plan.destinations[i];
  h.alignment = destination.alignment;
  h.directory_offset = h.alignment;
  h.object = c.object;
  h.shard = new_uuid();
  h.flags = c.resize;
  h.generation = c.generation;
  auto& m = manifest.members[i];
  m.shard = h.shard;
  m.filesystem = destination.filesystem;
  m.alignment = h.alignment;
  m.base = destination.base;
  manifest.paths.push_back(member_path(destination, h.shard));
  charged[i] = compiled_align_up(manifest.catalog.size(), h.alignment) + compiled_align_up(plan.semantics.size(), h.alignment) + 2ULL * h.alignment;
 }
 for (const auto& input : plan.inputs) {
  const auto& dataset = input.dataset;
  const auto& header = dataset.header();
  auto& split = manifest.splits.emplace_back(Membership{input.split, 0, header.num_slots, header.num_images, 0, 0, manifest.locations.size()});
  plan.publication.images += header.num_images;
  plan.publication.slots = extent_end(plan.publication.slots, header.num_slots, UINT32_MAX);
  auto& split_bytes = plan.publication.split_bytes.emplace_back(0);
  std::vector<std::pair<std::uint64_t,std::uint64_t>> regions;
  std::vector<std::byte> labels;
  for (std::uint32_t slot = 0; slot < header.num_slots; ++slot) {
   throw_if_compiled_validation_cancelled(slot, stop);
   const auto& entry = dataset.image_entries()[slot];
   if (entry.status != ImageStatus::Inactive && !entry.eligible()) throw std::runtime_error("unknown format-12 slot status");
   if (entry.has_source_image_id > 1 || entry.source > AnnotationSource::CoconutObjects365V2 ||
       (!entry.has_source_image_id && (entry.source_image_id || entry.source != AnnotationSource::Generic)) ||
       std::ranges::any_of(entry._reserved, [](auto byte){return byte!=0;}))
    throw std::runtime_error("invalid compiled source identity");
   if (!entry.eligible() && (entry.label_bytes || entry.num_instances || entry.num_runs)) throw std::runtime_error("inactive source contains unresolved annotations");
   if (entry.eligible()) {
    CompiledRecordChecks::metadata(entry, header, slot);
    (void)dataset.pixel_offset(slot);
    if (!dataset.object()) {
     (void)input.label_offset(slot);
     regions.emplace_back(entry.pixel_offset+0U,entry.pixel_offset+stride);
     if (entry.label_bytes) regions.emplace_back(entry.label_offset+0U, entry.label_offset+entry.label_bytes);
    }
    split.max_instances = std::max<std::uint32_t>(split.max_instances, static_cast<std::uint32_t>(entry.num_instances));
    split.max_labels = std::max<std::uint32_t>(split.max_labels, static_cast<std::uint32_t>(entry.label_bytes));
   }
   const auto numeric = width<NumericIdentity>() + entry.label_bytes;
   const auto payload = entry.eligible() ? stride + numeric : 0;
   std::size_t selected = count;
   std::uint64_t addition{};
   for (std::size_t i = 0; i < count; ++i) {
    const auto& volume = plan.destinations[i];
    const auto n = plan.indexes[i].samples.size();
    const auto growth = [&](std::size_t pitch, std::size_t base = 0) {
     return compiled_align_up((n + 1) * pitch + base, volume.alignment) - (n ? compiled_align_up(n * pitch + base, volume.alignment) : 0);
    };
    const auto overhead = growth(width<Sample>()) + growth(width<SourceRecord>()) + growth(width<Target>()) + growth(2 * width<Digest>(), width<Digest>());
    const auto cost = overhead + (entry.eligible() ? compiled_align_up(stride, volume.alignment) + compiled_align_up(numeric, volume.alignment) : 0);
    if (charged[i] > volume.available || cost > volume.available - charged[i]) continue;
    if (selected == count || useful[i] < useful[selected] || (useful[i] == useful[selected] && charged[i] < charged[selected])) {
     selected = i;
     addition = cost;
    }
   }
   if (selected == count) throw detail::InsufficientStorage("insufficient disjoint tensor shard capacity");
   auto& index = plan.indexes[selected];
   charged[selected] += addition;
   useful[selected] += payload;
   split_bytes += addition;
   const auto status = static_cast<std::uint16_t>(entry.status);
   manifest.locations.push_back({slot, static_cast<std::uint32_t>(selected), input.split, status, index.samples.size()});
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
   record.source = {entry.source_image_id, entry.num_runs, 0, entry.num_instances, entry.source, entry.has_source_image_id, entry.label_bytes};
   const auto name = std::format("{}/{}", split_name(input.split), entry.has_source_image_id ? std::uint64_t(entry.source_image_id) : std::uint64_t(slot));
   if (name.size() > record.name.size()) throw std::logic_error("tensor source name overflow");
   std::ranges::copy(name, record.name.begin());
   sample.source_string_bytes = static_cast<std::uint32_t>(name.size());
   index.targets.emplace_back();
   // A joint header is present only for nonempty joint payloads. Derive
   // its count from the recorded byte length without touching the runs.
   if (entry.label_bytes > annotation_layout(entry.num_instances, entry.num_runs).used_bytes) {
    if (dataset.object()) record.source.joints=dataset.object()->select(slot).numeric.source.joints;
    else {
     labels.resize(entry.label_bytes);
     input.read_labels(slot,labels,stop);
     record.source.joints=checked_cast<std::uint32_t>(input.annotations(slot,labels).joints.size(),"tensor joint count exceeds format");
    }
   }
  }
  std::ranges::sort(regions);
  for (std::size_t n=1;n<regions.size();++n)
   if (regions[n].first<regions[n-1].second) throw std::runtime_error("overlapping legacy image or annotation extent");
 }
 for (std::size_t i = 0; i < count; ++i) {
  auto& index = plan.indexes[i];
  index.layout(manifest.catalog.size(), plan.semantics.size(), stride);
  manifest.members[i].bytes = index.header.object_bytes;
  if (index.header.object_bytes > plan.destinations[i].available) throw detail::InsufficientStorage("insufficient tensor metadata or payload space");
 }
 const auto provisional = manifest.encode();
 manifest.verify_rows(plan.indexes,stop);
 std::size_t metadata = provisional.size();
 for (const auto& index : plan.indexes) metadata = extent_end(metadata, index.section(Kind::Images).offset, COMPILED_METADATA_CAPACITY);
 if (c.object_bytes > options.byte_budget) throw detail::InsufficientStorage("complete tensor object exceeds configured byte budget");
 plan.publication.bytes = c.object_bytes;
 plan.publication.generation = c.generation;
}
void verify_copy(const BlockTarget& file, std::uint64_t offset, const Digest& expected, std::uint64_t bytes, std::span<std::uint8_t> scratch, Cancellation stop) {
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
 if (digest.Finish() != expected) throw std::runtime_error("tensor readback differs from the source");
}
// Keep a single supplied arena lease from encoded input through the
// physical output completion. One bounded wave can shrink to a single
// exceptional image without waiting on credits held by its other rows.
struct RowWork {
 std::size_t row{};
 const Input* input{};
 const detail::TensorPixelSource* source{};
 Selection selected{};
 detail::CompilePixelWorkspacePlan pixel;
 detail::CompileResources demand{};
 detail::CompileAllowance allowance;
 detail::CompileExecution::Completion completion;
 std::span<std::uint8_t> image,columns,encoded;
 std::span<std::byte> scratch,labels;
 RowWork(std::size_t ordinal,const Input& owner,Selection selection)
  : row(ordinal),input(&owner),source(&owner.pixels[selection.sample.sample_id]),selected(selection),
    pixel(detail::compile_pixel_workspace_plan(source->header,source->policy)),demand(pixel.resources()) {
  if (!source->encoded_bytes || FileSnapshot::Read(source->path).bytes!=source->encoded_bytes || pixel.destination().capacity_bytes!=selected.image.useful)
   throw std::logic_error("invalid tensor pixel source geometry");
  demand.descriptors=1;
  demand.bytes=checked_add(demand.bytes,compiled_align_up(selected.numeric.source.label_bytes,64),"annotation workspace overflow");
  demand.bytes=checked_add(demand.bytes,compiled_align_up(source->encoded_bytes,64),"encoded workspace overflow");
  demand.bytes=checked_add(demand.bytes,selected.image.padded,"pixel workspace overflow");
  demand.bytes=checked_add(demand.bytes,selected.targets.padded,"numeric workspace overflow");
 }
 void read(Cancellation stop) {
  auto file=FileHandle::open_nonblocking(source->path);
  const auto snapshot=FileSnapshot::Read(file.get(),source->path);
  if (snapshot.bytes!=source->encoded_bytes) throw std::runtime_error("admitted image length changed");
  auto arena=allowance.workspace();
  auto bytes=std::span(reinterpret_cast<std::uint8_t*>(arena.data()),arena.size());
  image=bytes.first(selected.image.padded);
  columns=bytes.subspan(image.size(),selected.targets.padded);
  labels=arena.subspan(image.size()+columns.size(),selected.numeric.source.label_bytes);
  input->read_labels(static_cast<std::uint32_t>(selected.sample.sample_id),labels,stop);
  const auto offset=image.size()+columns.size()+compiled_align_up(labels.size(),64);
  encoded=bytes.subspan(offset,source->encoded_bytes);
  scratch=arena.subspan(offset+compiled_align_up(encoded.size(),64),pixel.bytes());
  file.pread_all(encoded.data(),encoded.size(),0,nullptr,stop);
  snapshot.RequireUnchanged(file.get(),source->path);
 }
 void render(detail::CompilePixelWorkspace& lane,ShardIndex& index,const detail::TensorWorkers& workers,Cancellation stop) {
  cancel(stop);
  if (sha256_bytes(encoded)!=source->digest) throw std::runtime_error("admitted image changed before tensor materialization");
  const auto slot=checked_cast<std::uint32_t>(selected.sample.sample_id,"tensor slot overflow");
  if (workers.task) workers.task(slot,false);
  const auto& dataset=input->dataset;
  const auto annotations=input->annotations(slot,labels);
  (void)admit_compiled_annotations(dataset.image_entry(slot),annotations,dataset.header(),slot,stop);
  encode_targets(selected.numeric,annotations,index.header.alignment,columns);
  detail::CompilePixelObserver observer;
  std::exception_ptr observer_error;
  if (workers.observe) observer=[&](const auto& value) {
   try { workers.observe(slot,selected,value); } catch (...) { observer_error=std::current_exception(); }
  };
  auto* row_data=reinterpret_cast<float*>(image.data());
  lane.write(pixel,encoded,source->header,scratch,{row_data,pixel.destination()},+[]{},observer);
  if (observer_error) std::rethrow_exception(observer_error);
  if (!std::ranges::all_of(std::span(row_data,selected.image.useful/sizeof(float)),[](float x){return std::isfinite(x);}))
   throw std::runtime_error("nonfinite tensor pixel");
  std::ranges::fill(image.subspan(selected.image.useful),0);
  index.checksums[2*row]=sha256_bytes(image);
  index.checksums[2*row+1]=sha256_bytes(columns);
  if (workers.task) workers.task(slot,true);
 }
};
void materialize(Plan& plan,ShardIndex& index,BlockTarget& file,detail::TensorWorkers& workers,Cancellation stop) {
 auto& execution=workers.execution;
 auto pixels=execution.open_class(detail::CompileWorkClass::Pixels);
 std::vector<detail::CompilePixelWorkspace> lanes(execution.workers());
 std::vector<RowWork> wave;
 wave.reserve(lanes.size());
 const auto drain=[&](std::exception_ptr failure={}) {
  for (auto& row:wave) {
   try { row.completion.wait(); } catch (...) { if (!failure) failure=std::current_exception(); }
   row.completion={};
  }
  if (failure) std::rethrow_exception(failure);
 };
 for (std::size_t i=0;i<index.samples.size();) {
  wave.clear();
  while (i<index.samples.size() && wave.size()<lanes.size()) {
   cancel(stop);
   const auto& sample=index.samples[i];
   const auto input=std::ranges::find(plan.inputs,sample.split,&Input::split);
   if (input==plan.inputs.end()) throw std::logic_error("missing input for tensor row");
   if (!sample.status || input->pixels.empty()) { ++i; continue; }
   const auto& manifest=plan.manifest;
   auto& row=wave.emplace_back(i,*input,index.select(manifest.locations.at(manifest.membership(sample.split).first+sample.sample_id),manifest.control));
   if (wave.size()==1) row.allowance=execution.reserve(row.demand);
   else if (auto allowance=execution.try_reserve(row.demand)) row.allowance=std::move(*allowance);
   else { wave.pop_back(); break; }
   ++i;
  }
  try {
   for (auto& row:wave) row.completion=workers.files.submit({.work=[&row,stop]{row.read(stop);},.bytes=row.source->encoded_bytes});
   drain();
   for (auto& row:wave) row.completion=execution.submit({.kind=detail::CompileTaskKind::Pixels,.resources=row.demand,
    .work=[&row,&lanes,&index,&workers,stop](std::size_t lane,const auto&){row.render(lanes.at(lane),index,workers,stop);},
    .allowance=row.allowance,.finite_consumer=true,.retain_workspace=false});
   drain();
   for (auto& row:wave) row.completion=workers.files.submit({.work=[&file,&row,stop]{
    file.write(row.selected.image.offset,row.image,stop);
    file.write(row.selected.targets.offset,row.columns,stop);
   },.bytes=row.image.size()+row.columns.size()});
   drain();
   if (workers.completed) for (std::size_t n=0;n<wave.size();++n) workers.completed();
  } catch (...) { drain(std::current_exception()); }
 }
}
void write_shard(Plan& plan, std::uint32_t number, Cancellation stop, const MigrationProgress& progress, std::uint64_t& copied, std::uint64_t& completed, BlockTarget& file, detail::TensorWorkers* workers) {
 auto& manifest = plan.manifest;
 auto& index = plan.indexes.at(number);
 const auto& h = index.header;
 auto& member = manifest.members[number];
 auto& destination = plan.destinations[number];
 if (workers) materialize(plan,index,file,*workers,stop);
 const auto copy_done=[&] {
  ++copied;
  if (progress.copied) progress.copied(copied,plan.publication.slots);
  cancel(stop);
 };
 constexpr std::size_t window=65536;
 detail::CompileAllowance verification;
 Bytes storage;
 if (workers) verification=workers->execution.reserve({.bytes=window+h.alignment,.supplied_workspace=true,.completion_workspace=true,.workspace_class=detail::CompileWorkClass::Output});
 else storage.resize(window+h.alignment);
 auto work=workers ? std::span(reinterpret_cast<std::uint8_t*>(verification.workspace().data()),window+h.alignment) : std::span(storage);
 auto scratch=work.first(window), padding=work.subspan(window);
 std::ranges::fill(padding,0);
 std::vector<std::byte> labels;
 Bytes columns;
 for (std::size_t row = 0; row < index.samples.size(); ++row) {
  cancel(stop);
  const auto& sample = index.samples[row];
  if (sample.status) {
   const auto input = std::ranges::find(plan.inputs, sample.split, &Input::split);
   if (input == plan.inputs.end()) throw std::logic_error("missing planned tensor source");
   if (!input->pixels.empty()) {
    if (!workers) throw std::logic_error("missing tensor compiler workers");
    copy_done();
    continue;
   }
   const auto& source = input->dataset;
   const auto slot = checked_cast<std::uint32_t>(sample.sample_id, "tensor slot overflow");
   const auto selected = index.select(manifest.locations.at(manifest.membership(sample.split).first + slot), manifest.control);
   if (const auto& previous=source.object()) {
    // Replacing only one logical split retains the others by verified
    // bounded offline copy, including when the old member is a raw region.
    const auto prior=previous->select(slot);
    const auto& origin=previous->shard(prior.location.shard).file;
    auto& buffer=scratch;
    const auto copy=[&](const Extent& input,const Extent& output) {
     if (input.useful!=output.useful) throw std::runtime_error("tensor replacement shape changed");
     common::io::Sha256Hasher original,replacement;
     for (std::size_t offset=0;offset<input.padded;) {
      const auto count=std::min<std::uint64_t>(input.padded-offset,buffer.size());
      const auto bytes=std::span(buffer).first(count);
      origin.read(input.offset+offset,bytes,stop);
      original.Update(bytes);
      if (offset<input.useful) {
       const auto useful=bytes.first(std::min<std::uint64_t>(input.useful-offset,count));
       file.write(output.offset+offset,useful,stop);
       replacement.Update(useful);
      }
      offset+=count;
     }
     if (original.Finish()!=input.digest) throw std::runtime_error("previous tensor payload is corrupt");
     const auto tail=std::span(padding).first(output.padded-output.useful);
     if (!tail.empty()) file.write(output.offset+output.useful,tail,stop);
     replacement.Update(tail);
     return replacement.Finish();
    };
    index.checksums[2*row]=copy(prior.image,selected.image);
    index.checksums[2*row+1]=copy(prior.targets,selected.targets);
   } else {
   const auto& entry = source.image_entry(slot);
   labels.resize(entry.label_bytes);
   input->read_labels(slot,labels,stop);
   const auto annotations=input->annotations(slot,labels);
   (void)admit_compiled_annotations(entry,annotations,source.header(),slot,stop);
   columns.resize(selected.targets.padded);
   encode_targets(selected.numeric,annotations,h.alignment,columns);
   common::io::Sha256Hasher hash;
   const auto first=source.pixel_offset(slot);
   for (std::size_t offset=0;offset<sample.image_useful_bytes;) {
    cancel(stop);
    const auto bytes=scratch.first(std::min<std::size_t>(scratch.size(),sample.image_useful_bytes-offset));
    input->file.pread_all(bytes.data(),bytes.size(),first+offset,nullptr,stop);
    for (std::size_t i=0;i<bytes.size();i+=sizeof(float)) {
     float value;
     std::memcpy(&value,bytes.data()+i,sizeof(value));
     if (!std::isfinite(value)) throw std::runtime_error("nonfinite compiled source pixel");
    }
    hash.Update(bytes);
    file.write(selected.image.offset+offset,bytes,stop);
    offset+=bytes.size();
   }
   const auto tail=padding.first(sample.image_padded_bytes-sample.image_useful_bytes);
   hash.Update(tail);
   index.checksums[2*row]=hash.Finish();
   index.checksums[2*row+1]=sha256_bytes(columns);
   if (!tail.empty()) file.write(selected.image.offset+sample.image_useful_bytes,tail,stop);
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
 const auto verify=[&] {
 verify_copy(file, 0, sha256_bytes(metadata), metadata.size(), scratch, stop);
 verify_copy(file, semantics.offset, index.checksums.back(), table.size(), scratch, stop);
 for (std::size_t row = 0; row < index.samples.size(); ++row) {
  const auto& sample = index.samples[row];
  if (sample.status) {
  const auto& target = index.targets[row];
  verify_copy(file, sample.image_offset, index.checksums[2 * row], sample.image_padded_bytes, scratch, stop);
  verify_copy(file, target.offset, index.checksums[2 * row + 1], target.padded_bytes, scratch, stop);
  }
  ++completed;
  if (progress.verified) progress.verified(completed,plan.publication.slots);
  cancel(stop);
 }
 };
 if (workers) workers->files.submit({.work=verify,.bytes=member.bytes}).wait();
 else verify();
 cancel(stop);
 file.commit(destination, member);
 const auto reopened = BlockTarget::open(file.path(), manifest.control.backend, h.object, h.generation, member);
 (void)ShardIndex::read(reopened, manifest.control, manifest.catalog, stop);
}
void sync_ancestry(fs::path path) {
 for (path=fs::canonical(path);;path=path.parent_path()) {
  FileHandle directory(::open(path.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC));
  if (directory.get()<0 || ::fsync(directory.get())) throw common::io::errno_error("sync publication ancestry",path.string());
  if (path==path.root_path()) break;
 }
}
std::string tree_node(const fs::path& path) {
 struct stat node{};
 if (::lstat(path.c_str(),&node) || !S_ISDIR(node.st_mode)) throw std::runtime_error("invalid publication tree");
 return std::format("{} {}",node.st_dev,node.st_ino);
}
std::string generation_id(const fs::path& tree,const FileSnapshot& file,const Manifest& manifest) {
 return std::format("{} {} {} {}",tree_node(tree),file.device,file.inode,common::io::sha256_hex(manifest.control.checksum));
}
std::string digest_text(std::string_view text) {
 return common::io::sha256_hex(sha256_bytes({reinterpret_cast<const std::uint8_t*>(text.data()),text.size()}));
}
std::string tree_id(const fs::path& path,const Object* object) {
 if (object) return generation_id(path,object->snapshot(),object->manifest());
 // An exchanged legacy tree has no coordinator. Bind its actual split
 // inventory without traversing symlinks or hashing the image payload.
 std::map<fs::path,FileSnapshot> splits;
 for (const auto& item:fs::directory_iterator(path)) if (item.path().extension()==".bin") {
  if (!fs::is_regular_file(item.symlink_status())) throw std::runtime_error("invalid legacy exchange member");
  splits.emplace(item.path().filename(),FileSnapshot::Read(item.path()));
 }
 std::string inventory;
 for (const auto& [name,file]:splits)
  inventory+=std::format("{}:{} {} {} {} {} {} {} {}\n",name.native().size(),name.native(),file.device,file.inode,file.bytes,
   file.modified_seconds,file.modified_nanoseconds,file.changed_seconds,file.changed_nanoseconds);
 return tree_node(path)+" legacy "+digest_text(inventory);
}
FileSnapshot read_recovery_file(const fs::path& path,std::string& bytes,std::size_t limit) {
 FileHandle file(::open(path.c_str(),O_RDONLY|O_NONBLOCK|O_CLOEXEC|O_NOFOLLOW));
 struct stat st{};
 if (file.get()<0 || ::fstat(file.get(),&st) || !S_ISREG(st.st_mode) || st.st_nlink!=1)
  throw std::runtime_error("aliased or missing recovery entry");
 const auto snapshot=FileSnapshot::Read(file.get(),path);
 if (!snapshot.bytes || snapshot.bytes>limit) throw std::runtime_error("invalid recovery record length");
 bytes.resize(snapshot.bytes);
 file.pread_all(bytes.data(),bytes.size(),0);
 snapshot.RequireUnchanged(file.get(),path);
 return snapshot;
}
struct Exchange {
 std::string name,previous,next;
 std::string encode(const FileSnapshot& file) const {
  const auto body=std::format("{}\n{}\n{}\n{} {}\n",name,previous,next,file.device,file.inode);
  return body+digest_text(body);
 }
 FileSnapshot persist(const fs::path& path) const {
  FileHandle file(::open(path.c_str(),O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0444));
  if (file.get()<0) throw common::io::errno_error("create exchange identity",path.string());
  const auto bytes=encode(FileSnapshot::Read(file.get(),path));
  if (bytes.size()>PAGE_SIZE || name.contains('\n')) throw std::runtime_error("invalid exchange identity");
  file.pwrite_all(bytes.data(),bytes.size(),0);
  if (::fsync(file.get())) throw common::io::errno_error("sync exchange identity",path.string());
  common::io::sync_parent_directory(path);
  return FileSnapshot::Read(file.get(),path);
 }
 static Exchange read(const fs::path& path) {
  std::string bytes;
  const auto file=read_recovery_file(path,bytes,PAGE_SIZE);
  std::string_view remaining=bytes;
  const auto field=[&] {
   const auto end=remaining.find('\n');
   if (end==std::string_view::npos || !end) throw std::runtime_error("truncated exchange identity");
   std::string value(remaining.substr(0,end));
   remaining.remove_prefix(end+1);
   return value;
  };
  Exchange result{field(),field(),field()};
  if (bytes!=result.encode(file)) throw std::runtime_error("changed exchange identity");
  return result;
 }
};
std::shared_ptr<const Object> pin_tree(const fs::path& path) {
 if (!fs::exists(path/coordinator_name)) return {};
 const auto splits=compiled_split_paths(path);
 auto first=Object::open(splits.at(0));
 for (const auto& split:splits) (void)first->view(split);
 return first;
}
}  // namespace
fs::path detail::publication_path(const fs::path& input) {
 if (input.empty()) throw std::invalid_argument("empty publication destination");
 auto result=fs::absolute(input).lexically_normal();
 if (result.filename().empty()) result=result.parent_path();
 if (result==result.root_path() || fs::is_symlink(result)) throw std::invalid_argument("unsafe compiled destination");
 return result;
}
void detail::protect_compilation_paths(const fs::path& left, const fs::path& right) {
 const auto a=fs::weakly_canonical(fs::absolute(left)), b=fs::weakly_canonical(fs::absolute(right));
 const auto contains=[](const fs::path& root,fs::path item) {
  while (true) {
   if (item==root || (fs::exists(item) && fs::exists(root) && fs::equivalent(root,item))) return true;
   if (item==item.root_path()) return false;
   item=item.parent_path();
  }
 };
 if (contains(a,b) || contains(b,a)) throw std::invalid_argument("compiled source, cache, output and shard paths must be disjoint");
}
detail::PublicationLock::PublicationLock(const fs::path& output):output_(publication_path(output)),
 name_(output_.parent_path()/("."+output_.filename().string()+".publication.lock"),common::io::FilePublicationLock::Links::SingleEntry) {
 if (output.empty() || output_==output_.root_path() || fs::is_symlink(output_)) throw std::invalid_argument("unsafe compiled destination");
 lock_=name_.Open(true);
 if (::flock(lock_.get(),LOCK_EX|LOCK_NB)) throw common::io::errno_error("lock compiled destination",name_.path().string());
 if (fs::exists(output_)) pin_directory();
 coordinator_=FileSnapshot::ReadIfRegular(output_/coordinator_name);
}
void detail::PublicationLock::pin_directory() {
 if (directory_.get()<0) directory_=FileHandle(::open(output_.c_str(),O_DIRECTORY|O_NOFOLLOW|O_RDONLY|O_CLOEXEC));
 if (directory_.get()<0) throw common::io::errno_error("pin compiled directory",output_.string());
}
bool detail::PublicationLock::owns(const fs::path& name) const noexcept {
 return common::io::same_staged_node(directory_.get(),AT_FDCWD,name.c_str());
}
void detail::PublicationLock::retire_empty() {
 check();
 if (!present()) return;
 if (coordinator_ || !fs::is_empty(output_) || !owns(output_) || ::rmdir(output_.c_str()))
  throw std::runtime_error("benchmark output directory is no longer empty or has changed");
 directory_={};
 check();
}
void detail::PublicationLock::check() const {
 name_.RequireUnchanged();
 if ((directory_.get()<0 ? fs::exists(output_) || fs::is_symlink(output_) : !owns(output_)) ||
     FileSnapshot::ReadIfRegular(output_/coordinator_name)!=coordinator_)
  throw std::runtime_error("compiled destination changed during publication");
}
CompiledPublicationDirectory::Entries CompiledPublicationDirectory::entries(const fs::path& root) {
 Entries result;
 if (fs::exists(root)) for (const auto& item:fs::directory_iterator(root)) {
  const auto name=item.path().filename();
  if (auto link=FileSnapshot::ReadSymbolicLink(item.path())) result.emplace(name,*link);
  else if (item.is_regular_file()) result.emplace(name,FileSnapshot::Read(item.path()));
 }
 return result;
}
CompiledPublicationDirectory::CompiledPublicationDirectory(const fs::path& output, CompileFormat format, std::string_view prefix, std::string_view suffix, const char* error)
 : output_(detail::publication_path(output)), lock_(output_), preserve_(format==CompileFormat::Tensor13 || fs::exists(output_/coordinator_name)),
   staging_(output_,preserve_?".":prefix,preserve_?".tensor-pending-XXXXXX":suffix,error) {
 if (format==CompileFormat::Legacy12 && preserve_) throw std::runtime_error("cannot overwrite a tensor generation with legacy splits");
 before_=entries(output_);
 if (preserve_) {
  prior_=pin_tree(output_);
  sync_ancestry(path());
 }
}
CompiledPublicationDirectory::~CompiledPublicationDirectory() noexcept {
 if (!preserve_) return;
 std::error_code error;
 // A failed staging tree can contain a coordinator, a durable intent, or a
 // nested benchmark attempt referring to immutable members on other volumes.
 if (!fs::is_empty(path(),error) || error) staging_.published();
}
void CompiledPublicationDirectory::seal(std::shared_ptr<const Object> inspected,const FileSnapshot* produced) {
 if (sealed_ || !staging_.unchanged()) throw std::runtime_error("invalid staged tree identity");
 if (preserve_) {
  next_=inspected?std::move(inspected):pin_tree(path());
  if (!next_ || (produced && next_->snapshot()!=*produced)) throw std::runtime_error("missing or changed staged generation");
  for (const auto& split:next_->manifest().splits)
   (void)next_->view(path()/(split_name(split.split)+".bin"));
  if (lock_.present() && !fs::is_empty(output_)) {
   lock_.check();
   const Exchange record{path().filename().string(),tree_id(output_,prior_.get()),tree_id(path(),next_.get())};
   (void)record.persist(path()/".tensor-exchange");
  }
 }
 after_=entries(path());
 sealed_=true;
}
std::optional<common::io::PathPublicationResult> CompiledPublicationDirectory::publish(bool overwrite,Cancellation stop) {
 if (!sealed_) throw std::logic_error("publication requires the inspected tree");
 const auto archive=output_.parent_path()/("."+output_.filename().string()+".tensor-previous-"+path().filename().string().substr(path().filename().string().size()-6));
 if (prior_) prior_->require_unchanged();
 if (next_) next_->require_unchanged();
 lock_.check();
 if (!staging_.unchanged() || entries(path())!=after_ || entries(output_)!=before_)
  throw std::runtime_error("compiled publication tree changed");
 cancel(stop);
 if (!overwrite || (preserve_ && lock_.present() && fs::is_empty(output_))) lock_.retire_empty();
 cancel(stop);
 const bool replaced=common::io::commit_staged_path_atomically(path(),output_,overwrite && lock_.present());
 staging_.published();
 if (!preserve_) {
  common::io::PathPublicationResult result{.replaced=replaced};
  if (replaced && lock_.owns(path())) (void)common::io::remove_tree_no_follow(path(),result.cleanup_error);
  return result;
 }
 if (replaced && lock_.owns(path())) {
  if (!::renameat2(AT_FDCWD,path().c_str(),AT_FDCWD,archive.c_str(),RENAME_NOREPLACE)) {
   try { common::io::sync_parent_directory(archive); } catch (...) { /* The committed exchange remains durable. */ }
  }
 }
 return std::nullopt;
}
TensorPublication migrate_compiled_dataset(std::span<const CompiledSplitSource> requested, const fs::path& output, const CompileOutputOptions& options,
 Cancellation stop, const MigrationProgress& progress, detail::StorageReservationPool* ledger, std::vector<Destination> destinations, detail::PublicationLock* owner, detail::TensorWorkers* workers) {
 cancel(stop);
 if (requested.empty() || requested.size() > 3 || output.empty()) throw std::invalid_argument("invalid tensor source or output");
 Plan plan;
 std::optional<detail::PublicationLock> guard;
 if (!owner) owner=&guard.emplace(output);
 owner->check();
 plan.destinations = destinations.empty()?admit_destinations(options):std::move(destinations);
 if (plan.destinations.size()!=options.shards) throw std::logic_error("tensor destination count changed");
 for (const auto& target:plan.destinations) target.check();
 for (const auto& source : requested) add_input(plan, source, stop);
 if (fs::is_symlink(output)) throw std::invalid_argument("aliased tensor coordinator directory");
 for (const auto& source:requested) if (source.pixels.empty()) detail::protect_compilation_paths(source.path,output);
 fs::create_directories(output);
 owner->pin_directory();
 owner->check();
 sync_ancestry(output);
 const auto root = fs::canonical(output);
 const auto locator = root / coordinator_name;
 FileHandle directory(::open(root.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW));
 if (directory.get() < 0 || ::flock(directory.get(), LOCK_EX | LOCK_NB)) throw common::io::errno_error("lock tensor coordinator", root.string());
 for (const auto& target:plan.destinations) {
  detail::protect_compilation_paths(root,target.path);
  for (const auto& source:requested) if (source.pixels.empty()) detail::protect_compilation_paths(target.path,source.path);
 }
 auto& manifest = plan.manifest;
 auto& c = manifest.control;
 c.object = new_uuid();
 c.generation = 1;
 std::optional<FileSnapshot> previous;
 std::shared_ptr<const Object> prior;
 if (fs::exists(locator)) {
  if (fs::is_symlink(locator)) throw std::runtime_error("aliased tensor coordinator");
  std::string data;
  previous = FileSnapshot::ReadContents(locator, data, COMPILED_METADATA_CAPACITY);
  const auto old = Manifest::decode_bytes({reinterpret_cast<const std::uint8_t*>(data.data()), data.size()});
  c.object = old.control.object;
  c.generation = checked_add(old.control.generation, 1, "tensor generation overflow");
  for (const auto& split : old.splits) {
   const auto name = split_name(split.split);
   const auto path = root / (name + ".bin");
   previous->RequireUnchanged(path);
   if (!prior) prior=Object::open(path,stop);
   if (std::ranges::find(plan.inputs, split.split, &Input::split) == plan.inputs.end()) add_input(plan, {name, path}, stop, prior);
  }
 }
 for (const auto& item:fs::directory_iterator(root)) {
  if (item.path().extension()==".bin" && (!item.is_symlink() || fs::read_symlink(item.path())!=coordinator_name))
   throw std::runtime_error("tensor publication would hide a legacy split");
 }
 for (const auto& input : plan.inputs) {
  const auto alias = root / (split_name(input.split) + ".bin");
  const auto status = fs::symlink_status(alias);
  if (fs::exists(status) && (!fs::is_symlink(status) || fs::read_symlink(alias) != coordinator_name))
   throw std::runtime_error("refusing to replace an existing legacy file or unrelated split");
 }
 // Existing generations and any retained compiler scratch are already charged
 // by statvfs. Reserve all growth before touching any new payload.
 detail::StorageReservationPool coordinator(root,{},ledger);
 std::uint64_t controls=width<Coordinator>()+manifest.catalog.size()+plan.inputs.size()*width<Membership>();
 for (const auto& input:plan.inputs) controls=checked_add(controls,input.dataset.slot_count()*width<Locator>(),"tensor coordinator footprint overflow");
 for (const auto& target:plan.destinations) controls=checked_add(controls,width<Member>()+member_path(target,{}).native().size(),"tensor member identity overflow");
 auto control_space=coordinator.reserve(2*compiled_align_up(controls,PAGE_SIZE)+2*PAGE_SIZE+(1ULL<<20),"tensor coordinator and working space");
 for (auto& target:plan.destinations) if (target.backend==CompileBackend::File) {
  const auto remaining=detail::StorageReservationPool(target.path,{},&coordinator).remaining();
  constexpr std::uint64_t margin=8ULL<<20;
  target.available=remaining>margin?remaining-margin:0;
 }
 prepare(plan,options,stop);
 if (workers && workers->admitted) workers->admitted(plan.publication);
 if (controls!=c.bytes) throw std::logic_error("tensor control footprint changed");
 std::vector<detail::StorageReservationPool::Reservation> reservations(plan.destinations.size());
 for (std::size_t i = 0; i < plan.destinations.size(); ++i) {
  auto& target = plan.destinations[i];
  if (target.backend == CompileBackend::RawRegion) continue;
  detail::StorageReservationPool volume(target.path, {}, &coordinator);
  reservations[i]=volume.reserve(manifest.members[i].bytes + (8ULL << 20), "tensor shard and working space");
 }
 cancel(stop);
 const auto token=uuid_text(manifest.members.front().shard);
 const auto intent_path=root/(".tensor-pending-"+token);
 const auto pending=root/(".tensor-final-"+token);
 FileHandle journal(::open(intent_path.c_str(), O_RDWR | O_CLOEXEC | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
 if (journal.get()<0) throw common::io::errno_error("reserve tensor intent");
 const auto intent = manifest.encode();
 (void)Manifest::decode_bytes(intent,stop,true);
 journal.pwrite_all(intent.data(), intent.size(), 0, nullptr, stop);
 if (::fsync(journal.get()) || ::fsync(directory.get())) throw common::io::errno_error("sync tensor generation intent");
 const auto journal_snapshot=FileSnapshot::Read(journal.get(),intent_path);
 control_space.reconcile(journal.get());
 std::uint64_t copied{},completed{};
 for (const auto* report:{&progress.copied,&progress.verified}) if (*report) {
  (*report)(0,plan.publication.slots);
  cancel(stop);
 }
 std::vector<BlockTarget> files;
 files.reserve(manifest.members.size());
 for (std::uint32_t i=0;i<manifest.members.size();++i) {
  cancel(stop);
  auto& file=files.emplace_back(BlockTarget::create(plan.destinations[i],c.object,c.generation,manifest.members[i]));
  if (!file.raw()) reservations[i].reconcile(file.descriptor());
 }
 for (std::uint32_t i = 0; i < manifest.members.size(); ++i) write_shard(plan, i, stop, progress,copied,completed,files[i],workers);
 if (copied!=plan.publication.slots || completed != plan.publication.slots) throw std::logic_error("tensor publication lost samples");
 const auto encoded = manifest.encode();
 if (encoded.size() != intent.size()) throw std::logic_error("tensor manifest footprint changed");
 FileHandle staging(::open(pending.c_str(),O_RDWR|O_CLOEXEC|O_CREAT|O_EXCL|O_NOFOLLOW,0600));
 if (staging.get()<0) throw common::io::errno_error("reserve tensor coordinator");
 staging.pwrite_all(encoded.data(), encoded.size(), 0, nullptr, stop);
 if (::fchmod(staging.get(), 0444) || ::fsync(staging.get())) throw common::io::errno_error("sync tensor coordinator");
 const auto final_snapshot=FileSnapshot::Read(staging.get(),pending);
 Bytes persisted(encoded.size());
 staging.pread_all(persisted.data(), persisted.size(), 0, nullptr, stop);
 if (persisted != encoded || Manifest::decode_bytes(persisted,stop).locations != manifest.locations) throw std::runtime_error("tensor coordinator readback changed");
 // Only a successor reachable from the live name can authenticate this
 // precommit record. Its displaced predecessor can keep either exchange name.
 const auto transition=root/(".tensor-transition-"+token);
 std::optional<FileSnapshot> proof;
 if (prior) {
  const Exchange edge{token,tree_id(root,prior.get()),generation_id(root,final_snapshot,manifest)};
  proof=edge.persist(transition);
 }
 std::map<fs::path,FileSnapshot> links;
 for (const auto& input : plan.inputs) {
  input.check();
  const auto alias = root / (split_name(input.split) + ".bin");
  if (!fs::is_symlink(alias)) fs::create_symlink(coordinator_name, alias);
  links.emplace(alias,FileSnapshot::ReadSymbolicLink(alias).value());
  if (fs::read_symlink(alias) != coordinator_name) throw std::runtime_error("tensor split alias changed before publication");
 }
 for (std::size_t i = 0; i < manifest.members.size(); ++i)
  (void)BlockTarget::open(manifest.paths[i], c.backend, c.object, c.generation, manifest.members[i]);
 if (::fsync(directory.get())) throw common::io::errno_error("sync tensor split paths");
 if (previous) {
  previous->RequireUnchanged(locator);
  prior->require_unchanged();
 }
 if (workers && workers->before_commit) workers->before_commit();
 owner->check();
 if (proof) {
  if (!fs::is_regular_file(fs::symlink_status(transition))) throw std::runtime_error("replaced exchange record");
  proof->RequireUnchanged(transition);
 }
 final_snapshot.RequireUnchanged(staging.get(),pending);
 journal_snapshot.RequireUnchanged(journal.get(),intent_path);
 for (const auto& [alias,link]:links) if (FileSnapshot::ReadSymbolicLink(alias)!=link) throw std::runtime_error("replaced tensor split");
 for (const auto& file:files) file.require_unchanged();
 for (const auto& target:plan.destinations) if (target.backend==CompileBackend::File) target.check();
 for (const auto& input:plan.inputs) input.check();
 cancel(stop);
 const bool exchanged = common::io::commit_staged_path_atomically(pending, locator, previous.has_value());
 if (exchanged) {
  // Keep the exchanged coordinator for recovery. An interrupted housekeeping
  // rename is reported by pending_tensor_generations, never silently deleted.
  const auto archive = root / (".tensor-previous-" + uuid_text(manifest.members.front().shard));
  if (!::renameat2(AT_FDCWD, pending.c_str(), AT_FDCWD, archive.c_str(), RENAME_NOREPLACE)) (void)::fsync(directory.get());
 }
 const auto receipt=root/(".tensor-receipt-"+token);
 if (!::renameat2(AT_FDCWD,intent_path.c_str(),AT_FDCWD,receipt.c_str(),RENAME_NOREPLACE)) (void)::fsync(directory.get());
 plan.publication.coordinator=FileSnapshot::Read(staging.get(),locator);
 return std::move(plan.publication);
}
namespace {
// Only recovery walks histories. Keep compact identities for one directory,
// discarding each coordinator's catalog and locator table before the next read.
struct RecoveryEntry {
 std::string identity,token;
 Manifest attempt;
 bool reached{};
};
struct RecoveryTree {
 std::string node,top;
 std::optional<Exchange> exchange;
 std::vector<GenerationInspection> reports;
 bool legacy{},reached{};
 void damaged(const fs::path& path) { reports.push_back({path,GenerationState::Damaged}); }
 void inspect(const fs::path& root) {
  node=tree_node(root);
  std::map<fs::path,RecoveryEntry> finals,intents;
  const auto read=[&](const fs::path& path,bool intent) {
   GenerationInspection item{path,GenerationState::Damaged};
   try {
    std::string bytes;
    const auto snapshot=read_recovery_file(path,bytes,COMPILED_METADATA_CAPACITY);
    auto manifest=Manifest::decode_bytes({reinterpret_cast<const std::uint8_t*>(bytes.data()),bytes.size()},{},intent);
    item.generation=manifest.control.generation;
    item.members=manifest.paths;
    if (!intent && path.filename()!=coordinator_name) {
     for (unsigned i=0;i<manifest.members.size();++i) {
      const auto member=BlockTarget::open(manifest.paths[i],manifest.control.backend,manifest.control.object,manifest.control.generation,manifest.members[i]);
      (void)ShardIndex::read(member,manifest.control,manifest.catalog,{});
     }
    }
    const auto token=uuid_text(manifest.members.front().shard);
    if (intent && path.filename()!=".tensor-pending-"+token && path.filename()!=".tensor-receipt-"+token)
     throw std::runtime_error("misnamed generation intent");
    if (path.filename()==coordinator_name) {
     for (const auto& split:manifest.splits) {
      const auto alias=root/(split_name(split.split)+".bin");
      if (!fs::is_symlink(alias) || fs::read_symlink(alias)!=coordinator_name) throw std::runtime_error("unrelated recovery split");
     }
     const auto pinned=Object::open(root/(split_name(manifest.splits.front().split)+".bin"));
     if (!pinned || pinned->snapshot()!=snapshot || pinned->manifest().control.checksum!=manifest.control.checksum)
      throw std::runtime_error("replaced live coordinator");
    }
    snapshot.RequireUnchanged(path);
    Manifest facts;
    facts.control=manifest.control;
    facts.paths=std::move(manifest.paths);
    facts.members=std::move(manifest.members);
    (intent?intents:finals).emplace(path,RecoveryEntry{generation_id(root,snapshot,facts),token,std::move(facts)});
   } catch (const std::exception&) { reports.push_back(std::move(item)); }
  };
  const auto locator=root/coordinator_name;
  for (const auto& file:fs::directory_iterator(root)) {
   const auto name=file.path().filename().string();
   if (name==coordinator_name || name.starts_with(".tensor-final-") || name.starts_with(".tensor-previous-")) read(file.path(),false);
   else if (name.starts_with(".tensor-pending-") || name.starts_with(".tensor-receipt-")) read(file.path(),true);
  }
  std::set<std::string> chain;
  auto current=finals.find(locator);
  if (current!=finals.end()) top=current->second.identity;
  else if (!fs::exists(fs::symlink_status(locator))) {
   // The first direct commit can stop after creating its split links.
   // Those dangling names need no legacy identity and never hide the intent.
   const bool interrupted=std::ranges::any_of(finals,[&](const auto& candidate){
    return candidate.first.filename()==".tensor-final-"+candidate.second.token;
   });
   try { top=tree_id(root,nullptr); legacy=true; }
   catch (const std::exception&) { if (!interrupted) damaged(root); }
  }
  while (current!=finals.end()) {
   auto& next=current->second;
   if (!chain.insert(next.identity).second) { damaged(current->first); break; }
   next.reached=true;
   const auto proof=root/(".tensor-transition-"+next.token);
   if (next.attempt.control.generation==1) break;
   try {
    const auto edge=Exchange::read(proof);
    const auto archived=finals.find(root/(".tensor-previous-"+next.token));
    const auto unarchived=finals.find(root/(".tensor-final-"+next.token));
    if ((archived==finals.end())==(unarchived==finals.end())) throw std::runtime_error("ambiguous displaced coordinator");
    const auto prior=archived!=finals.end()?archived:unarchived;
    const auto& old=prior->second;
    if (edge.name!=next.token || edge.next!=next.identity || edge.previous!=old.identity ||
        old.attempt.control.object!=next.attempt.control.object || old.attempt.control.generation!=next.attempt.control.generation-1)
     throw std::runtime_error("invalid direct coordinator predecessor");
    current=prior;
   } catch (const std::exception&) { damaged(proof); break; }
  }
  const auto record=root/".tensor-exchange";
  if (fs::exists(fs::symlink_status(record))) {
   try {
    auto edge=Exchange::read(record);
    if (!chain.contains(edge.next)) throw std::runtime_error("unproven outer exchange anchor");
    exchange=std::move(edge);
   } catch (const std::exception&) { damaged(record); }
  }
  for (const auto& [path,entry]:finals) {
   const auto& manifest=entry.attempt;
   auto state=entry.reached?GenerationState::Previous:GenerationState::Pending;
   if (!entry.reached && path.filename()!=".tensor-final-"+entry.token) state=GenerationState::Damaged;
   reports.push_back({path,state,manifest.paths,manifest.control.generation});
   // An intent can explain an already named attempt, never prove a commit.
   for (const auto* prefix:{".tensor-pending-",".tensor-receipt-"}) {
    const auto found=intents.find(root/(prefix+entry.token));
    if (found!=intents.end() && found->second.attempt.same_attempt(manifest)) intents.erase(found);
   }
  }
  for (const auto& [path,entry]:intents)
   reports.push_back({path,GenerationState::Pending,entry.attempt.paths,entry.attempt.control.generation});
  if (node!=tree_node(root)) throw std::runtime_error("replaced recovery tree");
 }
};
}  // namespace
std::vector<GenerationInspection> inspect_tensor_generations(const fs::path& requested) {
 const auto output=detail::publication_path(requested);
 const auto parent=output.parent_path();
 const auto prefix="."+output.filename().native()+".tensor-";
 const auto pending=prefix+"pending-",previous=prefix+"previous-";
 std::map<fs::path,RecoveryTree> trees;
 const auto inspect=[&](const fs::path& path) {
  auto& tree=trees[path];
  try { tree.inspect(path); }
  catch (const std::exception&) { tree.top.clear(); tree.exchange.reset(); tree.damaged(path); }
 };
 if (fs::exists(output)) inspect(output);
 if (fs::is_directory(parent)) for (const auto& file:fs::directory_iterator(parent)) {
  const auto name=file.path().filename().string();
  if (name.starts_with(previous) || name.starts_with(pending)) inspect(file.path());
 }
 std::set<std::string> visited;
 auto active=trees.find(output);
 while (active!=trees.end() && !active->second.top.empty()) {
  auto& tree=active->second;
  if (!visited.insert(tree.node).second) { tree.damaged(active->first); break; }
  tree.reached=true;
  if (!tree.exchange) break;
  const auto& edge=*tree.exchange;
  auto displaced=trees.end();
  if (edge.name.starts_with(pending) && edge.name.size()==pending.size()+6 && !edge.name.contains('/')) {
   for (const auto& name:{edge.name,previous+edge.name.substr(pending.size())}) {
    const auto candidate=trees.find(parent/name);
    if (candidate==trees.end() || candidate->second.top!=edge.previous) continue;
    if (displaced!=trees.end()) { displaced=trees.end(); break; }
    displaced=candidate;
   }
  }
  if (displaced==trees.end()) { tree.damaged(active->first/".tensor-exchange"); break; }
  active=displaced;
 }
 std::vector<GenerationInspection> reports;
 for (auto& [root,tree]:trees) {
  const bool live=root==output;
  const auto unreachable=root.filename().string().starts_with(previous)?GenerationState::Damaged:GenerationState::Pending;
  if (tree.legacy && !live && tree.reached) reports.push_back({root,GenerationState::Previous});
  else if (!live && tree.reports.empty()) tree.damaged(root);
  for (auto& report:tree.reports) {
   if (report.state==GenerationState::Previous) {
    if (!tree.reached) report.state=unreachable;
    else if (live && report.path==root/coordinator_name) report.state=GenerationState::Published;
   }
   reports.push_back(std::move(report));
  }
 }
 return reports;
}
std::vector<fs::path> pending_tensor_generations(const fs::path& output) {
 std::vector<fs::path> paths;
 for (const auto& item:inspect_tensor_generations(output))
  if (item.state==GenerationState::Pending || item.state==GenerationState::Damaged) paths.push_back(item.path);
 return paths;
}
}  // namespace mmltk::backend::data
