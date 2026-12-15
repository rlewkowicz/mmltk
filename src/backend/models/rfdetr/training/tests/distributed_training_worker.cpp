#include "training_gradient_fixture.h"
#include "distributed_launch.h"
#include "src/controller/services/training/train_process_client.h"
#include "src/common/system/cpu_affinity.h"
#include "src/backend/models/rfdetr/contract/training_artifacts.h"
#include "src/backend/models/rfdetr/contract/execution_plan.h"
#include "src/backend/models/rfdetr/contract/workflow_requests.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
#include "src/frameworks/gpu/cuda/cuda_error.h"
#include <torch/csrc/distributed/c10d/Store.hpp>
#include <torch/csrc/distributed/c10d/FileStore.hpp>
#include "src/common/io/scoped_fd.h"
#include <sys/wait.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <cerrno>
#include <cstdint>
#include <unistd.h>
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/backend/ml/cuda/torch_cuda_utils.h"
#include <chrono>
#include <cmath>
#include <filesystem>
#include <semaphore>
#include <csignal>
#include <array>
#include <string>
#include <string_view>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <fstream>
#include <iterator>
#include "src/backend/models/rfdetr/training/train.h"
namespace {
namespace gpu=mmltk::frameworks::gpu;
namespace services=mmltk::controller::services;
namespace r=mmltk::backend::models::rfdetr;
void verify_supervision(const r::TrainRequest& request, const r::TrainRunResult& result) {
 const int rank = request.distributed_rank;
 if (request.distributed_world_size != 2 || request.workers != 2 || request.batch_size != 1 ||
     r::training_rank_slice(request.batch_size, rank, request.distributed_world_size).count != (rank == 0 ? 1U : 0U))
  throw std::runtime_error("supervision requires one global image and an empty second rank");
 if (result.last_epoch != 0) throw std::runtime_error("supervision did not finish epoch zero");
 if (rank != 0) {
  if (!result.history.empty()) throw std::runtime_error("nonroot supervision rank returned history");
  return;
 }
 const auto mode = request.lane_configuration.mode;
 if (result.history.size() != (mode == r::TrainLaneMode::Independent ? 3U : 1U) || !std::isfinite(result.history.front().train_loss))
  throw std::runtime_error("rank zero returned incorrect supervision history or nonfinite loss");
 if (mode != r::TrainLaneMode::SharedGradients && result.checkpoint_path != std::filesystem::absolute(request.output_dir) / "session.json")
  throw std::runtime_error("rank zero returned the wrong supervision session: " + result.checkpoint_path.string());
}
void exercise_launcher(const char* cli,std::string_view scenario,const r::TrainRequest& request) {
 using Outcome=services::TrainProcessExitOutcome;
 auto* owner=scenario=="standalone" ? nullptr : &gpu::DeviceDmaSession::Application();
 std::array<gpu::DmaBacking,2> backing{};
 if (owner) for (unsigned i=0;i<2;++i) {
  auto* selected=owner->Find(request.device_ids.at(i));
  if (!selected || selected->capability().slot_count!=10 || selected->capability().slot_bytes!=11059200)
   throw std::runtime_error("missing physical source capacity");
  backing[i]=selected->backing();
 }
 auto process=services::TrainProcessClient::launch(request,cli,{}, {.source_memory=owner});
 auto [source,token]=services::TrainProcessStopSource::Mint();
 struct Observation {
  std::string_view scenario;
  services::TrainProcessClient* process;
  bool observed{},acted{};
  std::chrono::steady_clock::time_point action{};
 } observation{scenario,&process};
 const auto result=process.Run(std::move(token),{&observation,[](void* raw,const services::TrainProcessProgress& progress) noexcept {
  auto& state=*static_cast<Observation*>(raw);
  if (state.observed || !progress.sources.execution || progress.sources.execution->worker_plan.size()!=4) return;
  state.observed=true;
  state.action=std::chrono::steady_clock::now();
  const int launcher=state.process->process_group_id();
  if (launcher<=0) return;
  if (state.scenario=="cancel") state.acted=state.process->request_stop(false);
  if (state.scenario=="parent-loss") state.acted=::kill(launcher,SIGKILL)==0;
  if (state.scenario=="rank-death") try {
   const auto pid=std::to_string(launcher);
   std::ifstream children("/proc/"+pid+"/task/"+pid+"/children");
   std::array<int,4> ranks{};
   for (int& child:ranks) if (!(children>>child) || child<=0 || ::getpgid(child)!=launcher) return;
   state.acted=::kill(ranks[1],SIGKILL)==0;
  } catch (...) {}
 }});
 const auto& exit=result.terminal;
 if (scenario=="startup") {
  if (exit.outcome!=Outcome::Failed || !exit.error.contains("missing-training.bin"))
   throw std::runtime_error("lost startup failure: "+exit.error);
  return;
 }
 if (!observation.observed) throw std::runtime_error("missing four-rank attempt: "+exit.error);
 if (scenario=="standalone" || scenario=="nested") {
  if (exit.outcome!=Outcome::Succeeded) throw std::runtime_error("nested launcher failed: "+exit.error);
  if (owner) for (unsigned i=0;i<2;++i) {
   auto* selected=owner->Find(request.device_ids.at(i));
   if (!selected || !selected->available() || selected->backing()!=backing[i]) throw std::runtime_error("changed nested source backing");
  }
 } else {
  if (!observation.acted || std::chrono::steady_clock::now()-observation.action>std::chrono::seconds(30))
   throw std::runtime_error("missing bounded training cancellation");
  if (exit.outcome!=(scenario=="cancel"?Outcome::Cancelled:Outcome::Failed)) throw std::runtime_error("incorrect launcher terminal: "+exit.error);
  if (scenario!="cancel") for (int device:request.device_ids)
   if (owner->Find(device)->available()) throw std::runtime_error("unacknowledged application backing reopened");
  if (scenario=="rank-death" && !exit.error.contains("rank 1 signal 9 unreleased"))
   throw std::runtime_error("missing worker death cause: "+exit.error);
 }
}
void block_claim(const r::DistributedContext& group,const std::filesystem::path& store) {
 // A separate open file description prevents the real FileStore compareSet
 // from taking the rendezvous lock even in this same process.
 mmltk::common::io::ScopedFd lock(::open(store.c_str(),O_RDWR|O_CLOEXEC));
 mmltk::frameworks::process::acquire_file_lock(lock.get(),LOCK_EX,-1,"hold training rendezvous");
 const int relay=gpu::DeviceDmaSession::Application().result_descriptor();
 const std::int64_t started=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
 for (;;) {
  const auto sent=::send(relay,&started,sizeof(started),MSG_NOSIGNAL|MSG_DONTWAIT);
  if (sent==sizeof(started) || (sent<0 && errno==EINTR)) continue;
  if (sent<0 && (errno==EAGAIN || errno==EWOULDBLOCK)) break;
  throw std::runtime_error("cannot saturate the rank report channel");
 }
 std::fputs("rendezvous locked and report channel full\n",stderr);
 std::fflush(stderr);
 (void)r::claim_training_failure(group,{"",1,1,"model failure during blocked rendezvous"});
 throw std::runtime_error("blocked rendezvous unexpectedly admitted a claim");
}
void concurrent_draws(int device,int rank,const std::filesystem::path& rendezvous) {
 using Pool=gpu::DeviceDmaPool;
 auto& pool=*gpu::DeviceDmaSession::Application().Find(device);
 constexpr unsigned bytes=432*432*3;
 std::array<gpu::DmaRequest,3> requests;
 std::array<Pool::Lease,3> draws;
 for (std::size_t i=0;i<requests.size();++i)
  requests[i]={.key={.generation=static_cast<std::uint64_t>(rank+1),.sample=i+1,.useful_bytes=bytes},
   .view={{gpu::SourceLayout::Packed,gpu::SourceChannels::Rgb,gpu::SourceElement::U8,432,432,432*3},0,bytes},
   .padded_bytes=(bytes+4095U)&~4095U,.producer=gpu::DmaProducer::Cuda};
 for (;;) {
  const auto observed=pool.progress();
  const auto admission=pool.AcquireGroup(requests,draws);
  if (admission==Pool::Admission::Write) break;
  if (admission!=Pool::Admission::Pressure || !pool.WaitProgress(observed)) throw std::runtime_error("distributed draw admission failed");
 }
 for (auto& draw:draws) {
  const auto access=draw.TrySubmitDeferred();
  if (!access) throw std::runtime_error("distributed callback unavailable");
  gpu::ensure_cuda_driver_ok(cuMemsetD8(access->address,static_cast<unsigned char>(rank+1),bytes),"populate distributed draw");
 }
 if (!rendezvous.empty()) {
  auto ready=c10::make_intrusive<c10d::FileStore>(rendezvous.string(),5);
  ready->set("draw/"+std::to_string(rank),std::vector<std::uint8_t>{1});
  ready->wait({"frames"},std::chrono::seconds(45));
 }
 gpu::ensure_cuda_driver_ok(cuCtxSynchronize(),"settle distributed draws");
 for(auto& draw:draws) draw.Complete({.original=true,.visible=true,.valid_payload=true});
}
}  // namespace
int main(int argc, char** argv) {
 using namespace mmltk::backend::models::rfdetr;
 DistributedContext group;
 int rank = -1, device = -1;
 try {
  using Session=mmltk::frameworks::gpu::DeviceDmaSession;
  if (argc==5 && std::string_view(argv[1])=="launcher-owner") {
   exercise_launcher(argv[2],argv[3],decode_train_request_json(argv[4]));
   return 0;
  }
  if (argc==7 && std::string_view(argv[1])=="fault-owner") {
   const std::array<int,2> devices{std::stoi(argv[3]),std::stoi(argv[4])};
   using Mode=testsupport::FailureMode;
   testsupport::Fault fault{static_cast<Mode>(std::stoi(argv[5])),static_cast<detail::CardPhase>(std::stoi(argv[6]))};
   const auto scenario=fault.mode==Mode::Blocked?"blocked-claim":fault.mode==Mode::Stall?"stall":"turn-failure";
   auto workers=testsupport::start_distributed_workers(argv[2],devices,scenario,true,TrainingTransport::CudaStore,&fault);
   bool observed=false;
   std::string retained;
   int child=0;
   for (auto& worker:workers) {
    const auto result=worker.get();
    const auto status=result.status;
    if (child<2 && WIFEXITED(status) && !WEXITSTATUS(status)) throw std::runtime_error("affected participant succeeded after failed turn");
    const bool expired=WIFEXITED(status) && WEXITSTATUS(status)==124;
    // A forced exit has no rendezvous dependency. All ordinary first-writer
    // claims must still converge while the rendezvous is healthy.
    if (!expired && !result.cause.empty()) {
     if (!retained.empty() && retained!=result.cause) throw std::runtime_error("ranks disagreed on the first cause");
     retained=result.cause;
    }
    if (fault.mode==Mode::Blocked) {
     if (child==1) observed=expired && !result.retired && result.output.contains("rendezvous locked and report channel full") &&
      result.blocked_for>=std::chrono::seconds(45) && result.blocked_for<std::chrono::seconds(60);
    } else if (fault.mode==Mode::Death) observed|=child==1 && WIFSIGNALED(status) && WTERMSIG(status)==SIGKILL && !result.retired;
    else if (fault.mode==Mode::Stale)
     observed|=result.cause.contains(fault.phase==detail::CardPhase::Drained?"inconsistent training IPC drain":"stale or mismatched training publication epoch");
    else observed|=result.cause.contains("timed out") || result.cause.contains("acknowledgment lost");
    ++child;
   }
   if (!observed || (fault.mode!=Mode::Stall && fault.mode!=Mode::Blocked && !fault.injected)) throw std::runtime_error("missing real publication failure evidence");
   if (fault.mode==Mode::Death || fault.mode==Mode::Stall || fault.mode==Mode::Blocked)
    for(int ordinal:devices) if (Session::Application().Find(ordinal)->available())
     throw std::runtime_error("DMA backing was reused after unacknowledged child death");
   return 0;
  }
  if (argc!=7 || !std::string_view(argv[1]).starts_with(Session::kInheritance)) throw std::invalid_argument("distributed helper requires a parent invitation and worker request");
  (void)Session::Application(std::string_view(argv[1]).substr(Session::kInheritance.size()));
  ++argv;
  const auto request=decode_train_request_json(argv[5]);
  rank=std::stoi(argv[2]);
  device=std::stoi(argv[3]);
  if (request.device_id!=device || request.distributed_rank!=rank || request.distributed_store_path!=argv[1]) throw std::runtime_error("wrong worker launch projection");
  mmltk::backend::ml::cuda::TorchCudaDeviceGuard guard(mmltk::backend::ml::cuda::checked_device_index(device));
  const std::string_view scenario=argv[4];
  if (scenario == testsupport::kScratchRun || scenario == testsupport::kSupervisionRun) {
   const auto result = run_training(request);
   if (scenario == testsupport::kSupervisionRun) verify_supervision(request, result);
   return 0;
  }
  namespace system=mmltk::common::system;
  system::set_thread_affinity(system::resolve_cpu_affinity(request.cpu_affinity));
  group=make_distributed_context(request,std::chrono::seconds(45));
  agree_training_topology(group,device);
  if (scenario.starts_with("peer-")) {
   testsupport::exercise_peer_bandwidth(group,request,scenario);
   distributed_shutdown(group);
   return 0;
  }
  if (scenario=="blocked-claim" && rank==1) block_claim(group,request.distributed_store_path);
  if (scenario=="turn-failure" || scenario=="stall" || scenario=="blocked-claim") {
   if (scenario=="stall" && rank==1) {
    static std::binary_semaphore blocked(0);
    const auto current=mmltk::backend::ml::cuda::getCurrentCUDAStream();
    gpu::ensure_cuda_ok(cudaLaunchHostFunc(current.stream(),[](void*){blocked.acquire();},nullptr),"delay live rank GPU event");
   }
   distributed_barrier(group);
   distributed_shutdown(group);
   return 0;
  }
  if (scenario=="publication" || scenario=="active-capture") {
   agree_training_request(group,request);
   concurrent_draws(device,rank,scenario=="active-capture" ? request.distributed_store_path.parent_path()/"draws" : std::filesystem::path{});
   testsupport::exercise_early_bucket_overlap(group,device);
   const auto options=torch::TensorOptions().device(mmltk::backend::ml::cuda::cuda_device(device));
   for (const auto type:{at::kHalf,at::kBFloat16,at::kFloat,at::kDouble,at::kInt,at::kLong}) {
    auto gradient=torch::full({(4LL<<20)+1},rank+1,options.dtype(type));
    auto flag=torch::full({},rank==group.world_size-1?1:0,options.dtype(at::kInt));
    auto average=torch::full({257},2*(rank+1),options.dtype(at::kFloat));
    TrainingCollectiveWork work(device,3);
    auto one=work.all_reduce(group,gradient);
    auto two=work.all_reduce(group,flag);
    auto three=work.all_reduce(group,average);
    work.join(one);
    work.join(two);
    work.join(three);
    average.div_(group.world_size);
    work.settle();
    if (!gradient.eq(group.world_size*(group.world_size+1)/2).all().item<bool>() || flag.item<int>()!=1 ||
        !average.eq(group.world_size+1).all().item<bool>()) throw std::runtime_error("distributed aggregate or periodic average differs");
    gradient.fill_(rank+3);
    broadcast_training_tensors(group,{gradient,flag,average});
    if (!gradient.eq(3).all().item<bool>()) throw std::runtime_error("distributed gradient broadcast differs");
   }
   auto bytes=torch::zeros({7},options.dtype(at::kByte));
   try {
    distributed_all_reduce_tensor(group,bytes);
    throw std::runtime_error("unqualified INT8 reduction admitted");
   } catch (const std::invalid_argument&) {}
   distributed_barrier(group);
   distributed_shutdown(group);
   return 0;
  }
  const auto precision = agree_training_precision(group, device, mmltk::backend::models::rfdetr::ComputePrecision::Float16, true);
  const std::array<std::uint8_t, 2> precision_signature{static_cast<std::uint8_t>(precision.autocast_dtype), static_cast<std::uint8_t>(precision.fused_optimizer)};
  distributed_agree(group, "precision", precision_signature);
  const std::array<std::uint8_t, 3> signature{3, 2, 1};
  distributed_agree(group, "fixture", signature);
  if (std::string_view(argv[4]) == "cancel") {
   auto ready = torch::ones({1}, torch::TensorOptions().device(mmltk::backend::ml::cuda::cuda_device(device)).dtype(torch::kInt32));
   distributed_all_reduce_tensor(group, ready);
   mmltk::backend::ml::cuda::getCurrentCUDAStream(mmltk::backend::ml::cuda::checked_device_index(device)).synchronize();
   if (group.rank == 0) throw std::runtime_error("injected training cancellation");
   // The peer's first failure aborts the communicator while this rank is
   // waiting on the next real collective. It must leave with a fatal result.
   distributed_all_reduce_tensor(group, ready);
   mmltk::backend::ml::cuda::getCurrentCUDAStream(mmltk::backend::ml::cuda::checked_device_index(device)).synchronize();
   throw std::runtime_error("cancelled peer unexpectedly completed its collective");
  }
  if (std::string_view(argv[4]).starts_with("cancel-")) testsupport::exercise_collective_cancellation(group, device, std::string_view(argv[4]).substr(7));
  if (std::string_view(argv[4]) == "early-failure") testsupport::exercise_early_bucket_overlap(group, device, true);
  if (std::string_view(argv[4]).starts_with("family-")) {
   testsupport::exercise_prepared_training(group, device, std::string_view(argv[4]).substr(7));
   distributed_shutdown(group);
   return 0;
  }
  testsupport::exercise_training_initialization(group, device);
  testsupport::exercise_early_bucket_overlap(group, device);
  testsupport::exercise_gradient_trajectory(group, device);
  testsupport::exercise_target_count_handoff(group, device);
  testsupport::exercise_prepared_training(group, device);
  testsupport::exercise_prepared_training(group, device, {}, true);
  distributed_shutdown(group);
  return 0;
 } catch (const std::exception& error) {
  std::fprintf(stderr, "distributed training rank %d, CUDA device %d failed: %s\n", rank, device, error.what());
  distributed_abort(group);
  return 1;
 }
}
