#include <catch2/matchers/catch_matchers.hpp>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <cuda.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <memory>
#include <numeric>
#include <optional>
#include <random>
#include <sstream>
#include <thread>
#include <ctime>
#include "src/backend/data/detail/tensor_integrity.h"
#include "src/backend/data/detail/disk_ring.h"
#include <vector>
#include <fcntl.h>
#include <linux/falloc.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include "src/backend/data/compiled/compiled_migration.h"
#include "src/backend/data/compiled/compiled_block_target.h"
#include "src/backend/data/compiled/compiled_object_manifest.h"
#include "src/backend/data/loading/file_dma_reader.h"
#include "src/backend/data/tests/test_fixture.h"
#include "src/common/io/file_digest.h"
#include "src/common/io/file_memory.h"
#include "src/common/io/staging_directory.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/test_support/filesystem_test_utils.hpp"
namespace mmltk::backend::data {
namespace {
namespace gpu=frameworks::gpu;
namespace fs=std::filesystem;
using Json=nlohmann::json;
using Clock=std::chrono::steady_clock;
using namespace std::chrono_literals;
struct PhysicalDataset {
 gpu::DeviceDmaSession session;
 mmltk::testsupport::ScopedTempDir root{"dma-payload"};
 testsupport::FixtureSpec spec{.root_dir=(root.path()/"source").string(),.width=432,.height=432,.num_images=128};
 std::vector<std::unique_ptr<common::io::StagingDirectory>> fixtures;
 CompileOutputOptions layout{.format=CompileFormat::Tensor13};
 explicit PhysicalDataset(bool raw=false,int side=432,int samples=128) {
  spec.width=spec.height=side;
  spec.num_images=samples;
  spec.background_images=std::min(spec.background_images,samples/2);
  if (const auto* reason=std::getenv(raw?"MMLTK_DMA_RAW_UNAVAILABLE":"MMLTK_DMA_FILE_UNAVAILABLE"))
   throw std::runtime_error(std::string("unmet physical storage prerequisite: ")+reason);
  if (raw) {
   layout.backend=CompileBackend::RawRegion;
   const auto* env=std::getenv("MMLTK_DMA_RAW_TARGETS");
   if (!env || !*env) throw std::runtime_error("unmet physical raw case: no explicitly admitted dedicated partition for append-only test generations");
   std::istringstream targets(env);
   for (std::string path;std::getline(targets,path,':');) layout.destinations.push_back(path);
  } else {
   const auto* env=std::getenv("MMLTK_DMA_TEST_VOLUMES");
   if (!env) throw std::runtime_error("unmet physical file case: a verified trial and the four UUID-checked mounts are required");
   const auto profile=Json::parse(env);
   REQUIRE(profile.size()==4);
   for (const auto& volume:profile) {
    const fs::path path=volume.at("directory").get<std::string>();
    REQUIRE(fs::is_directory(path));
    const auto& fixture=fixtures.emplace_back(std::make_unique<common::io::StagingDirectory>(path/"dma",".","-XXXXXX","reserve DMA fixture"));
    layout.destinations.push_back(fixture->path().string());
   }
   const tensor::Destinations admitted(layout);
   const auto volumes=admitted.targets();
   REQUIRE(volumes.size()==profile.size());
   for (std::size_t i=0;i<volumes.size();++i) {
    REQUIRE(tensor::uuid_text(volumes[i].filesystem)==profile.at(i).at("uuid"));
    CHECK(admitted.journal(i+volumes.size(),root.path()/"train.bin",-1).path.parent_path()==volumes[i].path);
   }
  }
  layout.shards=layout.destinations.size();
  REQUIRE(valid_compile_output(layout));
  testsupport::create_compiled_fixture(spec,true);
 }
 gpu::DeviceDmaPool& pool(unsigned id) {
  auto* pool=session.Find(id);
  if (!pool) throw std::runtime_error("missing physical device source pool "+std::to_string(id));
  return *pool;
 }
 std::shared_ptr<const tensor::Object> publish(unsigned first,unsigned count,common::concurrency::CancellationObservation stop={},const MigrationProgress& progress={}) const {
  auto config=layout;
  config.shards=count;
  config.destinations.assign(layout.destinations.begin()+first,layout.destinations.begin()+first+count);
  const std::array sources{CompiledSplitSource{"train",testsupport::compiled_bin_path(spec)}};
  const auto directory=root.path()/(std::to_string(first)+"-"+std::to_string(count));
  const auto report=migrate_compiled_dataset(sources,directory,config,stop,progress);
  REQUIRE(report.images==spec.num_images);
  const auto object=tensor::Object::open(directory/"train.bin");
  REQUIRE(object->manifest().members.size()==count);
  return object;
 }
};
Json receipt(const FileDmaReader& reader,const tensor::Object& object,const gpu::DeviceDmaPool& pool) {
 const auto& id=reader.capability().identity;
 Json targets=Json::array();
 for (unsigned i=0;i<object.manifest().members.size();++i) {
  const auto& block=object.shard(i).file;
  const auto& member=block.identity();
  struct stat st{};
  REQUIRE(::fstat(block.descriptor(),&st)==0);
  const auto dev=block.raw()?st.st_rdev:st.st_dev;
  const auto sysfs=std::string("/sys/dev/")+(block.raw()?"char/":"block/")+std::to_string(major(dev))+":"+std::to_string(minor(dev));
  targets.push_back({{"path",block.path().string()},{"topology",block.raw()?block.raw_controller():fs::canonical(sysfs).string()},{"uuid",tensor::uuid_text(member.filesystem)},
    {"shard",tensor::uuid_text(member.shard)},{"bytes",member.bytes},{"base",member.base}});
 }
 return {{"object",id.object},{"generation",id.generation},{"package",id.package},{"application",id.application},{"runtime",id.runtime},{"trial",id.trial},
  {"boot",id.boot},{"producer",id.producer},{"format",id.negotiated_format},{"gpu",id.gpu_uuid},{"pci",id.pci},{"mount",id.mount},{"targets",targets},
  {"pool_epoch",pool.backing().epoch},{"arena_inode",pool.backing().inode},{"resident",pool.backing().resident_bytes}};
}
constexpr gpu::DmaCompletion guard_complete{.original=true,.visible=true,.valid_payload=true};
gpu::DeviceDmaPool::Lease hold_guard(gpu::DeviceDmaPool& pool) {
 auto writer=pool.Reserve({.key={.object={8},.generation=1,.useful_bytes=4096},
  .view={{gpu::SourceLayout::Numeric,gpu::SourceChannels::Scalar,gpu::SourceElement::U8,4096,1,4096},0,4096},.padded_bytes=4096,.producer=gpu::DmaProducer::Cuda});
 REQUIRE(writer);
 const auto guard=writer.Submit();
 REQUIRE(cuMemsetD8(guard.address,0xa5,4096)==CUDA_SUCCESS);
 REQUIRE(cuCtxSynchronize()==CUDA_SUCCESS);
 return writer.PublishAndRead(guard_complete);
}
void check_guard(gpu::DeviceDmaPool::Lease held) {
 const auto read=held.Submit();
 std::array<unsigned char,4096> bytes{};
 REQUIRE(cuMemcpyDtoH(bytes.data(),read.address,bytes.size())==CUDA_SUCCESS);
 held.Complete(guard_complete);
 REQUIRE(std::ranges::all_of(bytes,[](auto value){return value==0xa5;}));
}
void probe(PhysicalDataset& fixture,std::shared_ptr<const tensor::Object> object,unsigned ordinal) {
 auto& pool=fixture.pool(ordinal);
 pool.context().Bind();
 auto held=hold_guard(pool);
 REQUIRE_THROWS(FileDmaReader(object,pool,"invalid",{.depth=33}));
 REQUIRE_THROWS(FileDmaReader(object,pool,"invalid",{.chunk=6}));
 const std::array draws{TensorDraw{11},TensorDraw{0},TensorDraw{11},TensorDraw{1,tensor::Payload::Numeric},TensorDraw{1,tensor::Payload::Semantics}};
 for (const auto options:{DiskQueue{1,65536},DiskQueue{32,4194304}}) {
  FileDmaReader reader(object,pool,"physical-transfer-check",options);
  std::array<TensorFragment,8> output{};
  REQUIRE_THROWS(reader.read(draws,output));
  for (unsigned pass=0;pass<2;++pass) {
   const auto report=reader.probe(draws);
   REQUIRE(report.draws==draws.size());
   REQUIRE(report.cache_hits==0);
   REQUIRE(report.physical>=4);
   REQUIRE(report.useful==2*object->select(0).image.useful+object->select(1).targets.useful+object->select(1).semantics.useful);
   auto result=receipt(reader,*object,pool);
   result.update({{"pass",pass},{"physical",report.physical},{"verified",report.useful},{"padded",report.padded},{"guard_slot",held.grant().ticket.slot}});
   std::cout<<result.dump()<<'\n';
  }
  std::stop_source stopped;
  stopped.request_stop();
  REQUIRE_THROWS(reader.probe(draws,stopped.get_token()));
  REQUIRE(reader.probe(draws).draws==draws.size());
  REQUIRE_THROWS(reader.admit({.identity=reader.capability().identity,.installed=true,.fixture_only=true,.physical_transfer=true,
   .visible=true,.final_release=true,.exact_result=true}));
 }
 check_guard(std::move(held));
}
TEST_CASE("Verified files register actual file objects, grant bounds and independent target selections","[dma_file][dma_format]") {
 PhysicalDataset fixture;
 for (unsigned count:{1,2,3,4}) {
  const auto object=fixture.publish(0,count);
  for (unsigned ordinal=0;ordinal<2;++ordinal) probe(fixture,object,ordinal);
 }
}
TEST_CASE("Partial file registration unwinds its own ring without losing an active grant","[dma_file][dma_fault]") {
 PhysicalDataset fixture(false,432,4);
 const auto object=fixture.publish(0,1);
 auto& pool=fixture.pool(0);
 pool.context().Bind();
 auto guard=hold_guard(pool);
 const auto ticket=guard.grant().ticket;
 FileDmaReader active(object,pool,"registration-custody");
 const std::array draw{TensorDraw{1}};
 REQUIRE(active.probe(draw).verified==1);
 const auto rings=[] {
  unsigned count=0;
  for (const auto& fd:fs::directory_iterator("/proc/self/fd")) {
   std::error_code error;
   if (fs::read_symlink(fd.path(),error).string().contains("io_uring") && !error) ++count;
  }
  return count;
 };
 const auto before=rings();
 REQUIRE(before>0);
 // The kernel returns the successful prefix when the second target fd
 // fails lookup. The first pair already belongs to this separate ring.
 std::array<common::io::FileHandle,2> files{object->shard(0).file.open_direct(),common::io::FileHandle{}};
 const auto pinned = common::io::FileSnapshot::Read(files.front().get());
 REQUIRE(pinned == object->manifest().members.front().file);
 REQUIRE_THROWS_WITH(detail::register_disk_files(files,pool,2),"incomplete tensor DMA-BUF registration: 1 of 2");
 REQUIRE(rings()==before);
 CHECK(common::io::FileSnapshot::Read(files.front().get()) == pinned);
 REQUIRE(pool.Acquire(ticket));
 REQUIRE(active.probe(draw).verified==1);
 check_guard(std::move(guard));
}
// The independent consumer executes another padded SHA on the exact grants
// after the original producer and verification stream have retired.
void physical_consumer(bool raw,int side) {
 PhysicalDataset fixture(raw,side,4);
 const auto object=fixture.publish(0,1);
 auto& pool=fixture.pool(0);
 pool.context().Bind();
 auto guard=hold_guard(pool);
 const auto guard_ticket=guard.grant().ticket;
 REQUIRE(object->shard(0).file.raw()==raw);
 if (raw) {
  REQUIRE(object->shard(0).file.path()==fixture.layout.destinations.front());
  REQUIRE_FALSE(object->shard(0).file.raw_controller().empty());
 }
 const auto image=object->select(3).image;
 const auto parts=static_cast<unsigned>((image.padded+gpu::kDmaSlotBytes-1)/gpu::kDmaSlotBytes);
 REQUIRE(parts==(side==432?1:2));
 struct Trace {
  unsigned issued{},settled{},count{};
  std::array<gpu::DmaGrant,gpu::kDmaSlots> grants{};
 } trace;
 DiskQueue options{};
 options.observation={&trace,[](void* data,DiskTransferObservation::Phase phase,unsigned requests,unsigned) noexcept {
  auto& t=*static_cast<Trace*>(data);
  (phase==DiskTransferObservation::Phase::Submitted?t.issued:t.settled)+=requests;
 },[](void* data,const gpu::DmaGrant& grant) noexcept {
  auto& t=*static_cast<Trace*>(data);
  if (t.count<t.grants.size()) t.grants[t.count++]=grant;
 }};
 FileDmaReader reader(object,pool,"padded-image-sha256",options);
 const std::array draws{TensorDraw{3},TensorDraw{3}};
 const auto cold=reader.probe(draws);
 REQUIRE(cold.draws==2);
 REQUIRE(cold.repeats==1);
 REQUIRE(cold.verified==1);
 REQUIRE(cold.padded==image.padded);
 REQUIRE(trace.issued==cold.physical);
 REQUIRE(trace.issued>0);
 REQUIRE(trace.settled==trace.issued);
 REQUIRE(trace.count==parts);
 gpu::ImageStream stream(pool.context());
 auto native=reinterpret_cast<CUstream>(stream.native_handle());
 CUdeviceptr status{};
 REQUIRE(cuMemAlloc(&status,sizeof(unsigned))==CUDA_SUCCESS);
 const auto consume=[&](std::span<TensorFragment> fragments) {
  detail::IntegrityWave wave{};
  wave.count=1;
  wave.jobs[0].count=parts;
  std::ranges::copy(image.digest,wave.jobs[0].digest);
  for (unsigned i=0;i<parts;++i) {
   auto& lease=fragments[i].lease;
   REQUIRE(lease);
   std::optional<gpu::DmaAccess> access;
   while (!access) {
    const auto observed=pool.progress();
    access=lease.TrySubmitDeferred();
    if (!access) REQUIRE(pool.WaitProgress(observed));
   }
   const auto& grant=access->grant;
   REQUIRE(grant.request.key.digest==image.digest);
   REQUIRE(grant.request.key.manifest==object->manifest().control.checksum);
   REQUIRE(grant.request.key.extent==image.offset+i*gpu::kDmaSlotBytes);
   REQUIRE(grant.request.padded_bytes<=gpu::kDmaSlotBytes-grant.offset);
   wave.fragments[i]={reinterpret_cast<const std::uint32_t*>(access->address),grant.request.padded_bytes};
  }
  REQUIRE(cuMemsetD32Async(status,0,1,native)==CUDA_SUCCESS);
  REQUIRE(detail::verify_integrity(wave,reinterpret_cast<std::uint32_t*>(status),reinterpret_cast<cudaStream_t>(native))==cudaSuccess);
  for (auto& fragment:fragments) fragment.lease.CompleteAfter(native,{.original=true,.visible=true,.valid_payload=true});
  stream.Synchronize();
  unsigned verified{};
  REQUIRE(cuMemcpyDtoH(&verified,status,sizeof(verified))==CUDA_SUCCESS);
  REQUIRE(verified==1);
  return verified;
 };
 std::array<TensorFragment,2*gpu::kDmaSlots> output{};
 for (unsigned i=0;i<parts;++i) {
  const auto ticket=trace.grants[i].ticket;
  auto retired=pool.BeginEdit(ticket);
  REQUIRE(retired.ready());
  retired={};
  output[i].lease=pool.Acquire(ticket);
 }
 const auto result=consume(std::span(output).first(parts));
 check_guard(std::move(guard));
 unsigned released=0;
 for (unsigned i=0;i<parts;++i) {
  const auto& grant=trace.grants[i];
  auto retired=pool.BeginEdit(grant.ticket);
  REQUIRE(retired.ready());
  ++released;
  REQUIRE(grant.request.producer==(raw?gpu::DmaProducer::RawRegion:gpu::DmaProducer::File));
  REQUIRE(grant.request.key.object==object->manifest().members.front().shard);
  auto evidence=receipt(reader,*object,pool);
  evidence.update({{"guard_slot",guard_ticket.slot},{"guard_preserved",true},{"arena_offset",grant.arena_offset()},
   {"visible",cold.verified==1},{"consumer_sha",result},{"raw",raw}});
  evidence.update({{"slot",grant.ticket.slot},{"range",grant.ticket.range},{"ticket",grant.ticket.generation},
   {"offset",grant.request.key.extent},{"bytes",grant.request.padded_bytes},{"requests",trace.issued},{"settled",trace.settled},
   {"verified",cold.verified},{"sha256",common::io::sha256_hex(image.digest)},{"released",retired.ready()}});
  std::cout<<evidence.dump()<<'\n';
 }
 if (raw) {
  // The raw check is a physical observation only. It neither installs
  // application authority nor unlinks an endpoint during the file-loss case.
  REQUIRE(cuMemFree(status)==CUDA_SUCCESS);
  return;
 }
 const auto& live=reader.capability();
 reader.admit({.identity=live.identity,.installed=live.state==gpu::DmaState::CheckPending,
  .physical_transfer=trace.issued>0 && trace.settled==trace.issued,.visible=cold.verified==1,
  .final_release=released==parts,.exact_result=result==1,.all_consumers=live.identity.consumers=="padded-image-sha256" && result==1});
 if (parts==2) {
  std::array<gpu::DeviceDmaPool::Lease,gpu::kDmaSlots-1> occupied;
  for (auto& slot:occupied) {
   slot=pool.Reserve(trace.grants[0].request);
   REQUIRE(slot);
  }
  const auto observed=pool.progress();
  const auto blocked=reader.read(draws,output);
  REQUIRE(blocked.draws==0);
  REQUIRE(blocked.fragments==0);
  REQUIRE(blocked.physical==0);
  REQUIRE(pool.progress()==observed);
  occupied.back()={};
  REQUIRE(pool.WaitProgress(observed));
  trace.count=0;
  const auto resumed=reader.read(draws,output);
  REQUIRE(resumed.draws==draws.size());
  REQUIRE(resumed.physical>0);
  REQUIRE(trace.count==parts);
  REQUIRE(resumed.repeats==1);
  output={};
  // Invalidate the cached first part to force the next read to replace
  // the entire extent, including the still matching last fragment.
  auto edited=pool.BeginEdit(trace.grants[0].ticket);
  REQUIRE(edited.ready());
  (void)edited.Submit();
  edited.Complete({.original=true,.visible=true,.valid_payload=true});
 }
 const auto first=reader.read(draws,output);
 REQUIRE(first.verified==1);
 REQUIRE(first.repeats==1);
 REQUIRE(first.fragments==parts*2);
 for (unsigned i=0;i<parts;++i) {
  const auto& grant=output[i].lease.grant();
  REQUIRE(grant.ticket==output[parts+i].lease.grant().ticket);
  auto stale=grant.request;
  stale.key.manifest[0]^=1;
  REQUIRE_FALSE(pool.Cached(stale));
 }
 std::array<TensorFragment,2*gpu::kDmaSlots> cached{};
 const auto hit=reader.read(draws,cached);
 REQUIRE(hit.physical==0);
 REQUIRE(hit.cache_hits==parts);
 REQUIRE(hit.repeats==1);
 for (unsigned i=0;i<parts;++i) REQUIRE(output[i].lease.grant().ticket==cached[i].lease.grant().ticket);
 const auto ticket=output[0].lease.grant().ticket;
 REQUIRE(consume(std::span(output).first(parts))==1);
 auto editor=pool.BeginEdit(ticket);
 REQUIRE(editor);
 REQUIRE_FALSE(editor.ready());
 output={};
 cached={};
 REQUIRE(editor.WaitReady());
 (void)editor.Submit();
 editor.Complete({.original=true,.visible=true,.valid_payload=true});
 REQUIRE(reader.read(draws,output).physical>0);
 REQUIRE(cuMemFree(status)==CUDA_SUCCESS);
 const auto path=object->manifest().paths.front();
 REQUIRE(fs::remove(path));
 REQUIRE_THROWS(reader.read(draws,cached));
 REQUIRE(reader.capability().state==gpu::DmaState::Revoked);
 REQUIRE_THROWS(reader.read(draws,cached));
}
TEST_CASE("Physical SHA consumer retires exact single and fragmented tensor grants","[dma_file]") {
 physical_consumer(false,GENERATE(432,1024));
}
TEST_CASE("Authorized raw SHA consumer retires exact single and fragmented tensor grants","[dma_raw]") {
 physical_consumer(true,GENERATE(432,1024));
}
TEST_CASE("A physically impossible image fails before any file request","[dma_file]") {
 PhysicalDataset fixture(false,3072,2);
 const auto object=fixture.publish(0,1);
 REQUIRE(object->select(0).image.padded>gpu::kDmaSourceBytes);
 bool submitted=false;
 DiskQueue options{};
 options.observation={&submitted,[](void* data,DiskTransferObservation::Phase,unsigned,unsigned) noexcept {
  *static_cast<bool*>(data)=true;
 }};
 FileDmaReader reader(object,fixture.pool(0),"oversized-image",options);
 REQUIRE_THROWS(reader.probe(std::array{TensorDraw{0}}));
 REQUIRE_FALSE(submitted);
}
TEST_CASE("A removed member wins over simultaneous stop during physical drainage","[dma_file]") {
 PhysicalDataset fixture;
 const auto object=fixture.publish(0,1);
 struct Change {
  fs::path member;
  std::stop_source stop;
  int removed=-1;
 } change{object->manifest().paths.front()};
 DiskQueue options{};
 options.observation={&change,[](void* data,DiskTransferObservation::Phase phase,unsigned,unsigned) noexcept {
  auto& change=*static_cast<Change*>(data);
  if (phase!=DiskTransferObservation::Phase::Submitted) return;
  change.removed=::unlink(change.member.c_str());
  change.stop.request_stop();
 }};
 FileDmaReader reader(object,fixture.pool(0),"removed-while-stopping",options);
 REQUIRE_THROWS(reader.probe(std::array{TensorDraw{0}},change.stop.get_token()));
 REQUIRE(change.removed==0);
 REQUIRE(reader.capability().state==gpu::DmaState::Revoked);
 REQUIRE_THROWS(reader.probe(std::array{TensorDraw{0}}));
}
TEST_CASE("Original and cancellation completions retire independently before a new read","[dma_file]") {
 PhysicalDataset fixture;
 const auto object=fixture.publish(0,1);
 auto& pool=fixture.pool(0);
 struct StopRequest { std::stop_source stop; unsigned issued{},originals{},cancellations{}; bool enabled=true; } request;
 DiskQueue options{.depth=32,.chunk=65536};
 options.observation={&request,[](void* context,DiskTransferObservation::Phase phase,unsigned originals,unsigned cancellations) noexcept {
  auto& request=*static_cast<StopRequest*>(context);
  if (!request.enabled) return;
  if (phase==DiskTransferObservation::Phase::Submitted) {
   request.issued+=originals;
   request.stop.request_stop();
  } else {
   request.originals+=originals;
   request.cancellations+=cancellations;
  }
 }};
 FileDmaReader reader(object,pool,"physical-cancellation",options);
 const std::array draws{TensorDraw{5},TensorDraw{1},TensorDraw{2}};
 REQUIRE_THROWS(reader.probe(draws,request.stop.get_token()));
 REQUIRE(request.issued>0);
 REQUIRE(request.originals==request.issued);
 REQUIRE(request.cancellations==request.issued);
 request.enabled=false;
 REQUIRE(reader.probe(draws).draws==draws.size());
}
TEST_CASE("Metadata-only reopen and DMA integrity distinguish fragments, holes and altered payload","[dma_file]") {
 PhysicalDataset fixture;
 const auto object=fixture.publish(0,1);
 auto manifest=object->manifest();
 const auto path=manifest.paths.front();
 const auto extent=object->select(2).image;
 fs::permissions(path,fs::perms::owner_write,fs::perm_options::add);
 common::io::FileHandle file(::open(path.c_str(),O_RDWR|O_NOFOLLOW|O_CLOEXEC));
 REQUIRE(file.get()>=0);
 const auto offset=extent.offset+PAGE_SIZE;
 std::array<std::uint8_t,PAGE_SIZE> page{};
 file.pread_all(page.data(),page.size(),offset);
 bool usable=false;
 SECTION("fragmented materialized data") {
  REQUIRE(::fallocate(file.get(),FALLOC_FL_KEEP_SIZE|FALLOC_FL_PUNCH_HOLE,offset,page.size())==0);
  file.sync_data();
  file.pwrite_all(page.data(),page.size(),offset);
  file.sync_data();
  // Count extents only. Physical addresses never enter the reader.
  fiemap count{};
  count.fm_length=FIEMAP_MAX_OFFSET;
  count.fm_flags=FIEMAP_FLAG_SYNC;
  REQUIRE(::ioctl(file.get(),FS_IOC_FIEMAP,&count)==0);
  REQUIRE(count.fm_mapped_extents>1);
  usable=true;
 }
 SECTION("hole inside one checked grant") {
  REQUIRE(::fallocate(file.get(),FALLOC_FL_KEEP_SIZE|FALLOC_FL_PUNCH_HOLE,offset,page.size())==0);
 }
 SECTION("one corrupted byte in one selected payload") {
  page.front()^=1;
  file.pwrite_all(page.data(),page.size(),offset);
 }
 file.sync_data();
 // Keep the original payload digest and name the new fixture inode state
 // explicitly. Opening must consult only the index, even for damaged data.
 manifest.members.front().file=common::io::FileSnapshot::Read(file.get(),path);
 const auto bytes=manifest.encode();
 const auto directory=fixture.root.path()/"damaged";
 fs::create_directory(directory);
 std::ofstream(directory/tensor::coordinator_name,std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),bytes.size());
 fs::create_symlink(tensor::coordinator_name,directory/"train.bin");
 auto reopened=tensor::Object::open(directory/"train.bin");
 FileDmaReader reader(reopened,fixture.pool(0),"physical-integrity");
 REQUIRE(reader.probe(std::array{TensorDraw{1}}).draws==1);
 const std::array selected{TensorDraw{2}};
 if (usable) REQUIRE(reader.probe(selected).draws==1);
 else {
  REQUIRE_THROWS(reader.probe(selected));
  REQUIRE(reader.capability().state==gpu::DmaState::Revoked);
 }
}
TEST_CASE("Hole, short tail and removal invalidate only the affected physical reader","[dma_file]") {
 PhysicalDataset fixture;
 const auto object=fixture.publish(0,1);
 auto& pool=fixture.pool(0);
 FileDmaReader reader(object,pool,"immutable-generation");
 const auto file=object->manifest().paths.front();
 const std::array draw{TensorDraw{1}};
 REQUIRE(reader.probe(draw).physical>0);
 SECTION("hole") {
  fs::permissions(file,fs::perms::owner_write,fs::perm_options::add);
  const common::io::FileHandle writable(::open(file.c_str(),O_RDWR|O_CLOEXEC|O_NOFOLLOW));
  REQUIRE(::fallocate(writable.get(),FALLOC_FL_KEEP_SIZE|FALLOC_FL_PUNCH_HOLE,object->select(1).image.offset,PAGE_SIZE)==0);
 }
 SECTION("tail") {
  fs::permissions(file,fs::perms::owner_write,fs::perm_options::add);
  fs::resize_file(file,fs::file_size(file)-1);
 }
 SECTION("removal") { REQUIRE(fs::remove(file)); }
 REQUIRE_THROWS(reader.probe(draw));
 REQUIRE_THROWS(tensor::Object::open(fixture.root.path()/"0-1/train.bin"));
 REQUIRE(pool.available());
}
TEST_CASE("Dedicated raw generations retain prior partitions after an aborted append and reopen","[dma_raw]") {
 PhysicalDataset fixture(true);
 std::vector<std::uint64_t> append;
 {
  const tensor::Destinations admitted(fixture.layout);
  admitted.check();
  const auto journal=fixture.root.path()/"train.bin";
  CHECK(admitted.journal(1,journal,-1).path==journal);
  for (const auto& target:admitted.targets()) append.push_back(target.base);
 }
 auto first=fixture.publish(0,fixture.layout.shards);
 REQUIRE(first->manifest().members.size()==append.size());
 for (unsigned i=0;i<append.size();++i) REQUIRE(first->manifest().members[i].base==append[i]);
 std::atomic<bool> cancel{};
 REQUIRE_THROWS(fixture.publish(0,fixture.layout.shards,common::concurrency::CancellationObservation::Atomic(cancel),{.verified=[&](auto done,auto){cancel=done>1;}}));
 const auto replacement=fixture.publish(0,fixture.layout.shards);
 REQUIRE(first->manifest().control.generation+1==replacement->manifest().control.generation);
 for (unsigned i=0;i<fixture.layout.shards;++i) {
  const auto& prior=first->manifest().members[i];
  REQUIRE(prior.base+prior.bytes<replacement->manifest().members[i].base);
 }
 probe(fixture,first,0);
 probe(fixture,replacement,1);
}
std::uint64_t thread_cpu_ns() {
 timespec now{};
 if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID,&now)) throw std::runtime_error("missing disk worker CPU clock");
 return static_cast<std::uint64_t>(now.tv_sec)*1000000000ULL+now.tv_nsec;
}
struct Window {
 std::uint64_t cpu{},peak_bytes{},depth{},waits{},verified{},launches{},registrations{},allocations{},status_bytes{};
 std::uint64_t bytes{},padded{},operations{},samples{};
 std::array<std::uint64_t,6> intervals{};
 std::vector<std::uint64_t> latency;
 double rate() const { return static_cast<double>(bytes)/60; }
 Json statistics() {
  std::ranges::sort(latency);
  if (latency.empty()) throw std::runtime_error("unmet storage interval: no verified GPU completions");
  const auto percentile=[&](unsigned p){return latency[(latency.size()-1)*p/100];};
  return {{"useful",bytes},{"padded",padded},{"operations",operations},{"images",samples},{"verified_per_10s",intervals},{"bytes_per_second",rate()},
    {"warm_file_registrations",registrations},{"warm_status_allocations",allocations},{"status_bytes",status_bytes},{"thread_cpu_ns",cpu},{"cpu_cores",cpu/60e9},{"Gb_per_second",rate()*8e-9},{"GB_per_second",rate()*1e-9},
    {"peak_submitted_bytes",peak_bytes},{"peak_submitted_requests",depth},{"capacity_waits",waits},{"gpu_verified",verified},
    {"gpu_launches",launches},{"p50_us",percentile(50)},{"p95_us",percentile(95)},{"p99_us",percentile(99)},{"max_us",latency.back()}};
 }
};
struct Measurement {
 gpu::DeviceDmaPool* source{};
 std::unique_ptr<FileDmaReader> reader;
 Json identity;
 fs::path controller;
 std::vector<TensorDraw> schedule;
 explicit Measurement(PhysicalDataset& fixture,unsigned drive) {
  const auto object=fixture.publish(drive,1);
  auto& pool=fixture.pool(drive%2);
  source=&pool;
  for (std::uint32_t i=0;i<object->membership().slots;++i) schedule.push_back({i});
  double best=0;
  for (const auto chunk:{65536U,262144U,1048576U,4194304U}) for (const auto depth:{1U,4U,8U,16U,32U}) {
   auto candidate=std::make_unique<FileDmaReader>(object,pool,"storage-bandwidth",DiskQueue{depth,chunk,false});
   const auto begin=Clock::now();
   std::uint64_t bytes=0,operations=0;
   for (unsigned batch=0;batch<4;++batch) {
    const auto result=candidate->probe(std::span(schedule).subspan(batch*32,32));
    REQUIRE(result.draws==32);
    bytes+=result.useful;
    operations+=result.physical;
   }
   const auto elapsed=std::chrono::duration<double>(Clock::now()-begin).count();
   const auto speed=bytes/elapsed;
   std::cout<<Json{{"sweep",drive},{"depth",depth},{"chunk",chunk},{"seconds",elapsed},{"useful",bytes},{"operations",operations}}.dump()<<'\n';
   if (speed>best) {
    best=speed;
    reader=std::move(candidate);
   }
  }
  REQUIRE(reader);
  identity=receipt(*reader,*object,pool);
  controller=fs::path(identity.at("targets").at(0).at("topology").get<std::string>()).parent_path().parent_path();
 }
 Json telemetry() const {
  Json result=Json::object();
  const auto read=[&](const fs::path& path){
   std::string text;
   if (std::getline(std::ifstream(path),text)) result[path.string()]=text;
  };
  read(controller/"state");
  read(fs::path(identity.at("targets").at(0).at("topology").get<std::string>())/"stat");
  std::error_code error;
  for (const auto& directory:fs::directory_iterator(controller,error))
   if (directory.path().filename().native().starts_with("hwmon")) read(directory.path()/"temp1_input");
  return result;
 }
 Window run(Clock::time_point start,bool shuffle,unsigned seed) {
  std::mt19937 rng(seed);
  auto draws=schedule;
  if (shuffle) std::shuffle(draws.begin(),draws.end(),rng);
  Window result;
  result.latency.reserve(32768);
  std::size_t position=0;
  std::this_thread::sleep_until(start);
  const auto resources=reader->resources();
  const auto cpu_start=thread_cpu_ns();
  while (Clock::now()<start+60s) {
   const auto issued=Clock::now();
   TensorRead report;
   do {
    const auto observed=source->progress();
    report=reader->probe(std::span(draws).subspan(position));
    if (!report.draws) {
     ++result.waits;
     if (!source->WaitProgress(observed)) throw std::runtime_error("DMA capacity lost");
    }
   } while (!report.draws);
   const auto completed=Clock::now();
   if (report.verified!=report.draws || report.cache_hits || !report.physical || report.cancellations) throw std::runtime_error("unmet storage interval: grant pressure, reuse or unverified transfer");
   position+=report.draws;
   if (position==draws.size()) {
    position=0;
    if (shuffle) std::shuffle(draws.begin(),draws.end(),rng);
   }
   if (completed>=start+60s) break;
   result.latency.push_back(std::chrono::duration_cast<std::chrono::microseconds>(completed-issued).count());
   result.intervals[(completed-start)/10s]+=report.useful;
   result.bytes+=report.useful;
   result.padded+=report.padded;
   result.samples+=report.draws;
   result.operations+=report.physical;
   result.peak_bytes=std::max(result.peak_bytes,report.peak_bytes);
   result.depth=std::max<std::uint64_t>(result.depth,report.peak_depth);
   result.verified+=report.verified;
   result.launches+=report.verification_batches;
  }
  result.cpu=thread_cpu_ns()-cpu_start;
  const auto after=reader->resources();
  if (after!=resources) throw std::runtime_error("warm disk DMA resources changed");
  result.registrations=after.registrations-resources.registrations;
  result.allocations=after.status_allocations-resources.status_allocations;
  result.status_bytes=after.status_bytes;
  return result;
 }
};
TEST_CASE("Completed GPU tensor bandwidth over matched sequential and shuffled windows","[dma_throughput]") {
 PhysicalDataset fixture;
 std::vector<Measurement> drives;
 drives.reserve(4);
 for (unsigned drive=0;drive<4;++drive) drives.emplace_back(fixture,drive);
 for (bool shuffle:{false,true}) for (unsigned cohort=0;cohort<=4;++cohort) {
  const unsigned first=cohort==4?0:cohort;
  const unsigned count=cohort==4?4:1;
  std::array<std::array<double,3>,5> rates{};
  for (unsigned i=first;i<first+count;++i) {
   auto& target=drives[i];
   for (unsigned warm=0;warm<20;++warm) REQUIRE(target.reader->probe(target.schedule).draws>0);
   std::cout<<target.identity.dump()<<'\n';
  }
  for (unsigned window=0;window<3;++window) {
   std::vector<std::future<Window>> samples;
   Json before=Json::array();
   for (unsigned i=first;i<first+count;++i) before.push_back(drives[i].telemetry());
   const auto start=Clock::now()+100ms;
   for (unsigned i=first;i<first+count;++i)
    samples.emplace_back(std::async(std::launch::async,&Measurement::run,&drives[i],start,shuffle,window*4+i));
   std::array<double,2> gpu_rates{};
   for (unsigned i=first;i<first+count;++i) {
    auto sample=samples[i-first].get();
    rates[i][window]=sample.rate();
    rates[4][window]+=sample.rate();
    gpu_rates[i%2]+=sample.rate();
    std::cout<<Json{{"drive",i},{"window",window},{"concurrency",count},{"shuffle",shuffle},{"seconds",60},{"before",before.at(i-first)},
      {"after",drives[i].telemetry()},{"completions",sample.statistics()}}.dump()<<'\n';
    CHECK(sample.rate()>=1500000000.0);
   }
   std::cout<<Json{{"window",window},{"concurrency",count},{"shuffle",shuffle},{"gpu_bytes_per_second",gpu_rates},{"aggregate",rates[4][window]}}.dump()<<std::endl;
   CHECK(rates[4][window]>=count*1500000000.0);
  }
  for (unsigned i=0;i<rates.size();++i) {
   if (i<4 && (i<first || i>=first+count)) continue;
   std::ranges::sort(rates[i]);
   std::cout<<Json{{"drive",i==4?"aggregate":std::to_string(i)},{"concurrency",count},{"shuffle",shuffle},{"median_bytes_per_second",rates[i][1]}}.dump()<<'\n';
  }
 }
}
}  // namespace
}  // namespace mmltk::backend::data
