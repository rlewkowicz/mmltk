#include "training_gradient_fixture.h"
#include "backend/models/rfdetr/training/training_partition.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "common/system/pcie_path.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "frameworks/gpu/cuda/terminal_cuda_retirement_owner.h"
#include <torch/csrc/distributed/c10d/Store.hpp>
#include <nccl.h>
#include <nlohmann/json.hpp>
#include <chrono>
#include <atomic>
#include <bit>
#include <cstdint>
#include <future>
#include <limits>
#include <optional>
#include <utility>
#include "frameworks/gpu/memory/dma_capability.h"
#include <algorithm>
#include <array>
#include <iostream>
#include <cstring>
#include <string>
#include <memory>
#include <stdexcept>
#include <vector>
#include <unistd.h>

namespace mmltk::backend::models::rfdetr::testsupport {
namespace {
namespace gpu = frameworks::gpu;
namespace tc = mmltk::backend::ml::cuda;
using Clock = std::chrono::steady_clock;
using nlohmann::json;

void require_nccl(ncclResult_t status) {
  if (status != ncclSuccess)
    throw std::runtime_error(std::string("write-only P2P: ") + ncclGetErrorString(status));
}

struct Payload final {
  torch::Tensor outbound, inbound, expected;
  torch::Tensor outgoing, arriving, reference;
  std::size_t bytes;

  Payload(std::int64_t words, const torch::TensorOptions& options, int rank)
      : outbound(torch::arange(words + 2, options).add_(rank * 100000000)),
        inbound(torch::full({words + 2}, -1, options)),
        expected(torch::arange(words + 2, options).add_((1 - rank) * 100000000)),
        outgoing(outbound.narrow(0, 1, words)),
        arriving(inbound.narrow(0, 1, words)),
        reference(expected.narrow(0, 1, words)),
        bytes(words * sizeof(int)) {
    // A copied neighbor must differ from either destination guard.
    outbound[0].fill_(-2);
    outbound[words + 1].fill_(-3);
    expected[0].fill_(-1);
    expected[words + 1].fill_(-1);
  }

  void verify_source() const {
    if (outbound[0].item<int>() != -2 || outbound[outbound.numel() - 1].item<int>() != -3)
      throw std::runtime_error("P2P source guard changed");
  }
};

struct PeerWindow final {
  ncclComm_t comm{};
  std::optional<Payload> control, bulk;
  torch::Tensor vote;
};

using Path = common::system::PciePath;

struct Loaded final {
  Path path;
  unsigned samples{}, first{}, last{}, turns{};

  json receipt() const {
    json hops = json::array();
    for (const auto& hop : path.hops)
      hops.push_back({{"pci", hop.pci},
                      {"generation", hop.generation},
                      {"width", hop.width},
                      {"gt_s", hop.rate_gt},
                      {"one_way_B_s", hop.bytes_per_second}});
    return {
      {"hops", hops}, {"samples", samples}, {"first", first}, {"last", last}, {"turns", turns}};
  }
};

// Keep issuing and confirming complete payloads while the sysfs reader is
// active. Use completed turns to space the observations, never idle polling.
template <class Inspect, class Transfer, class Vote>
Loaded bracket(Inspect inspect, Transfer transfer, Vote vote) {
  Loaded evidence;
  for (int i = 0; i < 4; ++i)
    transfer();
  constexpr auto stop = std::numeric_limits<unsigned>::max();
  std::atomic<unsigned> visible{};
  auto observer = std::async(std::launch::async, [&] {
    unsigned step = visible.load();
    evidence.first = step;
    while (step != stop) {
      auto sample = inspect();
      if (!evidence.samples)
        evidence.path = std::move(sample);
      else if (sample != evidence.path)
        throw std::runtime_error("negotiated path changed under load");
      ++evidence.samples;
      evidence.last = visible.load();
      if (evidence.last == stop || (evidence.samples >= 3 && evidence.last - evidence.first >= 4))
        return;
      visible.wait(step);
      step = visible.load();
    }
  });
  try {
    do {
      transfer();
      ++visible;
      visible.notify_one();
    } while (!vote(observer.wait_for(std::chrono::seconds::zero()) == std::future_status::ready));
  } catch (...) {
    visible.store(stop);
    visible.notify_all();
    throw;
  }
  observer.get();
  for (int i = 0; i < 4; ++i)
    transfer();
  evidence.turns = visible.load() + 8;
  return evidence;
}

void start_observation(ncclComm_t comm) {
  if (ncclMmltkPublicationObserve(comm, nullptr))
    throw std::runtime_error("missing measured NCCL communicator");
}

json observed(ncclComm_t comm, bool sending, bool receiving, std::size_t turns, std::size_t bytes) {
  std::array<ncclMmltkPublication, 2> scheduled{};
  if (ncclMmltkPublicationObserve(comm, scheduled.data()))
    throw std::runtime_error("missing executed NCCL facts");
  json result = json::object();
  for (int direction : {0, 1}) {
    const auto& fact = scheduled[direction];
    if (!(direction ? sending : receiving)) {
      if (fact.operations || fact.bytes || fact.channelMask)
        throw std::runtime_error("unexpected P2P direction");
      continue;
    }
    const auto channels = std::popcount(fact.channelMask);
    if (fact.operations != turns || fact.bytes != turns * bytes || !fact.simple ||
        (fact.connector != 1 && fact.connector != 2) || channels < 1 ||
        std::cmp_greater(channels, kTrainingPublicationChannels))
      throw std::runtime_error("unproved P2P connector, Simple protocol, extent or channels");
    const auto mechanism =
        fact.connector == 1 ? TrainingTransport::CudaStore : TrainingTransport::VulkanTransfer;
    result[direction ? "send" : "receive"] = {
      {"mechanism", frameworks::reflection::enum_name(mechanism)},
      {"protocol", "Simple"},
      {"channels", channels},
      {"channel_mask", fact.channelMask},
      {"turns", fact.operations},
      {"bytes", fact.bytes}};
  }
  return result;
}

json quantiles(std::vector<std::uint64_t>& samples) {
  if (samples.empty())
    throw std::runtime_error("missing publication latency");
  std::ranges::sort(samples);
  const auto percentile = [&](std::size_t p) {
    return samples[(samples.size() - 1) * p / 100];
  };
  return {{"count", samples.size()},
          {"p50", percentile(50)},
          {"p95", percentile(95)},
          {"p99", percentile(99)},
          {"max", samples.back()}};
}
}  // namespace

void exercise_peer_bandwidth(const DistributedContext& group, const TrainRequest& launch,
                             std::string_view scenario) {
  if (group.world_size != 2 ||
      (launch.transport != TrainingTransport::CudaStore &&
       launch.transport != TrainingTransport::VulkanTransfer) ||
      (scenario != "peer-forward" && scenario != "peer-reverse" && scenario != "peer-simultaneous"))
    throw std::invalid_argument("P2P requires two physical worker processes");
  const int rank = group.rank, peer = 1 - rank, device = group.device_id;
  const bool simultaneous = scenario == "peer-simultaneous";
  const bool sending = simultaneous || (rank == 0) == (scenario == "peer-forward");
  const bool receiving = simultaneous || !sending;
  auto& session = gpu::DeviceDmaSession::Application();
  auto* local = session.Find(device);
  auto* remote = session.Find(launch.worker_plan.at(peer).device_id);
  if (!local || !remote)
    throw std::runtime_error("missing measured GPU identity");
  const auto destination = local->Recheck().identity, source = remote->Recheck().identity;
  const auto& from = receiving ? source : destination;
  const auto& to = receiving ? destination : source;
  const auto inspect = [&] {
    return common::system::negotiated_pcie_path(from.pci, to.pci);
  };
  const auto verify_identity = [&] {
    const auto here = local->Recheck(), there = remote->Recheck();
    if (here.identity != destination || there.identity != source || !local->available() ||
        !remote->available() || here.state != gpu::DmaState::CheckPending ||
        there.state != gpu::DmaState::CheckPending || destination.gpu_uuid == source.gpu_uuid ||
        destination.package != source.package || destination.runtime != source.runtime ||
        destination.boot != source.boot || destination.trial != source.trial ||
        destination.application != source.application)
      throw std::runtime_error("loaded peer identity changed during measurement");
  };
  verify_identity();
  const json identity{{"session", launch.distributed_store_path.string()},
                      {"rank", rank},
                      {"pid", ::getpid()},
                      {"traffic", scenario},
                      {"simultaneous", simultaneous},
                      {"from", from.pci},
                      {"to", to.pci},
                      {"sender_uuid", from.gpu_uuid},
                      {"receiver_uuid", to.gpu_uuid},
                      {"local_uuid", destination.gpu_uuid},
                      {"backing_epoch", local->backing().epoch},
                      {"peer_epoch", remote->backing().epoch},
                      {"package", destination.package},
                      {"application", destination.application},
                      {"runtime", destination.runtime},
                      {"trial", destination.trial},
                      {"boot", destination.boot}};
  const auto emit = [&](json record) {
    record.update(identity);
    std::cout << record.dump() << std::endl;
  };
  const auto store = TrainingDistributedTestAccess::store(group);
  ncclUniqueId id{};
  if (!rank) {
    require_nccl(ncclGetUniqueId(&id));
    const auto* data = reinterpret_cast<const std::uint8_t*>(&id);
    store->set("publication/communicator", std::vector<std::uint8_t>(data, data + sizeof(id)));
  } else {
    const auto encoded = store->get("publication/communicator");
    if (encoded.size() != sizeof(id))
      throw std::runtime_error("invalid publication communicator identity");
    std::memcpy(&id, encoded.data(), sizeof(id));
  }
  gpu::TerminalCudaRetirementOwner terminal(1);
  auto custody = gpu::ReserveTerminalCudaLease(terminal);
  auto state = std::make_shared<PeerWindow>();
  auto& window = *state;
  const auto stream = tc::getStreamFromPool(true, tc::checked_device_index(device));
  tc::TorchCudaStreamGuard selected(stream);
  const auto options = torch::TensorOptions().device(tc::cuda_device(device)).dtype(at::kInt);
  const auto now = [] {
    return Clock::now();
  };
  const auto nanos = [](auto duration) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(duration).count();
  };
  std::array<std::int64_t, 4> costs{};
  bool measuring = false;
  const auto measure = [&](unsigned index, auto&& operation) {
    const auto started = measuring ? now() : Clock::time_point{};
    operation();
    if (measuring)
      costs[index] += nanos(now() - started);
  };
  try {
    require_nccl(ncclCommInitRank(&window.comm, 2, id, rank));
    constexpr std::size_t bytes = 32UL << 20;
    auto& control = window.control.emplace(1, options, rank);
    window.vote = torch::zeros({1}, options);
    const auto prepare = [&](Payload& payload) {
      measure(0, [&] {
        if (sending)
          payload.outgoing.add_(1);
        if (receiving)
          payload.reference.add_(1);
      });
    };
    const auto exchange = [&](Payload& payload) {
      measure(1, [&] {
        require_nccl(ncclGroupStart());
        const auto send = sending ? ncclSend(payload.outgoing.data_ptr(), payload.bytes, ncclUint8,
                                             peer, window.comm, stream.stream())
                                  : ncclSuccess;
        const auto receive = receiving ? ncclRecv(payload.arriving.data_ptr(), payload.bytes,
                                                  ncclUint8, peer, window.comm, stream.stream())
                                       : ncclSuccess;
        const auto end = ncclGroupEnd();
        require_nccl(send);
        require_nccl(receive);
        require_nccl(end);
        stream.synchronize();
      });
      measure(2, [&] {
        if (receiving && !payload.inbound.equal(payload.expected))
          throw std::runtime_error("P2P payload, guard or generation mismatch");
      });
    };
    const auto vote = [&](bool ready) {
      bool result;
      measure(3, [&] {
        window.vote.fill_(ready ? 1 : 0);
        require_nccl(ncclAllReduce(window.vote.data_ptr(), window.vote.data_ptr(), 1, ncclInt,
                                   ncclMin, window.comm, stream.stream()));
        result = window.vote.item<int>() == 1;
      });
      return result;
    };
    for (int i = 0; i < 20; ++i) {
      prepare(control);
      exchange(control);
    }
    control.verify_source();
    std::vector<std::uint64_t> controls;
    controls.reserve(128);
    distributed_barrier(group);
    start_observation(window.comm);
    for (int i = 0; i < 128; ++i) {
      prepare(control);
      stream.synchronize();
      const auto start = now();
      exchange(control);
      controls.push_back(nanos(now() - start));
    }
    control.verify_source();
    emit({{"event", "dma.peer.control"},
          {"observed", observed(window.comm, sending, receiving, controls.size(), control.bytes)},
          {"message_bytes", control.bytes},
          {"warmup", 20},
          {"guards", true},
          {"epochs", true},
          {"latency_ns", quantiles(controls)}});
    auto& bulk = window.bulk.emplace(bytes / sizeof(int), options, rank);
    const auto transfer = [&] {
      prepare(bulk);
      exchange(bulk);
    };
    std::uint64_t turn{};
    for (int run = 0; run < 3; ++run) {
      verify_identity();
      for (int warm = 0; warm < 20; ++warm)
        transfer();
      const auto loaded = bracket(inspect, transfer, vote);
      turn += 20 + loaded.turns;
      const auto first = turn;
      std::vector<std::uint64_t> latencies;
      latencies.reserve(131072);
      distributed_barrier(group);
      start_observation(window.comm);
      const auto start = now();
      costs = {};
      measuring = true;
      do {
        const auto issued = now();
        transfer();
        ++turn;
        latencies.push_back(nanos(now() - issued));
        // Agreement follows destination validation, including in duplex.
      } while (!vote(now() - start >= peer_bandwidth_window));
      measuring = false;
      const auto transferred = now();
      bulk.verify_source();
      stream.synchronize();
      const auto end = now();
      const auto elapsed = nanos(end - start);
      const auto scheduled = observed(window.comm, sending, receiving, turn - first, bulk.bytes);
      const auto after = bracket(inspect, transfer, vote);
      if (after.path != loaded.path)
        throw std::runtime_error("loaded peer path changed during measurement");
      verify_identity();
      json measurement{{"event", "dma.peer.window"},
                       {"window", run},
                       {"message_bytes", bulk.bytes},
                       {"warmup", 20},
                       {"observed", scheduled},
                       {"before", loaded.receipt()},
                       {"after", after.receipt()},
                       {"first_turn", first + 1},
                       {"last_turn", turn},
                       {"start_ns", nanos(start.time_since_epoch())},
                       {"end_ns", nanos(end.time_since_epoch())},
                       {"elapsed_ns", elapsed},
                       {"acknowledged", true},
                       {"guards", true},
                       {"epochs", true},
                       {"latency_ns", quantiles(latencies)}};
      measurement["cost_ns"] = {{"prepare", costs[0]},
                                {"publication", costs[1]},
                                {"validation", costs[2]},
                                {"agreement", costs[3]},
                                {"tail", nanos(end - transferred)}};
      if (receiving) {
        const std::uint64_t useful = (turn - first) * bulk.bytes;
        const double rate = static_cast<double>(useful) * 1e9 / static_cast<double>(elapsed);
        measurement.update(json{{"one_way_B_s", loaded.path.bottleneck},
                                {"target_B_s", loaded.path.target()},
                                {"useful_completed_bytes", useful},
                                {"verified_B_s", rate},
                                {"pass", rate >= loaded.path.target()},
                                {"performance_blocks_acceptance", false}});
      }
      emit(std::move(measurement));
      turn += after.turns;
    }
    distributed_barrier(group);
    stream.synchronize();
    require_nccl(ncclCommDestroy(window.comm));
    window.comm = nullptr;
    verify_identity();
    emit({{"event", "dma.peer.release"}, {"released", true}, {"windows", 3}, {"final_turn", turn}});
  } catch (...) {
    distributed_abort(group);
    if (window.comm)
      static_cast<void>(ncclCommAbort(window.comm));
    std::move(custody).Install(gpu::TerminalCudaCustody::Share(std::move(state)), cudaErrorUnknown);
    throw;
  }
}
}  // namespace mmltk::backend::models::rfdetr::testsupport
