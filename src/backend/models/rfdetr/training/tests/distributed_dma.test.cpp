#include "src/backend/ml/torch/tests/catch_support.h"
#include "distributed_launch.h"
#include "session_fixture.h"
#include "src/entrypoints/cli/tests/support/cli_path.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include "src/common/system/pcie_path.h"
#include "src/common/io/file_digest.h"
#include "src/frameworks/gpu/memory/dma_capability.h"
#include <algorithm>
#include <bit>
#include <limits>
#include <vector>
#include "src/frameworks/gpu/image/image_buffer.h"
#include "src/frameworks/gpu/image/image_source_binding.h"
#include "src/frameworks/gpu/image/image_workspace.h"
#include "src/frameworks/gpu/image/image_pixel_history.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/test_support/cuda_test_utils.hpp"
#include "src/test_support/filesystem_test_utils.hpp"
#include <catch2/generators/catch_generators.hpp>
#include <nlohmann/json.hpp>
#include <torch/types.h>
#include <torch/csrc/distributed/c10d/FileStore.hpp>
#include <array>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <set>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

namespace {
namespace r=mmltk::backend::models::rfdetr;
namespace gpu=mmltk::frameworks::gpu;
namespace tc=mmltk::backend::ml::cuda;
namespace support=mmltk::testsupport;
using r::TrainingTransport;
using nlohmann::json;
using Clock=std::chrono::steady_clock;
using Lease=gpu::DeviceDmaPool::Lease;
constexpr gpu::DmaCompletion visible{.original=true,.visible=true,.valid_payload=true};
std::array<int,2> devices() {
 const auto count=support::checked_cuda_device_count();
 if (count<2) SKIP("two physical GPUs are required for distributed publication");
 auto selected=r::testsupport::selected_devices(count);
 for(auto ordinal:selected) {
  auto* pool=gpu::DeviceDmaSession::Application().Find(ordinal);
  REQUIRE(pool);
  const auto verified=pool->Recheck();
  INFO(verified.reason);
  REQUIRE(verified.state==gpu::DmaState::CheckPending);
  REQUIRE(verified.slot_count==10);
  REQUIRE(verified.slot_bytes==11059200);
 }
 return selected;
}
gpu::DmaRequest frame(unsigned width,unsigned height,std::uint64_t generation=1) {
 const auto bytes=width*height*3;
 return {.key={.generation=generation,.useful_bytes=bytes},
  .view={{gpu::SourceLayout::Packed,gpu::SourceChannels::Rgb,gpu::SourceElement::U8,width,height,3*width},0,bytes},
  .padded_bytes=gpu::kDmaSlotBytes,.producer=gpu::DmaProducer::Cuda};
}
std::shared_ptr<gpu::DmaImageRead> initialized(gpu::DeviceDmaPool& pool,const gpu::DmaRequest& request,unsigned char value) {
 pool.context().Bind();
 auto write=pool.Reserve(request);
 REQUIRE(write);
 const auto access=write.TrySubmitDeferred();
 REQUIRE(access);
 REQUIRE(cuMemsetD8(access->address,value,request.key.useful_bytes)==CUDA_SUCCESS);
 REQUIRE(cuCtxSynchronize()==CUDA_SUCCESS);
 return gpu::DmaImageRead::Retain<gpu::DmaImageRead>(&pool,write.PublishAndRead(visible),access->address);
}
void rank_case(bool paired,TrainingTransport transport,std::string scenario,bool success=true) {
 const auto selected=devices();
 const support::ScopedTempDir root("distributed-dma");
 auto workers=r::testsupport::start_distributed_workers(root.path()/"session",selected,scenario,paired,transport);
 REQUIRE(workers.size()==(paired?4:2));
 for (auto& worker:workers) {
  const auto result=worker.get();
  INFO(result.output);
  CHECK_FALSE(result.setup_failure);
  REQUIRE(WIFEXITED(result.status));
  CHECK(WEXITSTATUS(result.status)==(success?0:1));
  if (!success) CHECK(result.output.contains("failed: "+scenario));
 }
}
TEST_CASE("Guarded interprocess publications retain all ranks, scalar flags and exact odd bytes","[dma_distributed][nccl]") {
 const bool paired=GENERATE(false,true);
 const auto route=GENERATE(TrainingTransport::CudaStore,TrainingTransport::VulkanTransfer);
 CAPTURE(route,paired);
 rank_case(paired,route,"publication");
}
TEST_CASE("Native four-rank communication remains an explicit comparison","[dma_distributed][nccl][native_multi_rank]") {
 rank_case(true,TrainingTransport::NativeMultiRank,"publication");
}
TEST_CASE("Lost, stale and withheld card turns preserve custody through real worker failure","[dma_distributed][dma_fault]") {
 using Mode=r::testsupport::FailureMode;
 using Phase=r::detail::CardPhase;
 const auto edge=GENERATE(std::pair{Mode::Stale,Phase::Contribution},std::pair{Mode::Stale,Phase::Consumed},
  std::pair{Mode::Stale,Phase::Result},std::pair{Mode::Stale,Phase::Released},std::pair{Mode::Stale,Phase::Drained},
  std::pair{Mode::Withhold,Phase::Released},std::pair{Mode::Death,Phase::Consumed},std::pair{Mode::Stall,Phase::Released},
  std::pair{Mode::Blocked,Phase::Released});
 CAPTURE(edge.first,edge.second);
 namespace process=mmltk::frameworks::process;
 const int count=support::checked_cuda_device_count();
 if (count<2) SKIP("two physical GPUs required for worker death");
 const auto selected=r::testsupport::selected_devices(count);
 const support::ScopedTempDir root("dma-worker-death");
 // A standalone application owns the deliberately poisoned session. Other
 // cases never observe a reopened or reset copy of its physical control.
 process::ArgvBuffer argv({MMLTK_DISTRIBUTED_TRAINING_WORKER,"fault-owner",(root.path()/"session").string(),
                          std::to_string(selected[0]),std::to_string(selected[1]),std::to_string(static_cast<int>(edge.first)),std::to_string(static_cast<int>(edge.second))});
 const auto result=process::run_captured_child_process("training-death","standalone training owner",[&](int output,int errors) {
  process::prepare_captured_output_child(output,errors);
  ::execv(argv.program(),argv.data());
  process::fail_child_setup(errors,process::ChildSetupStage::Exec);
 },{},std::chrono::seconds(180),-1,true);
 INFO(result.output);
 REQUIRE(WIFEXITED(result.status));
 CHECK(WEXITSTATUS(result.status)==0);
}
TEST_CASE("Production standalone and application-owned launchers supervise nested training ranks","[training][dma_distributed][dma_launcher]") {
 namespace process=mmltk::frameworks::process;
 const auto count=support::checked_cuda_device_count();
 if (count<2) SKIP("two CUDA devices required for nested launcher admission");
 const auto selection=r::testsupport::selected_devices(count);
 const std::string scenario=GENERATE("standalone","nested","startup","cancel","rank-death","parent-loss");
 CAPTURE(scenario);
 const support::ScopedTempDir directory("nested-physical-training");
 auto request=r::testsupport::prepare_training_family(directory.path(),"rf-detr-femto").second;
 request.output_dir=directory.path()/"run";
 request.device_ids.assign(selection.begin(),selection.end());
 request.worker_devices={selection[0],selection[0],selection[1],selection[1]};
 request.batch_size=request.val_batch_size=4;
 request.epochs=scenario=="standalone" || scenario=="nested" ? 1 : 4;
 request.lanes=1;
 if (scenario=="startup") request.train_compiled_path=directory.path()/"missing-training.bin";
 process::ArgvBuffer command({MMLTK_DISTRIBUTED_TRAINING_WORKER,"launcher-owner",support::mmltk_cli_path(),scenario,r::encode_train_request_json(request)});
 const auto result=process::run_captured_child_process("training-launcher","isolated application owner",[&](int output,int errors){
  process::prepare_captured_output_child(output,errors);
  ::execv(command.program(),command.data());
  process::fail_child_setup(errors,process::ChildSetupStage::Exec);
 },{},std::chrono::minutes(10),-1,true);
 INFO(result.output);
 REQUIRE_FALSE(result.setup_failure);
 REQUIRE(WIFEXITED(result.status));
 CHECK(WEXITSTATUS(result.status)==0);
}
namespace system_api=mmltk::common::system;
void verify_latency(const json& sample,std::uint64_t turns) {
 REQUIRE(sample.at("count")==turns);
 std::uint64_t previous=1;
 for (auto key:{"p50","p95","p99","max"}) {
  REQUIRE(sample.at(key).is_number_unsigned());
  const auto value=sample.at(key).get<std::uint64_t>();
  REQUIRE(value>=previous);
  previous=value;
 }
}
void verify_observation(const json& record,TrainingTransport route,bool sending,bool receiving,
                        std::uint64_t bytes,std::uint64_t turns) {
 REQUIRE(record.at("warmup")==20);
 REQUIRE(record.at("message_bytes")==bytes);
 REQUIRE(record.at("guards")==true);
 REQUIRE(record.at("epochs")==true);
 verify_latency(record.at("latency_ns"),turns);
 const auto& actual=record.at("observed");
 REQUIRE(actual.is_object());
 REQUIRE(actual.size()==static_cast<unsigned>(sending)+static_cast<unsigned>(receiving));
 for (const auto& [direction,enabled]:{std::pair{"send",sending},std::pair{"receive",receiving}}) {
  if (!enabled) continue;
  const auto& fact=actual.at(direction);
  const auto mask=fact.at("channel_mask").get<std::uint64_t>();
  REQUIRE(mask>=1);
  REQUIRE(mask<=3);
  CHECK(fact.at("channels")==std::popcount(mask));
  CHECK(fact.at("mechanism")==mmltk::frameworks::reflection::enum_name(route));
  CHECK(fact.at("protocol")=="Simple");
  CHECK(fact.at("turns")==turns);
  CHECK(fact.at("bytes")==turns*bytes);
 }
}
void verify_bracket(const json& bracket) {
 const auto first=bracket.at("first").get<unsigned>();
 const auto last=bracket.at("last").get<unsigned>();
 const auto turns=bracket.at("turns").get<unsigned>();
 REQUIRE(turns>=12);
 REQUIRE(last<=turns-8);
 REQUIRE(last>=first);
 REQUIRE(last-first>=4);
 const auto samples=bracket.at("samples").get<unsigned>();
 REQUIRE(samples>=3);
 REQUIRE(samples<=last-first+1);
}
system_api::PciePath verified_path(const json& record,const std::string& from,const std::string& to) {
 const auto& before=record.at("before");
 const auto& after=record.at("after");
 verify_bracket(before);
 verify_bracket(after);
 const auto& hops=before.at("hops");
 REQUIRE(hops==after.at("hops"));
 const auto route=system_api::pcie_route(from,to);
 REQUIRE(hops.is_array());
 REQUIRE(hops.size()==route.size());
 system_api::PciePath path;
 for (const auto& node:route) {
  const auto& reported=hops.at(path.hops.size());
  const auto pci=node.filename().string();
  REQUIRE(reported.at("pci")==pci);
  auto hop=system_api::negotiated_pcie_hop(pci,reported.at("width").get<unsigned>(),reported.at("gt_s").get<double>());
  REQUIRE(reported.at("generation")==hop.generation);
  REQUIRE(reported.at("one_way_B_s")==hop.bytes_per_second);
  path.bottleneck=std::min(path.bottleneck,hop.bytes_per_second);
  path.hops.push_back(std::move(hop));
 }
 return path;
}
TEST_CASE("Each loaded one-way path sustains the publication target","[dma_distributed][dma_p2p]") {
 const auto selected=devices();
 const auto route=GENERATE(TrainingTransport::CudaStore,TrainingTransport::VulkanTransfer);
 const std::string traffic=GENERATE("peer-forward","peer-reverse","peer-simultaneous");
 CAPTURE(route,traffic);
 const bool simultaneous=traffic=="peer-simultaneous";
 const support::ScopedTempDir root("dma-peer-window");
 const auto store=root.path()/"session";
 const auto application=mmltk::common::io::sha256_hex(mmltk::common::io::sha256_file(MMLTK_DISTRIBUTED_TRAINING_WORKER));
 const auto now=[] {return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count();};
 const auto started=now();
 auto workers=r::testsupport::start_distributed_workers(store,selected,traffic,false,route);
 REQUIRE(workers.size()==2);
 std::set<int> released;
 std::array<std::vector<json>,2> receipts;
 std::string runtime;
 for (unsigned rank=0;rank<workers.size();++rank) {
  const auto result=workers[rank].get();
  INFO(result.output);
  std::cout<<result.output<<std::flush;
  REQUIRE_FALSE(result.setup_failure);
  REQUIRE_FALSE(result.output_limit_exceeded);
  REQUIRE(WIFEXITED(result.status));
  REQUIRE(WEXITSTATUS(result.status)==0);
  REQUIRE(result.pid>0);
  REQUIRE(result.retired);
  const bool sending=simultaneous || (rank==0)==(traffic=="peer-forward");
  const bool receiving=simultaneous || !sending;
  auto& session=gpu::DeviceDmaSession::Application();
  auto* local=session.Find(selected[rank]);
  auto* peer=session.Find(selected[1-rank]);
  REQUIRE(local);
  REQUIRE(peer);
  const auto here=local->Recheck(),there=peer->Recheck();
  REQUIRE(here.state==gpu::DmaState::CheckPending);
  REQUIRE(there.state==gpu::DmaState::CheckPending);
  const auto& from=receiving?there.identity:here.identity;
  const auto& to=receiving?here.identity:there.identity;
  auto& events=receipts[rank];
  std::istringstream lines(result.output);
  for(std::string line;std::getline(lines,line);) {
   auto record=json::parse(line,nullptr,false);
   if (!record.is_object() || !record.value("event","").starts_with("dma.peer.")) continue;
   REQUIRE(record.at("rank")==rank);
   REQUIRE(record.at("pid")==result.pid);
   REQUIRE(record.at("session")==store.string());
   REQUIRE(record.at("package")==here.identity.package);
   REQUIRE(record.at("application")==application);
   REQUIRE(record.at("boot")==here.identity.boot);
   REQUIRE(record.at("trial")==here.identity.trial);
   REQUIRE(record.at("local_uuid")==here.identity.gpu_uuid);
   REQUIRE(record.at("backing_epoch")==local->backing().epoch);
   REQUIRE(record.at("peer_epoch")==peer->backing().epoch);
   if (runtime.empty()) {
    runtime=record.at("runtime").get<std::string>();
    REQUIRE(runtime==mmltk::common::io::sha256_hex(mmltk::common::io::parse_sha256_hex(runtime)));
   }
   REQUIRE(record.at("runtime")==runtime);
   REQUIRE(record.at("sender_uuid")==from.gpu_uuid);
   REQUIRE(record.at("receiver_uuid")==to.gpu_uuid);
   REQUIRE(record.at("from")==from.pci);
   REQUIRE(record.at("to")==to.pci);
   REQUIRE(record.at("traffic")==traffic);
   REQUIRE(record.at("simultaneous")==simultaneous);
   events.push_back(std::move(record));
  }
  REQUIRE(events.size()==5);
  REQUIRE(events.front().at("event")=="dma.peer.control");
  verify_observation(events.front(),route,sending,receiving,4,128);
  std::uint64_t prior{};
  auto previous=started;
  for (unsigned run=0;run<3;++run) {
   const auto& record=events[run+1];
   REQUIRE(record.at("event")=="dma.peer.window");
   REQUIRE(record.at("window")==run);
   REQUIRE(record.at("acknowledged")==true);
   const auto path=verified_path(record,from.pci,to.pci);
   const auto start=record.at("start_ns").get<std::int64_t>();
   const auto end=record.at("end_ns").get<std::int64_t>();
   REQUIRE(start>previous);
   REQUIRE(end<=now());
   REQUIRE(end-start>=60000000000LL);
   REQUIRE(record.at("elapsed_ns")==end-start);
   previous=end;
   prior+=20+record.at("before").at("turns").get<std::uint64_t>();
   REQUIRE(record.at("first_turn")==prior+1);
   const auto last=record.at("last_turn").get<std::uint64_t>();
   REQUIRE(last>prior);
   const auto turns=last-prior;
   constexpr std::uint64_t bytes=32ULL<<20;
   REQUIRE(turns<=std::numeric_limits<std::uint64_t>::max()/bytes);
   verify_observation(record,route,sending,receiving,bytes,turns);
   prior=last+record.at("after").at("turns").get<std::uint64_t>();
   if (!receiving) {
    REQUIRE_FALSE(record.contains("useful_completed_bytes"));
    REQUIRE_FALSE(record.contains("verified_B_s"));
    continue;
   }
   const auto useful=turns*bytes;
   const double rate=useful*1e9/(end-start);
   REQUIRE(record.at("useful_completed_bytes")==useful);
   REQUIRE(record.at("one_way_B_s")==path.bottleneck);
   REQUIRE(record.at("target_B_s")==path.target());
   REQUIRE(record.at("verified_B_s")==rate);
   CHECK(record.at("pass")==true);
   CHECK(rate>=path.target());
  }
  REQUIRE(events.back().at("event")=="dma.peer.release");
  REQUIRE(events.back().at("windows")==3);
  REQUIRE(events.back().at("final_turn")==prior);
  REQUIRE(events.back().at("released")==true);
  REQUIRE(released.insert(result.pid).second);
 }
 REQUIRE(released.size()==2);
 for (unsigned index=0;index<4;++index) {
  const auto& a=receipts[0][index];
  const auto& b=receipts[1][index];
  for (const auto* sending:{&a,&b}) {
   if (!sending->at("observed").contains("send")) continue;
   const auto& receiving=sending==&a?b:a;
   REQUIRE(sending->at("observed").at("send")==receiving.at("observed").at("receive"));
  }
  if (!index) continue;
  REQUIRE(a.at("first_turn")==b.at("first_turn"));
  REQUIRE(a.at("last_turn")==b.at("last_turn"));
  const auto common_start=std::max(a.at("start_ns").get<std::int64_t>(),b.at("start_ns").get<std::int64_t>());
  const auto common_end=std::min(a.at("end_ns").get<std::int64_t>(),b.at("end_ns").get<std::int64_t>());
  REQUIRE(common_end-common_start>=60000000000LL);
  auto hops=b.at("before").at("hops");
  if (simultaneous) std::reverse(hops.begin(),hops.end());
  REQUIRE(a.at("before").at("hops")==hops);
 }
}
TEST_CASE("Paired jobs preserve capture windows, held display readers and shared admission","[dma_distributed][dma_slots]") {
 const auto selected=devices();
 auto& pool=*gpu::DeviceDmaSession::Application().Find(selected[0]);
 auto reservation=pool.ReserveCapture(3,1,1);
 auto request=frame(432,432);
 request.producer=gpu::DmaProducer::Desktop;
 request.producer_epoch=pool.BeginProducer();
 auto live=initialized(pool,request,7);
 auto held=pool.AcquireDisplay(live->lease.grant().ticket);
 REQUIRE(held);
 const support::ScopedTempDir root("distributed-live");
 auto ready=c10::make_intrusive<c10d::FileStore>((root.path()/"draws").string(),5);
 auto workers=r::testsupport::start_distributed_workers(root.path()/"session",selected,"active-capture",true);
 ready->wait({"draw/0","draw/1","draw/2","draw/3"},std::chrono::seconds(120));
 for (unsigned i=0;i<20;++i) {
  request.key.generation++;
  live=initialized(pool,request,static_cast<unsigned char>(i));
  REQUIRE(live);
  auto check=pool.Latest();
  REQUIRE(check);
  CHECK(check.grant().ticket==live->lease.grant().ticket);
 }
 ready->set("frames",std::vector<std::uint8_t>{1});
 for(auto& worker:workers) {
  const auto result=worker.get();
  INFO(result.output);
  REQUIRE(WIFEXITED(result.status));
  CHECK(WEXITSTATUS(result.status)==0);
 }
 CHECK(held.ready());
 held={};
 live.reset();
 CHECK(pool.WithdrawProducer(request.producer_epoch));
}

TEST_CASE("Peer RGB publication preserves known damage over nonadjacent physical generations","[.][dma_peer_image]") {
 const auto selected=devices();
 const int direction=GENERATE(0,1);
 const unsigned workload=GENERATE(0U,1U,2U,3U);
 auto& source=*gpu::DeviceDmaSession::Application().Find(selected[direction]);
 auto& target=*gpu::DeviceDmaSession::Application().Find(selected[1-direction]);
 target.context().Bind();
 gpu::DeviceDmaPool::PeerWriter peer(source,target);
 constexpr unsigned width=1920,height=1080,pitch=width*3,bytes=pitch*height;
 const auto request=frame(width,height);
 auto image=initialized(source,request,0);
 gpu::ImagePixelHistory history(source.context(),(bytes+4095U)&~4095U);
 const auto writer=tc::getStreamFromPool(true,tc::checked_device_index(source.context().device()));
 const auto receiver=tc::getStreamFromPool(true,tc::checked_device_index(target.context().device()));
 target.context().Bind();
 cudaEvent_t observation{};
 REQUIRE(cudaEventCreateWithFlags(&observation,cudaEventDisableTiming)==cudaSuccess);
 const auto ns=[](auto start){return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now()-start).count();};
 for (bool known:{false,true}) {
  struct Prior {
   std::shared_ptr<gpu::DmaImageRead> image;
   gpu::ImageWorkspaceContent content;
   gpu::DmaTicket ticket;
  };
  std::array<Prior,gpu::kDmaSlots> slots{};
  std::set<unsigned> indices;
  for (auto& prior:slots) {
   prior.image=initialized(target,request,255);
   indices.insert(prior.image->lease.grant().ticket.slot);
  }
  REQUIRE(indices.size()==gpu::kDmaSlots);
  gpu::ImageWorkspaceDamage damage;
  gpu::ImageWorkspaceContent before{};
  gpu::ImageWorkspaceRegion previous{};
  constexpr gpu::ImageWorkspaceRegion entire{0,0,width,height};
  std::uint64_t metadata{},dispatch{},synchronization{},moved{},latency{},retained{};
  constexpr unsigned frames=40;
  for (unsigned i=0;i<frames;++i) {
   source.context().Bind();
   const unsigned x=workload==2?(i*47)%(width-200):128;
   const gpu::ImageRegion patch=workload==3 ? gpu::ImageRegion{0,0,width,height} :
     gpu::ImageRegion{x,23,workload==2?200U:8U,workload==2?height-23:8U};
   const unsigned value=workload?i+1:0;
   if (workload) {
    REQUIRE(history.Begin(*image,patch));
    REQUIRE(history.Finish(*image,[&](gpu::ImagePlaneView plane,std::uintptr_t stream){
     REQUIRE(cuMemsetD2D8Async(plane.data,plane.descriptor.pitch_bytes,static_cast<unsigned char>(value),patch.width*3,patch.height,
                              reinterpret_cast<CUstream>(stream))==CUDA_SUCCESS);
    }));
    REQUIRE(history.Original());
    retained=std::max<std::uint64_t>(retained,history.resident_bytes());
   }
   const gpu::ImageSourceBinding binding{.read=image,.view=request.view,
    .convert=[](gpu::ImagePlaneView,gpu::ImagePlaneView,std::uintptr_t){throw std::logic_error("unexpected peer conversion");}};
   gpu::ImagePlaneView clean;
   REQUIRE(binding.valid(&clean));
   REQUIRE(binding.sampleable());
   REQUIRE(clean.data==image->address);
   auto source_read=source.Acquire(image->lease.grant().ticket);
   if (!source_read) source_read=source.AcquireDisplay(image->lease.grant().ticket);
   REQUIRE(source_read);
   const auto read=source_read.TrySubmitDeferred();
   REQUIRE(read);
   const auto start=Clock::now();
   const gpu::ImageWorkspaceContent current{1+i/30,i+1};
   const gpu::ImageWorkspaceRegion changed{static_cast<int>(patch.x),static_cast<int>(patch.y),
     static_cast<int>(patch.x+patch.width),static_cast<int>(patch.y+patch.height)};
   const std::array regions{previous,changed};
   damage.Record(current,{.regions=workload?std::span<const gpu::ImageWorkspaceRegion>(regions):std::span<const gpu::ImageWorkspaceRegion>{},
     .full_image=workload==3 || i==23,.baseline=before});
   previous=changed;
   before=current;
   auto& slot=slots[(i*7)%slots.size()];
   auto& destination=*slot.image;
   const auto raw=destination.lease.grant().ticket;
   if (i==21) slot.ticket={};
   auto coverage=known && slot.ticket==raw ? damage.Since(slot.content,current,raw.slot+1):gpu::ImageWorkspaceCoverage{};
   if (i>=30 && i<40) CHECK(coverage.full_image);
   const auto updates=coverage.full_image ? std::span<const gpu::ImageWorkspaceRegion>(&entire,1) : coverage.regions;
   metadata+=ns(start);
   const auto submit=Clock::now();
   target.context().Bind();
   if (i==20) {
    auto delayed=target.AcquireDisplay(raw);
    REQUIRE(delayed);
    CHECK_FALSE(destination.lease.TryEdit());
   }
   REQUIRE(destination.lease.TryEdit());
   const auto write=destination.lease.TrySubmitDeferred();
   REQUIRE(write);
   REQUIRE(peer.Begin(destination.lease,write->address,bytes,receiver.stream()));
   receiver.synchronize();
   source.context().Bind();
   for (const auto& region:updates) {
    if (region.x2<=region.x1 || region.y2<=region.y1) continue;
    const unsigned row=(region.x2-region.x1)*3,rows=region.y2-region.y1;
    peer.WriteRows(source_read,region.y1*pitch+region.x1*3,pitch,row,rows,writer.stream());
    moved+=std::uint64_t{row}*rows;
   }
   peer.Publish(writer.stream());
   dispatch+=ns(submit);
   const auto wait=Clock::now();
   target.context().Bind();
   peer.Observe(receiver.stream(),observation);
   receiver.synchronize();
   source_read.Complete(visible);
   peer.Acknowledge();
   destination.lease=destination.lease.PublishAndRead(visible);
   REQUIRE(destination.lease);
   slot.content=current;
   slot.ticket=destination.lease.grant().ticket;
   CHECK(slot.ticket.generation!=raw.generation);
   CHECK_FALSE(target.Acquire(raw));
   synchronization+=ns(wait);
   latency+=ns(start);
   const auto options=torch::TensorOptions().device(tc::cuda_device(target.context().device())).dtype(at::kByte);
   auto pixels=torch::from_blob(reinterpret_cast<void*>(destination.address),{height,pitch},options);
   // Verify every byte on the receiver. No host image is a transfer source.
   REQUIRE(pixels.narrow(0,patch.y,patch.height).narrow(1,patch.x*3,patch.width*3).eq(value).all().item<bool>());
   REQUIRE(pixels.count_nonzero().item<std::int64_t>()==(workload?patch.width*patch.height*3:0));
   source.context().Bind();
   if (workload) REQUIRE(history.Undo(*image));
  }
  std::cout<<json{{"event","dma.peer.image"},{"known_damage",known},{"workload",workload},{"from",source.context().device()},
    {"to",target.context().device()},{"frames",frames},{"logical_bytes",std::uint64_t{frames}*bytes},{"transferred_bytes",moved},
    {"logical_B_s",frames*double(bytes)*1e9/latency},{"metadata_ns",metadata},{"dispatch_ns",dispatch},{"synchronization_ns",synchronization},
    {"comparison_ns",0},{"history_bytes",retained},{"latency_ns",latency}}.dump()<<std::endl;
 }
 target.context().Bind();
 REQUIRE(peer.Close());
 REQUIRE(cudaEventDestroy(observation)==cudaSuccess);
}
}  // namespace
