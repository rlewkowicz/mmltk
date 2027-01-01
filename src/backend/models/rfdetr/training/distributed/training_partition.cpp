#include "training_partition.h"
#include "pch_std.h"
#include "pch_linux.h"
#include "common/system/cpu_affinity.h"
#include "common/system/numa_topology.h"
#include "frameworks/gpu/cuda/device_execution.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/memory/device_dma_pool.h"

namespace mmltk::backend::models::rfdetr {
namespace {
/// Enumerates transport-specific NCCL settings shared by rank environment construction and
/// verification.
template <class Visitor>
void visit_transport_settings(TrainingTransport selected, Visitor&& setting) {
  const bool ordinary = selected == TrainingTransport::Ordinary;
  setting("NCCL_VRAMSHARE_TRANSPORT", ordinary ? "0" : "1");
  if (ordinary)
    return;
  const bool transfer = selected == TrainingTransport::VulkanTransfer;
  setting("NCCL_VRAMSHARE_DISTRIBUTED", "1");
  setting("NCCL_MULTI_RANK_GPU_ENABLE", selected == TrainingTransport::NativeMultiRank ? "1" : "0");
  setting("NCCL_VRAMSHARE_WRITE_ONLY_CE", transfer ? "1" : "0");
  setting("NCCL_VRAMSHARE_WRITE_ONLY_DIRECT", transfer ? "0" : "1");
}
}  // namespace

void require_training_rank_environment(TrainingTransport selected) {
  visit_transport_settings(selected, [](const char* name, std::string_view expected) {
    const char* value = std::getenv(name);
    if (!value || expected != value)
      throw std::runtime_error(std::string("unqualified distributed setting ") + name);
  });
  if (selected == TrainingTransport::Ordinary && std::getenv("NCCL_VRAMSHARE_DISTRIBUTED"))
    throw std::runtime_error("strict protocol leaked into ordinary training");
}

std::vector<std::string> training_rank_environment(TrainingTransport selected) {
  std::vector<std::string> env;
  for (char** item = environ; *item; ++item) {
    const std::string_view name(*item);
    if (selected == TrainingTransport::Ordinary) {
      if (!name.starts_with("NCCL_VRAMSHARE_") && !name.starts_with("NCCL_DRMSHARE_") &&
          !name.starts_with("NCCL_MULTI_RANK_GPU_ENABLE="))
        env.emplace_back(name);
    } else if (!name.starts_with("NCCL_") && !name.starts_with("TORCH_NCCL_"))
      env.emplace_back(name);
  }
  visit_transport_settings(selected, [&](const char* name, const char* value) {
    env.push_back(std::string(name) + '=' + value);
  });
  if (selected == TrainingTransport::Ordinary)
    return env;
  const bool transfer = selected == TrainingTransport::VulkanTransfer;
  env.insert(env.end(),
             {"NCCL_VRAMSHARE_CHECK=1", "NCCL_VRAMSHARE_AUTO_PULL=0", "NCCL_VRAMSHARE_TIME_HOST=0",
              "NCCL_VRAMSHARE_ONESHOT=0", "NCCL_VRAMSHARE_INT8=0", "NCCL_VRAMSHARE_BATCH=1",
              "NCCL_VRAMSHARE_SPREAD=0", "NCCL_VRAMSHARE_ONE_QUEUE=1", "NCCL_PROTO=Simple",
              "NCCL_ALGO=Ring", "NCCL_SHM_DISABLE=1", "NCCL_P2P_DISABLE=1",
              "NCCL_NET_DISABLE_INTRA=1", "NCCL_NVLS_ENABLE=0", "NCCL_BUFFSIZE=4194304",
              transfer ? "NCCL_VRAMSHARE_DIRECT=0" : "NCCL_VRAMSHARE_DIRECT=1"});
  for (const auto name : {"NCCL_MAX_CTAS", "NCCL_MAX_P2P_NCHANNELS", "NCCL_MIN_P2P_NCHANNELS",
                          "NCCL_VRAMSHARE_PCI_CHANNELS"})
    env.push_back(std::string(name) + '=' + std::to_string(kTrainingPublicationChannels));
  return env;
}

std::vector<common::io::ScopedFd> training_worker_channels(const TrainRequest& request) {
  validate_train_placement(request);
  const TrainingWorkerRole role(request, 0);
  std::vector<common::io::ScopedFd> channels(role.world_size());
  if (!role.local_exchange())
    return channels;
  static_assert(kWorkersPerCard == 2);  // Each local exchange uses one socket pair.
  for (int first = 0; first < role.world_size(); first += kWorkersPerCard) {
    int endpoints[kWorkersPerCard];
    if (::socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, endpoints))
      throw std::system_error(errno, std::generic_category(),
                              "create local training worker invitation");
    for (int local = 0; local < kWorkersPerCard; ++local)
      channels[first + local].reset(endpoints[local]);
  }
  return channels;
}

void apply_training_partition(TrainRequest& request, const TrainingWorker& partition) {
  if (request.distributed_worker) {
    request.distributed_rank = partition.rank;
    request.distributed_world_size = partition.world_size;
  }
  request.device_id = partition.device_id;
  request.workers = partition.worker_budget;
  request.numa_node = partition.numa_node;
  request.cpu_affinity = partition.cpu_affinity;
  request.device_ids.clear();
  request.numa_nodes.clear();
}

TrainRequest training_rank_request(const TrainRequest& launch, int rank,
                                   const std::filesystem::path& store) {
  const TrainingWorkerRole role(launch, rank);
  if (launch.distributed_worker || launch.worker_plan.empty() ||
      launch.transport != role.transport() || role.world_size() < 2 || store.empty())
    throw std::invalid_argument("distributed training requires a bound launch and rendezvous");
  // Check launch-wide constraints before replacing them with local values.
  validate_train_request(launch);
  auto request = launch;
  request.distributed_worker = true;
  request.distributed_store_path = store;
  apply_training_partition(request, launch.worker_plan[rank]);
  validate_train_request(request);
  return request;
}

std::vector<TrainingWorker> select_distributed_training_partitions(const TrainRequest& request) {
  validate_train_placement(request);
  if (!request.worker_plan.empty())
    return request.worker_plan;
  const auto devices = training_devices(request);
  const int world = TrainingWorkerRole(request, 0).world_size();
  if (devices.size() != static_cast<std::size_t>(world))
    throw std::invalid_argument("missing training worker devices");
  std::vector<TrainingWorker> workers;
  workers.reserve(devices.size());
  for (int rank = 0; rank < world; ++rank) {
    const TrainingWorkerRole role(request, rank);
    workers.push_back(
        {rank,
         world,
         devices[rank],
         role.worker_budget(request.workers),
         request.numa_nodes.empty() ? request.numa_node : request.numa_nodes[role.card()],
         role.local_rank(),
         {},
         request.cpu_affinity});
  }
  return workers;
}

namespace {
/// Resolves a CPU to its physical package and core, rejecting missing topology.
std::pair<int, int> training_core(const common::system::NumaTopology& topology, int cpu) {
  const auto fact = std::ranges::find(topology.cpus, cpu, &common::system::CpuTopology::cpu);
  if (fact == topology.cpus.end() || fact->package < 0 || fact->core < 0)
    throw std::invalid_argument("missing worker CPU topology");
  return {fact->package, fact->core};
}
}  // namespace

void validate_training_cores(const std::vector<TrainingWorker>& workers,
                             const common::system::NumaTopology& topology) {
  std::map<std::pair<int, int>, int> owners;
  for (const auto& worker : workers) {
    if (!worker.local_rank)
      owners.clear();
    for (int cpu : common::system::parse_cpu_list(worker.cpu_affinity)) {
      const auto [where, inserted] = owners.emplace(training_core(topology, cpu), worker.rank);
      if (!inserted && where->second != worker.rank)
        throw std::invalid_argument("paired workers share a physical CPU core");
    }
  }
}

void bind_training_workers(TrainRequest& request) {
  /// Uses the GPU execution and application DMA owners to verify device identity and placement.
  namespace gpu = frameworks::gpu;
  if (request.distributed_worker)
    throw std::invalid_argument("a rank-local request cannot bind a training launch");
  const TrainingWorkerRole role(request, 0);
  const auto topology = common::system::NumaTopology::Capture();
  auto workers = select_distributed_training_partitions(request);
  request.transport = role.transport();
  auto& session = gpu::DeviceDmaSession::Application();
  for (auto& worker : workers) {
    const auto* pool = session.Find(worker.device_id);
    if (!pool || !pool->available())
      throw std::runtime_error("training worker has no live application source backing");
    const auto identity = pool->capability().identity;
    if (identity.gpu_uuid.empty() ||
        (!worker.gpu_uuid.empty() && identity.gpu_uuid != worker.gpu_uuid))
      throw std::runtime_error("saved training worker GPU identity changed");
    auto placement = gpu::resolve_device_execution(worker.device_id, topology, worker.numa_node,
                                                   worker.cpu_affinity)
                         .placement;
    if (role.paired() && request.worker_plan.empty()) {
      // Assign whole physical cores so an odd population cannot split SMT
      // siblings between two ranks. Resolve the same core order on Resume.
      std::map<std::pair<int, int>, int> owners;
      std::erase_if(placement.cpus, [&](int cpu) {
        const auto where = owners
                               .try_emplace(training_core(topology, cpu),
                                            static_cast<int>(owners.size() % kWorkersPerCard))
                               .first;
        return where->second != worker.local_rank;
      });
      if (placement.cpus.empty())
        throw std::runtime_error("insufficient local cores for independent training workers");
    }
    worker.gpu_uuid = identity.gpu_uuid;
    worker.numa_node = placement.numa_node;
    worker.cpu_affinity = common::system::format_cpu_list(placement.cpus);
  }
  if (role.paired())
    validate_training_cores(workers, topology);
  if (!request.worker_plan.empty() && request.worker_plan != workers)
    throw std::runtime_error("saved worker affinity no longer available");
  request.worker_plan = std::move(workers);
  validate_train_placement(request);
}
}  // namespace mmltk::backend::models::rfdetr
