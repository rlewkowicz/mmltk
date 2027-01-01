#include "backend/models/rfdetr/contract/execution_plan.h"
#include <catch2/catch_test_macros.hpp>
#include <algorithm>
#include <array>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "training_partition.h"
#include "common/system/numa_topology.h"

TEST_CASE("Distributed ranks resolve independent known and unknown GPU locality",
          "[rfdetr][placement][topology]") {
  using namespace mmltk::backend::models::rfdetr;
  using namespace mmltk::common::system;
  const NumaTopology topology{.permitted_cpus = {2, 8},
                              .permitted_nodes = {0, 3},
                              .cpus = {{2, 0, 0, 0}, {8, 3, 1, 0}},
                              .nodes = {{0, 4096}, {3, 4096}}};
  TrainRequest request;
  request.device_ids = {5, 1};
  request.workers = 7;
  auto ranks = select_distributed_training_partitions(request);
  REQUIRE(ranks.size() == 2);
  CHECK(ranks[0].device_id == 5);
  CHECK(ranks[1].device_id == 1);
  CHECK(ranks[0].worker_budget == 4);
  CHECK(ranks[1].worker_budget == 3);
  CHECK(resolve_placement(topology, 0, ranks[0].numa_node).cpus == std::vector<int>{2});
  CHECK(resolve_placement(topology, 3, ranks[1].numa_node).cpus == std::vector<int>{8});
  for (const auto& rank : ranks)
    CHECK_THROWS_AS(resolve_placement(topology, -1, rank.numa_node), std::invalid_argument);
  request.numa_node = 0;
  CHECK_THROWS_AS(select_distributed_training_partitions(request), std::invalid_argument);
  request.numa_node = -1;
  request.numa_nodes = {0, 3};
  ranks = select_distributed_training_partitions(request);
  CHECK(resolve_placement(topology, -1, ranks[0].numa_node).numa_node == 0);
  CHECK(resolve_placement(topology, -1, ranks[1].numa_node).numa_node == 3);
  CHECK_THROWS_AS(resolve_placement(topology, 0, ranks[1].numa_node), std::invalid_argument);
  for (const auto& rank : ranks) {
    auto worker = request;
    apply_training_partition(worker, rank);
    CHECK(worker.device_id == rank.device_id);
    CHECK(worker.numa_node == rank.numa_node);
    CHECK(worker.workers == rank.worker_budget);
    CHECK(worker.device_ids.empty());
    CHECK(worker.numa_nodes.empty());
    CHECK_NOTHROW(validate_train_placement(worker));
  }
  request.numa_nodes = {3};
  CHECK_THROWS_AS(select_distributed_training_partitions(request), std::invalid_argument);
  request.numa_nodes = {-2, 3};
  CHECK_THROWS_AS(select_distributed_training_partitions(request), std::invalid_argument);
  request.numa_nodes = {3, 3};
  CHECK_NOTHROW(select_distributed_training_partitions(request));
}

namespace {
using namespace mmltk::backend::models::rfdetr;

TrainRequest launch_request() {
  TrainRequest request;
  request.train_compiled_path = "train.bin";
  request.val_compiled_path = "./train.bin";
  request.weights_path = "weights.pt";
  request.output_dir = "output";
  request.device_id = 7;
  request.device_ids = {7, 4};
  request.workers = 10;
  request.batch_size = 12;
  request.numa_nodes = {1, 0};
  return request;
}

void check_rank_requests(const TrainRequest& launch) {
  const auto world = static_cast<int>(launch.worker_plan.size());
  const TrainingBatchPartition configured(launch);
  CHECK_THROWS_AS(training_rank_request(launch, -1, "store"), std::invalid_argument);
  CHECK_THROWS_AS(training_rank_request(launch, world, "store"), std::invalid_argument);
  CHECK_THROWS_AS(training_rank_request(launch, 0, {}), std::invalid_argument);
  for (const auto& placement : launch.worker_plan) {
    const int rank = placement.rank;
    CAPTURE(rank, launch.transport);
    auto worker = training_rank_request(launch, rank, "store");
    REQUIRE_NOTHROW(validate_train_placement(worker));
    CHECK(worker.distributed_worker);
    CHECK(worker.distributed_rank == rank);
    CHECK(worker.distributed_world_size == world);
    CHECK(worker.distributed_store_path == "store");
    CHECK(worker.device_ids.empty());
    CHECK(worker.numa_nodes.empty());
    CHECK(worker.worker_plan == launch.worker_plan);
    CHECK(worker.worker_devices == launch.worker_devices);
    CHECK(worker.rank_batches == launch.rank_batches);
    CHECK(worker.rank_caps == launch.rank_caps);
    CHECK(worker.normalization == launch.normalization);
    CHECK(training_execution_lanes(worker) == training_execution_lanes(launch));
    CHECK(worker.device_id == placement.device_id);
    CHECK(worker.cpu_affinity == placement.cpu_affinity);
    CHECK(worker.numa_node == placement.numa_node);
    CHECK(worker.workers == placement.worker_budget);
    const TrainingBatchPartition stripped(worker);
    CHECK(stripped.distribution() == configured.distribution());
    CHECK(std::ranges::equal(stripped.counts(), configured.counts()));
    CHECK(std::ranges::equal(stripped.card_totals(), configured.card_totals()));
    CHECK(stripped.slice(rank).begin == configured.slice(rank).begin);
    CHECK(stripped.slice(rank).count == configured.slice(rank).count);
    const TrainingWorkerRole local(worker, rank);
    const TrainingWorkerRole original(launch, rank);
    CHECK(local.world_size() == world);
    CHECK(local.local_rank() == placement.local_rank);
    CHECK(local.card() == original.card());
    CHECK(local.local_exchange() == original.local_exchange());
    CHECK(local.communicator() == original.communicator());
    const auto decoded = decode_train_request_json(encode_train_request_json(worker));
    REQUIRE(decoded == worker);
    CHECK(reusable_train_request(decoded) == launch);
    CHECK_THROWS(training_rank_request(worker, rank, "other"));
    auto invalid = worker;
    invalid.distributed_rank = world;
    CHECK_THROWS(validate_train_placement(invalid));
    invalid = worker;
    invalid.distributed_world_size = 1;
    CHECK_THROWS(validate_train_placement(invalid));
    worker.cpu_affinity = "100";
    CHECK_THROWS(validate_train_placement(worker));
  }
}
}  // namespace

TEST_CASE("Distinct cards give every ordinary or write-only worker a communicator rank",
          "[rfdetr][placement][dma_distributed]") {
  using namespace mmltk::backend::models::rfdetr;
  auto request = launch_request();
  CHECK_THROWS(training_rank_request(request, 0, "store"));
  CHECK_THROWS(TrainingWorkerRole(request, -1));
  CHECK_THROWS(TrainingWorkerRole(request, 2));
  request.worker_plan = {{0, 2, 7, 5, 1, 0, "GPU-A", "0"}, {1, 2, 4, 5, 0, 0, "GPU-B", "1"}};
  for (auto selected : {TrainingTransport::Ordinary, TrainingTransport::CudaStore,
                        TrainingTransport::VulkanTransfer}) {
    request.transport = selected;
    for (int rank : {0, 1}) {
      const TrainingWorkerRole role(request, rank);
      CHECK(role.card() == rank);
      CHECK(role.local_rank() == 0);
      CHECK(role.same_card(rank));
      CHECK_FALSE(role.same_card(1 - rank));
      CHECK_FALSE(role.local_exchange());
      CHECK(role.transport() == selected);
      CHECK(role.communicator() == TrainingWorkerRole::Communicator{rank, 2});
    }
    check_rank_requests(request);
  }
  const auto settings = training_rank_environment(TrainingTransport::VulkanTransfer);
  CHECK(std::ranges::count(settings, std::string{"NCCL_VRAMSHARE_WRITE_ONLY_CE=1"}) == 1);
  CHECK(std::ranges::count(settings, std::string{"NCCL_VRAMSHARE_WRITE_ONLY_DIRECT=0"}) == 1);
  CHECK(std::ranges::count(settings, std::string{"NCCL_MULTI_RANK_GPU_ENABLE=0"}) == 1);
  request.worker_plan.clear();
  request.device_ids.push_back(6);
  request.numa_nodes.push_back(2);
  CHECK_THROWS(validate_train_placement(request));
  request.transport = TrainingTransport::Ordinary;
  const TrainingWorkerRole third(request, 2);
  CHECK(third.card() == 2);
  CHECK(third.communicator() == TrainingWorkerRole::Communicator{2, 3});
  CHECK_FALSE(TrainingWorkerRole(TrainRequest{}, 0).communicator());
}

TEST_CASE("Worker placement owns rank budgets separately from physical GPU selection",
          "[rfdetr][placement][dma_distributed]") {
  using namespace mmltk::backend::models::rfdetr;
  auto request = launch_request();
  request.worker_devices = {7, 7, 4, 4};
  auto plan = select_distributed_training_partitions(request);
  REQUIRE(plan.size() == 4);
  const TrainingBatchPartition partition(request);
  CHECK(partition.distribution().ranks == 4);
  CHECK(partition.distribution().minimum_rank_batch == 3);
  CHECK(std::ranges::equal(partition.card_totals(), std::array{6, 6}));
  constexpr std::array cards{0, 0, 1, 1};
  constexpr std::array locals{0, 1, 0, 1};
  for (int i = 0; i < 4; ++i) {
    const TrainingWorkerRole role(request, i);
    CHECK(role.card() == cards[i]);
    CHECK(role.local_rank() == locals[i]);
    CHECK(role.transport() == TrainingTransport::CudaStore);
    for (int j = 0; j < 4; ++j)
      CHECK(role.same_card(j) == (cards[i] == cards[j]));
    CHECK(plan[i].device_id == request.device_ids[cards[i]]);
    CHECK(plan[i].local_rank == locals[i]);
    CHECK(plan[i].numa_node == request.numa_nodes[cards[i]]);
    CHECK(plan[i].worker_budget == (i < 2 ? 3 : 2));
    plan[i].gpu_uuid = i < 2 ? "GPU-A" : "GPU-B";
    plan[i].cpu_affinity = std::to_string(i);
  }
  request.worker_plan = plan;
  CHECK(training_transport(request.transport, 2, true) == TrainingTransport::CudaStore);
  CHECK(training_transport(request.transport, 2, false) == TrainingTransport::Ordinary);
  CHECK(training_transport(TrainingTransport::VulkanTransfer, 2, true) ==
        TrainingTransport::VulkanTransfer);
  auto topology = mmltk::common::system::NumaTopology{};
  topology.cpus = {{0, 1, 0, 0}, {1, 1, 0, 1}, {2, 0, 1, 0}, {3, 0, 1, 1}};
  REQUIRE_NOTHROW(validate_training_cores(plan, topology));
  topology.cpus[1].core = 0;
  CHECK_THROWS(validate_training_cores(plan, topology));
  CHECK_THROWS(training_rank_request(request, 0, "store"));
  for (int scenario = 0; scenario < 7; ++scenario) {
    auto invalid = request;
    auto& ranks = invalid.worker_plan;
    switch (scenario) {
      case 0:
        ranks[0].cpu_affinity = "0-2";
        ranks[1].cpu_affinity = "2-3";
        break;
      case 1:
        ++ranks[0].worker_budget;
        --ranks[1].worker_budget;
        break;
      case 2:
        ranks[0].numa_node = ranks[1].numa_node = 0;
        break;
      case 3:
        invalid.cpu_affinity = "0-2";
        break;
      case 4:
        ranks[1].local_rank = 0;
        break;
      case 5:
        ranks[0].rank = 4;
        break;
      case 6:
        ranks.pop_back();
        break;
    }
    CHECK_THROWS(validate_train_placement(invalid));
  }
  for (auto selected : {TrainingTransport::CudaStore, TrainingTransport::VulkanTransfer,
                        TrainingTransport::NativeMultiRank}) {
    request.transport = selected;
    for (int rank = 0; rank < 4; ++rank) {
      const TrainingWorkerRole role(request, rank);
      CHECK(role.transport() == selected);
      if (selected == TrainingTransport::NativeMultiRank) {
        CHECK_FALSE(role.local_exchange());
        CHECK(role.communicator() == TrainingWorkerRole::Communicator{rank, 4});
      } else {
        CHECK(role.local_exchange());
        if (locals[rank] == 0)
          CHECK(role.communicator() == TrainingWorkerRole::Communicator{cards[rank], 2});
        else
          CHECK_FALSE(role.communicator());
      }
    }
    check_rank_requests(request);
  }
  auto balanced = request;
  balanced.batch_size = 30;
  balanced.rank_caps = {15, 15, 10, 10};
  balanced.rank_batches = {10, 10, 5, 5};
  balanced.normalization = TrainingNormalization::AlternateCardGlobal;
  CHECK_THROWS(validate_train_placement(balanced));
  balanced.transport = TrainingTransport::CudaStore;
  check_rank_requests(balanced);
  balanced.automatic_batches = true;
  check_rank_requests(balanced);
  auto unbound = training_rank_request(request, 1, "store");
  unbound.transport = TrainingTransport::Ordinary;
  CHECK_THROWS(validate_train_placement(unbound));
  request.transport = TrainingTransport::Ordinary;
  request.worker_plan[2].gpu_uuid = "GPU-A";
  CHECK_THROWS(validate_train_placement(request));
  request.worker_plan.clear();
  request.worker_devices = {7, 4, 7, 4};
  CHECK_THROWS(validate_train_placement(request));
  request.worker_devices.clear();
  request.device_ids = {7, 7};
  CHECK_THROWS(validate_train_placement(request));
  request.device_ids = {7, 4};
  request.transport = TrainingTransport::NativeMultiRank;
  CHECK_THROWS(validate_train_placement(request));
}
