#include "distributed_launch.h"
#include "src/backend/models/rfdetr/training/training_partition.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include <c10/cuda/CUDACachingAllocator.h>
#include <fcntl.h>
#include <poll.h>
#include <thread>
#include <cstring>
#include <cstdint>
#include <csignal>
#include <sys/socket.h>
#include <unistd.h>
#include <sys/wait.h>
#include <iterator>
#include <fstream>
#include <stdexcept>
#include <chrono>
#include <utility>

namespace mmltk::backend::models::rfdetr::testsupport {
namespace process=mmltk::frameworks::process;
namespace gpu=mmltk::frameworks::gpu;
namespace r=mmltk::backend::models::rfdetr;
namespace {
// A fixture bridge forwards the real offers and recorded-event packets.
// It changes just the selected edge, without informing either participant.
class CardRelay final {
 common::io::ScopedFd peers_[2];
 Fault& fault_;
 std::jthread relay_;
 void forward() {
  pollfd events[]={{peers_[0].get(),POLLIN,0},{peers_[1].get(),POLLIN,0}};
  for (;;) {
   int ready;
   do {ready=::poll(events,2,-1);} while (ready<0 && errno==EINTR);
   if (ready<=0) break;
   for (int i:{0,1}) {
    if (!events[i].revents) continue;
    std::array<std::byte,512> packet{};
    auto count=::recv(events[i].fd,packet.data(),packet.size(),MSG_TRUNC);
    if (count<=0 || count>static_cast<ssize_t>(packet.size())) return;
    if (count==sizeof(detail::CardTurn)) {
     detail::CardTurn turn{};
     std::memcpy(&turn,packet.data(),sizeof(turn));
     if (turn.phase==fault_.phase && !fault_.injected.exchange(true)) {
      if (fault_.mode==FailureMode::Withhold) continue;
      if (fault_.mode==FailureMode::Death) {
       const auto victim=follower.load();
       if (victim>0) (void)::kill(victim,SIGKILL);
       return;
      }
      --turn.epoch;
      std::memcpy(packet.data(),&turn,sizeof(turn));
     }
    }
    if (::send(events[1-i].fd,packet.data(),count,MSG_NOSIGNAL)!=count) return;
   }
  }
 }
 void close() noexcept {
  for (const auto& fd:peers_) (void)::shutdown(fd.get(),SHUT_RDWR);
 }
public:
 std::atomic<int> follower{-1};
 CardRelay(common::io::ScopedFd& endpoint,Fault& fault):fault_(fault) {
  int fds[2];
  if (::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,fds)) throw std::runtime_error("fixture relay socketpair");
  peers_[0]=std::move(endpoint);
  peers_[1].reset(fds[0]);
  endpoint.reset(fds[1]);
  relay_=std::jthread([this] {forward();close();});
 }
 ~CardRelay(){close();if (relay_.joinable()) relay_.join();}
};
}  // namespace
Workers start_distributed_workers(const std::filesystem::path& store,const std::array<int,2>& devices,const std::string& scenario,
                               bool paired,r::TrainingTransport selected,Fault* fault) {
 c10::cuda::CUDACachingAllocator::emptyCache();
 r::TrainRequest launch;
 launch.train_compiled_path=store;
 launch.val_compiled_path=store;
 launch.output_dir=store.parent_path();
 launch.weights_path=store;
 launch.batch_size=8;
 if (scenario=="scratch-run") {
  std::ifstream input(store.string()+".request.json");
  launch=r::decode_train_request_json(std::string{std::istreambuf_iterator<char>(input),std::istreambuf_iterator<char>()});
 }
 launch.device_ids.assign(devices.begin(),devices.end());
 if (paired) launch.worker_devices={devices[0],devices[0],devices[1],devices[1]};
 launch.transport=selected;
 r::bind_training_workers(launch);
 if (!paired && launch.transport!=selected) throw std::runtime_error("launch silently changed the requested transport");
 auto channels=r::training_worker_channels(launch);
 std::shared_ptr<CardRelay> relay;
 if (fault && fault->mode!=FailureMode::Stall && fault->mode!=FailureMode::Blocked) relay=std::make_shared<CardRelay>(channels.at(1),*fault);
 Workers children;
 for (const auto& partition:launch.worker_plan) {
  auto request=launch;
  request.distributed_worker=true;
  request.distributed_world_size=partition.world_size;
  request.distributed_rank=partition.rank;
  request.distributed_store_path=store;
  r::apply_training_partition(request,partition);
  std::vector<std::string> args{MMLTK_DISTRIBUTED_TRAINING_WORKER,store.string(),std::to_string(partition.rank),std::to_string(partition.device_id),scenario,r::encode_train_request_json(request)};
  common::io::ScopedFd receive,report;
  if (fault) {
   int sockets[2];
   if (::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK,0,sockets))
    throw std::runtime_error("cannot observe the real rank failure");
   receive.reset(sockets[0]);
   report.reset(sockets[1]);
  }
  auto control=gpu::DeviceDmaSession::Application().PrepareChild(args,std::move(channels.at(partition.rank)),std::move(report));
  children.push_back(std::async(std::launch::async,[relay,blocked=scenario=="blocked-claim" && partition.rank==1,receive=std::move(receive),rank=partition.rank,args=std::move(args),control=std::move(control),selected=launch.transport,throughput=scenario.starts_with("peer-")]() mutable {
   process::ArgvBuffer arguments(std::move(args)),environment(r::training_rank_environment(selected));
   const int fd=control.descriptor();
   int launched=-1;
   auto result=process::run_captured_child_process("training-nccl","distributed training helper",[&](int output,int errors) {
    process::prepare_captured_output_child(output,errors);
    process::require_child_setup_step(::fcntl(fd,F_SETFD,0)==0,errors,process::ChildSetupStage::PreserveDescriptor);
    ::execve(arguments.program(),arguments.data(),environment.data());
    process::fail_child_setup(errors,process::ChildSetupStage::Exec);
   },{},std::chrono::seconds(throughput?900:600),-1,false,process::kCapturedChildReadBudget,[&](int pid){launched=pid;if (relay && rank==1) relay->follower=pid;control.Attach(pid);});
   const auto until=std::chrono::steady_clock::now();
   const auto retired=control.Retired();
   if (!retired && WIFEXITED(result.status) && !WEXITSTATUS(result.status)) throw std::runtime_error("rank exited before release");
   std::string cause;
   std::chrono::nanoseconds blocked_for{};
   if (blocked) {
    // Leave this endpoint full until the worker is gone. Its first packet
    // timestamps the attempt to make an ordinary claim against the lock.
    std::int64_t started{};
    if (::recv(receive.get(),&started,sizeof(started),MSG_TRUNC|MSG_DONTWAIT)!=sizeof(started))
     throw std::runtime_error("worker failed to fill the result channel");
    blocked_for=std::chrono::duration_cast<std::chrono::nanoseconds>(until.time_since_epoch())-std::chrono::nanoseconds(started);
   } else if (receive.get()>=0) {
    if (auto retained=r::receive_training_failure(receive.get())) cause=std::move(retained->detail);
   }
   return WorkerResult{std::move(result),launched,retired,std::move(cause),blocked_for};
  }));
 }
 return children;
}
}  // namespace mmltk::backend::models::rfdetr::testsupport
