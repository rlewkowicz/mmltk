#include <optional>
#include "src/backend/data/compiled/compiled_file_utils.h"
#include "src/backend/data/compiled/compiled_migration.h"
#include "src/backend/data/loading/dataset_index_schedule.h"
#include "src/backend/data/loading/dataset_loader.h"
#include "src/backend/data/loading/file_dma_reader.h"
#include "src/backend/data/tests/test_fixture.h"
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/test_support/filesystem_test_utils.hpp"
#include <catch2/catch_test_macros.hpp>
#include <cuda_runtime.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <vector>
namespace mmltk::backend::data {
namespace {
namespace gpu=frameworks::gpu;
TEST_CASE("Discarded compact epochs return every unused writer and align following rows","[data][dma_consumers]") {
 const mmltk::testsupport::ScopedTempDir root("compact-epochs");
 const testsupport::FixtureSpec spec{.root_dir=(root.path()/"input").string(),.width=11,.height=7,.num_images=4,.background_images=2};
 testsupport::create_compiled_fixture(spec,false);
 auto* pool=gpu::DeviceDmaSession::Application().Find(0);
 REQUIRE(pool);
 pool->context().Bind();
 const auto odd=CompiledSourceReader::legacy_request(11*7*12);
 REQUIRE(odd.valid());
 REQUIRE(odd.key.useful_bytes==924);
 {
  auto preceding=pool->Reserve(odd);
  REQUIRE(preceding);
  auto following=pool->Reserve(CompiledSourceReader::legacy_request(12*7*12));
  REQUIRE(following);
  REQUIRE(following.grant().arena_offset()%16==0);
 }
 DatasetLoader loader({.compiled_path=testsupport::compiled_bin_path(spec),.batch_size=1,.shuffle=false,.prefetch_factor=4,.loading=data_loading_options(SourceTransfer::H2d)});
 loader.begin_epoch();
 loader.synchronize();
 auto schedule=std::make_shared<DatasetIndexSchedule>();
 schedule->image_indices={0};
 loader.begin_epoch(schedule);
 loader.synchronize();
 loader.begin_epoch(schedule,1);
 loader.synchronize();
 Batch empty;
 REQUIRE_FALSE(loader.next_batch(empty));
 std::array<gpu::DeviceDmaPool::Lease,gpu::kDmaSlots> all;
 for (auto& lease:all) {
  lease=pool->Reserve(CompiledSourceReader::legacy_request(gpu::kDmaSlotBytes));
  REQUIRE(lease);
 }
}
TEST_CASE("Physical 2016-square donor pairs replan a displaced clean tail","[data][dma_consumers][dma_slots]") {
 const mmltk::testsupport::ScopedTempDir root("physical-split-tail");
 const auto run=[&](bool raw) {
  testsupport::PhysicalTargets targets(raw,root.path());
  const testsupport::FixtureSpec spec{.root_dir=(root.path()/"input").string(),.width=2016,.height=2016,.num_images=4,.background_images=2};
  testsupport::create_compiled_fixture(spec,false);
  const auto source=CompiledDataset::open(targets.publish(testsupport::compiled_bin_path(spec),root.path()/"physical"));
  auto* pool=gpu::DeviceDmaSession::Application().Find(0);
  REQUIRE(pool);
  pool->context().Bind();
  CompiledSourceReader reader(source,*pool,data_loading_options(SourceTransfer::DmaRequired));
  auto reservation=pool->ReserveCapture(1);
  gpu::ImageStream stream(pool->context());
  const auto native=reinterpret_cast<cudaStream_t>(stream.native_handle());
  const std::array draws{TensorDraw{2},TensorDraw{3}};
  {
   std::array<gpu::DeviceDmaPool::Lease,9> clear;
   for (auto& lease:clear) { lease=pool->Reserve(CompiledSourceReader::legacy_request(gpu::kDmaSlotBytes)); REQUIRE(lease); }
  }
  auto prefix=pool->Reserve(CompiledSourceReader::legacy_request(3145728U));
  REQUIRE(prefix);
  reader.prefetch(std::span(draws).first(1));
  prefix={};
  reader.together(draws,native,[](std::span<const CompiledSlice> rows) {
   REQUIRE(rows.size()==2);
   REQUIRE(rows[0].fragments[4]);
   REQUIRE(rows[1].fragments[4]);
   CHECK(rows[0].fragments[4]!=rows[1].fragments[4]);
  });
  stream.Synchronize();
 };
 SECTION("authorized file") { run(false); }
 SECTION("enrolled raw") { run(true); }
}
TEST_CASE("Independent 2048-square lanes shrink before a capture reservation","[data][dma_consumers][dma_slots]") {
 const mmltk::testsupport::ScopedTempDir root("independent-source-prefix");
 const testsupport::FixtureSpec spec{.root_dir=(root.path()/"input").string(),.width=2048,.height=2048,.num_images=2,.background_images=1};
 testsupport::create_compiled_fixture(spec,false);
 const auto source=CompiledDataset::open(testsupport::compiled_bin_path(spec));
 auto* pool=gpu::DeviceDmaSession::Application().Find(0);
 REQUIRE(pool);
 pool->context().Bind();
 auto reservation=pool->ReserveCapture(1);
 CompiledSourceReader reader(source,*pool,data_loading_options(SourceTransfer::H2d));
 gpu::ImageStream stream(pool->context());
 auto native=reinterpret_cast<cudaStream_t>(stream.native_handle());
 const std::array rows{TensorDraw{1},TensorDraw{0}};
 unsigned visited{};
 const auto consume=[&](std::span<const CompiledSlice> slices) {
  REQUIRE(slices.size()==1);
  CHECK(slices.front().sample==rows[visited].sample);
  ++visited;
 };
 REQUIRE(reader.prefix(rows,native,consume)==1);
 REQUIRE(reader.prefix(std::span(rows).last(1),native,consume)==1);
 REQUIRE(visited==2);
 REQUIRE_THROWS_AS(reader.together(rows,native,consume),std::invalid_argument);
 stream.Synchronize();
}
static void check_ranged_epochs(std::optional<bool> backend) {
 const mmltk::testsupport::ScopedTempDir root("compiled-range-consumers");
 const testsupport::FixtureSpec spec{.root_dir=(root.path()/"input").string(),.width=1024,.height=1024,.num_images=4,.background_images=2};
 testsupport::create_compiled_fixture(spec,false);
 const auto original=testsupport::compiled_bin_path(spec);
 const auto volume=root.path()/"objects";
 REQUIRE(std::filesystem::create_directory(volume));
 const auto output=root.path()/"dataset";
 const std::array splits{CompiledSplitSource{"train",original}};
 std::optional<testsupport::PhysicalTargets> targets;
 if (backend) {
  targets.emplace(*backend,root.path());
  REQUIRE(targets->publish(original,output)==output/"train.bin");
 } else {
 const auto publication=migrate_compiled_dataset(splits,output,{.format=CompileFormat::Tensor13,.shards=1,.destinations={volume.string()}});
 REQUIRE(publication.images==4);
 }
 CompiledSources sources;
 REQUIRE(sources.enumerate(output).size()==1);
 auto source=std::make_shared<CompiledDataset>(CompiledDataset::open(sources.select(output/"train.bin")));
 sources.require_unchanged();
 REQUIRE(source->header().image_stride>gpu::kDmaSlotBytes);
 auto* parent=gpu::DeviceDmaSession::Application().Find(0);
 REQUIRE(parent);
 parent->context().Bind();
 const auto backing=parent->backing();
 const auto stride=source->header().image_stride;
 const auto elements=stride/sizeof(float);
 const auto old=CompiledDataset::open(original);
 REQUIRE_THROWS(CompiledSourceReader(old,*parent,data_loading_options(SourceTransfer::DmaRequired)));
 const CompiledSourceReader compatible(old,*parent,{});
 CHECK(compatible.actual()==SourceTransfer::H2d);
 CHECK_FALSE(compatible.reason().empty());
 if (backing.kind==gpu::SourceBacking::CudaAllocation)
  REQUIRE_THROWS(CompiledSourceReader(*source,*parent,data_loading_options(SourceTransfer::DmaRequired)));
 DatasetLoader::Config config{.source=source,.batch_size=2,.shuffle=false,.prefetch_factor=2,.loading=data_loading_options(SourceTransfer::H2d)};
 if (backend) {
  CompiledSourceReader automatic(*source,*parent,{});
  REQUIRE(automatic.actual()==SourceTransfer::DmaRequired);
  std::stop_source pressure;
  DiskQueue queue{};
  queue.observation.context=&pressure;
  queue.observation.issued=[](void* state,const TensorRead& issued,std::chrono::nanoseconds) noexcept {
   if (!issued.draws) static_cast<std::stop_source*>(state)->request_stop();
  };
  CompiledSourceReader strict(*source,*parent,data_loading_options(SourceTransfer::DmaRequired),queue);
  gpu::ImageStream trial(parent->context());
  const auto command=reinterpret_cast<cudaStream_t>(trial.native_handle());
  const std::array demand{TensorDraw{3},TensorDraw{1},TensorDraw{3}};
  {
   std::array<gpu::DeviceDmaPool::Lease,gpu::kDmaSlots> blocked;
   for (auto& lease:blocked) {
    lease=parent->Reserve(CompiledSourceReader::legacy_request(gpu::kDmaSlotBytes));
    REQUIRE(lease);
   }
   REQUIRE_THROWS_AS(strict.together(demand,command,[](auto){FAIL("unadmitted source exposed");},pressure.get_token()),ReadCancelled);
  }
  strict.prefetch(std::span(demand).first(1));
  strict.together(demand,command,[&](std::span<const CompiledSlice> slices) {
   REQUIRE(slices.size()==3);
   REQUIRE(slices.front().fragments[0]==slices.back().fragments[0]);
   REQUIRE(slices.front().fragments[1]==slices.back().fragments[1]);
   CHECK(slices[1].fragments[0]!=slices.front().fragments[0]);
  });
  trial.Synchronize();
  config.loading=data_loading_options(SourceTransfer::DmaRequired);
 }
 DatasetLoader loader(config);
 REQUIRE(loader.reader().actual()==config.loading.source_transfer);
 auto schedule=std::make_shared<DatasetIndexSchedule>();
 schedule->image_indices={3,1,3};
 gpu::ImageStream stream(parent->context());
 auto native=reinterpret_cast<cudaStream_t>(stream.native_handle());
 float* target=nullptr;
 REQUIRE(cudaMalloc(&target,3*stride)==cudaSuccess);
 std::unique_ptr<float,decltype(&cudaFree)> retained(target,&cudaFree);
 std::vector<float> result(3*elements);
 for (unsigned epoch=0;epoch<2;++epoch) {
  loader.begin_epoch(schedule);
  Batch first,tail;
  REQUIRE(loader.next_batch(first));
  REQUIRE(loader.next_batch(tail));
  REQUIRE(first.ranges==&loader.reader());
  REQUIRE(first.device_images==nullptr);
  REQUIRE(first.has_images());
  REQUIRE(first.num_images==2);
  REQUIRE(tail.num_images==1);
  REQUIRE(first.annotations(0).labels.size()==source->annotations(3).labels.size());
  REQUIRE(first.annotations(1).labels.empty());
  REQUIRE(loader.reader().backing()==backing);
  if (epoch) loader.stop_workers();
  const auto read=[&](Batch& batch,std::size_t first_row) {
   loader.handoff_batch(batch,native);
   batch.ranges->images({batch.image_indices,batch.num_images},native,[&](std::size_t row,const CompiledSlice& slice) {
    REQUIRE(slice.sample==schedule->image_indices[first_row+row]);
    CHECK(slice.row_stride==spec.width*sizeof(float));
    CHECK(slice.plane_stride==slice.row_stride*spec.height);
    CHECK(slice.contiguous()==nullptr);
    CHECK(slice.fragments[0]!=slice.fragments[1]);
    CompiledSourceReader::copy_output(slice,{target+(first_row+row)*elements,elements},native);
   });
   loader.release_batch(batch,native);
  };
  read(tail,2);
  read(first,0);
  stream.Synchronize();
  loader.synchronize();
  REQUIRE(cudaMemcpy(result.data(),target,3*stride,cudaMemcpyDeviceToHost)==cudaSuccess);
  for (std::size_t i=0;i<schedule->image_indices.size();++i)
   CHECK(std::memcmp(result.data()+i*elements,old.image_pixels(schedule->image_indices[i]),stride)==0);
 }
 std::stop_source stopped;
 stopped.request_stop();
 auto& reader=loader.reader();
 bool entered=false;
 REQUIRE_THROWS(reader.images(schedule->image_indices,native,[&](std::size_t,const CompiledSlice&){entered=true;},stopped.get_token()));
 CHECK_FALSE(entered);
 if (backend && !*backend) {
  const auto member=source->object()->manifest().paths.front();
  std::filesystem::rename(member,member.string()+".removed");
  REQUIRE_THROWS(reader.require_available());
  REQUIRE_THROWS(reader.images(schedule->image_indices,native,[&](std::size_t,const CompiledSlice&){entered=true;}));
  CHECK_FALSE(entered);
 }
 CHECK(parent->backing()==backing);
}
TEST_CASE("Ranged image leases retain order across held tails, repeated draws and stop", "[data][compiled_consumers]") { check_ranged_epochs(std::nullopt); }
TEST_CASE("Ranged image leases preserve held tails and recover from pressure on physical storage","[data][dma_consumers]") {
 SECTION("authorized file") { check_ranged_epochs(false); }
 SECTION("enrolled raw") { check_ranged_epochs(true); }
}
}
}  // namespace mmltk::backend::data
