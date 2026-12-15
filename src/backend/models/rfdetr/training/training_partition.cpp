#include "training_partition.h"
#include <algorithm>
#include <unistd.h>
#include <map>
#include <utility>
#include <sys/socket.h>
#include <system_error>
#include <cerrno>
#include <string_view>
#include <stdexcept>
#include "src/common/system/cpu_affinity.h"
#include "src/common/system/numa_topology.h"
#include "src/frameworks/gpu/cuda/device_execution.h"
#include "src/frameworks/gpu/memory/device_dma_session.h"
#include "src/frameworks/gpu/memory/device_dma_pool.h"
namespace mmltk::backend::models::rfdetr {
std::vector<std::string> training_rank_environment(TrainingTransport selected) {
 std::vector<std::string> env;
 for(char** item=environ; *item; ++item) {
  const std::string_view name(*item);
  if (selected==TrainingTransport::Ordinary) {
   if (!name.starts_with("NCCL_VRAMSHARE_") && !name.starts_with("NCCL_DRMSHARE_") && !name.starts_with("NCCL_MULTI_RANK_GPU_ENABLE="))
    env.emplace_back(name);
  } else if (!name.starts_with("NCCL_") && !name.starts_with("TORCH_NCCL_")) env.emplace_back(name);
 }
 if (selected==TrainingTransport::Ordinary) {
  env.emplace_back("NCCL_VRAMSHARE_TRANSPORT=0");
  return env;
 }
 const bool transfer=selected==TrainingTransport::VulkanTransfer;
 env.insert(env.end(),{
  "NCCL_VRAMSHARE_DISTRIBUTED=1","NCCL_VRAMSHARE_TRANSPORT=1","NCCL_VRAMSHARE_CHECK=1",
  "NCCL_VRAMSHARE_AUTO_PULL=0","NCCL_VRAMSHARE_TIME_HOST=0","NCCL_VRAMSHARE_ONESHOT=0",
  "NCCL_VRAMSHARE_INT8=0","NCCL_VRAMSHARE_BATCH=1","NCCL_VRAMSHARE_SPREAD=0",
  "NCCL_VRAMSHARE_ONE_QUEUE=1","NCCL_PROTO=Simple","NCCL_ALGO=Ring","NCCL_SHM_DISABLE=1",
  "NCCL_P2P_DISABLE=1","NCCL_NET_DISABLE_INTRA=1","NCCL_NVLS_ENABLE=0","NCCL_BUFFSIZE=4194304",
  "NCCL_MAX_NCHANNELS=2","NCCL_MAX_CTAS=2","NCCL_MAX_P2P_NCHANNELS=2",
  transfer?"NCCL_VRAMSHARE_DIRECT=0":"NCCL_VRAMSHARE_DIRECT=1",
  transfer?"NCCL_VRAMSHARE_WRITE_ONLY_CE=1":"NCCL_VRAMSHARE_WRITE_ONLY_CE=0",
  transfer?"NCCL_VRAMSHARE_WRITE_ONLY_DIRECT=0":"NCCL_VRAMSHARE_WRITE_ONLY_DIRECT=1",
  selected==TrainingTransport::NativeMultiRank?"NCCL_MULTI_RANK_GPU_ENABLE=1":"NCCL_MULTI_RANK_GPU_ENABLE=0"});
 return env;
}
std::vector<common::io::ScopedFd> training_worker_channels(const TrainRequest& request) {
 validate_train_placement(request);
 std::vector<common::io::ScopedFd> channels(training_devices(request).size());
 if (request.worker_devices.empty() || request.transport==TrainingTransport::NativeMultiRank) return channels;
 for (std::size_t i=0;i<channels.size();i+=2) {
  int endpoints[2];
  if (::socketpair(AF_UNIX,SOCK_SEQPACKET|SOCK_CLOEXEC,0,endpoints))
   throw std::system_error(errno,std::generic_category(),"create local training worker invitation");
  channels[i].reset(endpoints[0]);
  channels[i+1].reset(endpoints[1]);
 }
 return channels;
}
void apply_training_partition(TrainRequest& request, const TrainingWorker& partition) {
 request.device_id = partition.device_id;
 request.workers = partition.worker_budget;
 request.numa_node = partition.numa_node;
 request.cpu_affinity = partition.cpu_affinity;
 request.device_ids.clear();
 request.numa_nodes.clear();
}
std::vector<TrainingWorker> select_distributed_training_partitions(const TrainRequest& request) {
 validate_train_placement(request);
 if (!request.worker_plan.empty()) return request.worker_plan;
 const auto devices=training_devices(request);
 const int world=static_cast<int>(devices.size());
 const bool paired=!request.worker_devices.empty();
 std::vector<TrainingWorker> workers;
 workers.reserve(devices.size());
 for (int rank=0;rank<world;++rank) {
  const auto device_index=static_cast<std::size_t>(paired?rank/2:rank);
  workers.push_back({rank,world,devices[rank],training_worker_budget(request.workers,rank,world),
   request.numa_nodes.empty()?request.numa_node:request.numa_nodes[device_index],paired?rank%2:0,{},request.cpu_affinity});
 }
 return workers;
}
namespace {
std::pair<int,int> training_core(const common::system::NumaTopology& topology,int cpu) {
 const auto fact=std::ranges::find(topology.cpus,cpu,&common::system::CpuTopology::cpu);
 if (fact==topology.cpus.end() || fact->package<0 || fact->core<0)
  throw std::invalid_argument("missing worker CPU topology");
 return {fact->package,fact->core};
}
}  // namespace
void validate_training_cores(const std::vector<TrainingWorker>& workers,const common::system::NumaTopology& topology) {
 std::map<std::pair<int,int>,int> owners;
 for (const auto& worker:workers) {
  if (!worker.local_rank) owners.clear();
  for (int cpu:common::system::parse_cpu_list(worker.cpu_affinity)) {
   const auto [where,inserted]=owners.emplace(training_core(topology,cpu),worker.rank);
   if (!inserted && where->second!=worker.rank) throw std::invalid_argument("paired workers share a physical CPU core");
  }
 }
}
void bind_training_workers(TrainRequest& request) {
 namespace gpu=frameworks::gpu;
 const auto topology=common::system::NumaTopology::Capture();
 auto workers=select_distributed_training_partitions(request);
 request.transport=training_transport(request.transport,request.device_ids.size(),!request.worker_devices.empty());
 auto& session=gpu::DeviceDmaSession::Application();
 for (auto& worker:workers) {
  const auto* pool=session.Find(worker.device_id);
  if (!pool || !pool->available()) throw std::runtime_error("training worker has no live application source backing");
  const auto identity=pool->capability().identity;
  if (identity.gpu_uuid.empty() || (!worker.gpu_uuid.empty() && identity.gpu_uuid!=worker.gpu_uuid))
   throw std::runtime_error("saved training worker GPU identity changed");
  auto placement=gpu::resolve_device_execution(worker.device_id,topology,worker.numa_node,worker.cpu_affinity).placement;
  if (!request.worker_devices.empty() && request.worker_plan.empty()) {
   // Assign whole physical cores so an odd population cannot split SMT
   // siblings between two ranks. Resolve the same core order on Resume.
   std::map<std::pair<int,int>,int> owners;
   std::erase_if(placement.cpus,[&](int cpu) {
    const auto where=owners.try_emplace(training_core(topology,cpu),static_cast<int>(owners.size()%kWorkersPerCard)).first;
    return where->second!=worker.local_rank;
   });
   if (placement.cpus.empty()) throw std::runtime_error("insufficient local cores for independent training workers");
  }
  worker.gpu_uuid=identity.gpu_uuid;
  worker.numa_node=placement.numa_node;
  worker.cpu_affinity=common::system::format_cpu_list(placement.cpus);
 }
 if (!request.worker_devices.empty()) validate_training_cores(workers,topology);
 if (!request.worker_plan.empty() && request.worker_plan!=workers) throw std::runtime_error("saved worker affinity no longer available");
 request.worker_plan=std::move(workers);
 validate_train_placement(request);
}
}  // namespace mmltk::backend::models::rfdetr
