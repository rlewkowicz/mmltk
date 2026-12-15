#include <catch2/catch_test_macros.hpp>
#include <stdexcept>
#include "src/backend/models/rfdetr/training/training_partition.h"
#include "src/common/system/numa_topology.h"
TEST_CASE("Distributed ranks resolve independent known and unknown GPU locality", "[rfdetr][placement][topology]") {
 using namespace mmltk::backend::models::rfdetr;
 using namespace mmltk::common::system;
 const NumaTopology topology{.permitted_cpus = {2, 8}, .permitted_nodes = {0, 3}, .cpus = {{2, 0, 0, 0}, {8, 3, 1, 0}}, .nodes = {{0, 4096}, {3, 4096}}};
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
 for (const auto& rank : ranks) CHECK_THROWS_AS(resolve_placement(topology, -1, rank.numa_node), std::invalid_argument);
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

TEST_CASE("Worker placement owns rank budgets separately from physical GPU selection","[rfdetr][placement][dma_distributed]") {
 using namespace mmltk::backend::models::rfdetr;
 TrainRequest request;
 request.device_ids={7,4};
 request.worker_devices={7,7,4,4};
 request.workers=10;
 request.batch_size=12;
 request.numa_nodes={1,0};
 auto plan=select_distributed_training_partitions(request);
 REQUIRE(plan.size()==4);
 CHECK(derive_training_batch_distribution(request).ranks==4);
 CHECK(derive_training_batch_distribution(request).minimum_rank_batch==3);
 for (unsigned i=0;i<4;++i) {
  CHECK(plan[i].device_id==request.device_ids[i/2]);
  CHECK(plan[i].local_rank==static_cast<int>(i%2));
  CHECK(plan[i].worker_budget==(i<2?3:2));
  plan[i].gpu_uuid=i<2?"GPU-A":"GPU-B";
  plan[i].cpu_affinity=std::to_string(i);
 }
 request.worker_plan=plan;
 CHECK(training_transport(request.transport,2,true)==TrainingTransport::CudaStore);
 CHECK(training_transport(request.transport,2,false)==TrainingTransport::Ordinary);
 CHECK(training_transport(TrainingTransport::VulkanTransfer,2,true)==TrainingTransport::VulkanTransfer);
 auto topology=mmltk::common::system::NumaTopology{.cpus={{0,1,0,0},{1,1,0,1},{2,0,1,0},{3,0,1,1}}};
 REQUIRE_NOTHROW(validate_training_cores(plan,topology));
 topology.cpus[1].core=0;
 CHECK_THROWS(validate_training_cores(plan,topology));
 for (int scenario=0;scenario<4;++scenario) {
  auto invalid=request;
  auto& ranks=invalid.worker_plan;
  switch(scenario) {
   case 0: ranks[0].cpu_affinity="0-2";ranks[1].cpu_affinity="2-3";break;
   case 1: ++ranks[0].worker_budget;--ranks[1].worker_budget;break;
   case 2: ranks[0].numa_node=ranks[1].numa_node=0;break;
   case 3: invalid.cpu_affinity="0-2";break;
  }
  CHECK_THROWS(validate_train_placement(invalid));
 }
 for (const auto& placement:plan) {
  auto worker=request;
  worker.distributed_worker=true;
  worker.distributed_rank=placement.rank;
  worker.distributed_world_size=4;
  worker.distributed_store_path="/tmp/launch";
  apply_training_partition(worker,placement);
  REQUIRE_NOTHROW(validate_train_placement(worker));
  CHECK(derive_training_batch_distribution(worker).ranks==4);
  auto resumed=reusable_train_request(worker);
  CHECK(resumed.worker_plan==plan);
  CHECK(resumed.device_ids==request.device_ids);
  CHECK(resumed.workers==request.workers);
  CHECK_FALSE(resumed.distributed_worker);
  worker.cpu_affinity="100";
  CHECK_THROWS(validate_train_placement(worker));
 }
 request.worker_plan[2].gpu_uuid="GPU-A";
 CHECK_THROWS(validate_train_placement(request));
 request.worker_plan.clear();
 request.worker_devices={7,4,7,4};
 CHECK_THROWS(validate_train_placement(request));
 request.worker_devices.clear();
 request.device_ids={7,7};
 CHECK_THROWS(validate_train_placement(request));
 request.device_ids={7,4};
 request.transport=TrainingTransport::NativeMultiRank;
 CHECK_THROWS(validate_train_placement(request));
}
