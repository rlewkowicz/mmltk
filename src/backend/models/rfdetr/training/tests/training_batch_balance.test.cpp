#include "backend/ml/torch/tests/catch_support.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "distributed/detail/training_batch_balance.h"
#include "input/detail/training_data_plan.h"
#include "backend/data/loading/dataset_index_schedule.h"
#include "training_partition.h"
#include "pch_std.h"

namespace {
namespace r = mmltk::backend::models::rfdetr;
namespace balance = r::detail;

r::TrainRequest paired() {
  r::TrainRequest request;
  request.device_ids = {3, 1};
  request.worker_devices = {3, 3, 1, 1};
  request.transport = r::TrainingTransport::CudaStore;
  request.train_compiled_path = "train.bin";
  request.val_compiled_path = "val.bin";
  request.output_dir = "output";
  request.weights_path = "seed.pt";
  request.batch_size = 30;
  std::vector<r::TrainingWorker> workers;
  for (int rank = 0; rank < 4; ++rank) {
    const r::TrainingWorkerRole role(request, rank);
    workers.push_back({rank, 4, request.worker_devices[rank], 0, role.card(), role.local_rank(),
                       role.card() ? "GPU-B" : "GPU-A", std::to_string(rank)});
  }
  request.worker_plan = std::move(workers);
  return request;
}

TEST_CASE("Global draw order, suffix and logical K survive physical repartition",
          "[rfdetr][training][batch][dma_parity]") {
  auto request = paired();
  const std::vector<std::vector<int>> allocations{
    {10, 10, 5, 5}, {5, 5, 10, 10}, {8, 8, 7, 7}, {0, 15, 0, 15}, {0, 0, 0, 30}};
  for (auto [lanes, accumulation] : {std::pair{1, 1}, std::pair{2, 1}, std::pair{1, 2}}) {
    request.lanes = lanes;
    request.grad_accum_steps = accumulation;
    const auto facts = r::derive_execution_facts(request, 0);
    CHECK(facts.microbatches_per_attempt == static_cast<std::uint64_t>(lanes * accumulation));
    CHECK(facts.effective_batch_per_model == 30 * facts.microbatches_per_attempt);
    CHECK(r::training_execution_lanes(request) == 1);
    r::TrainingDataPlan plan(std::vector<r::TrainingImageClasses>(131), 1, request);
    const auto epoch = plan.epoch(0, 2);
    REQUIRE(epoch->unused_tail == 11);
    REQUIRE(epoch->microbatches == 4);
    for (const auto& allocation : allocations) {
      request.rank_batches = allocation;
      const r::TrainingBatchPartition partition(request);
      REQUIRE(std::ranges::equal(partition.counts(), allocation));
      const std::array totals{allocation[0] + allocation[1], allocation[2] + allocation[3]};
      REQUIRE(std::ranges::equal(partition.card_totals(), totals));
      std::uint64_t prefix = 0;
      for (int rank = 0; rank < 4; ++rank) {
        const auto worker = r::training_rank_request(request, rank, "store");
        const r::TrainingBatchPartition local_partition(worker);
        REQUIRE(std::ranges::equal(local_partition.card_totals(), totals));
        const auto slice = local_partition.slice(rank);
        REQUIRE(slice.begin == prefix);
        REQUIRE(slice.count == static_cast<std::uint64_t>(allocation[rank]));
        const auto local = plan.rank_schedule(*epoch, slice);
        REQUIRE(local->draw_keys.size() == epoch->microbatches * slice.count);
        for (std::size_t micro = 0; micro < epoch->microbatches; ++micro)
          for (std::size_t i = 0; i < slice.count; ++i) {
            const auto occurrence = micro * slice.count + i;
            const auto global = micro * 30 + prefix + i;
            CHECK(local->draw_keys[occurrence] == epoch->schedule->draw_keys[global]);
            CHECK(local->image_indices[occurrence] == epoch->schedule->image_indices[global]);
            CHECK(local->microbatch_keys[micro] == epoch->schedule->microbatch_keys[micro]);
          }
        prefix += allocation[rank];
      }
      CHECK(prefix == 30);
    }
    request.rank_batches.clear();
    auto single = request;
    single.worker_devices.clear();
    single.worker_plan.clear();
    CHECK(r::training_execution_lanes(single) == lanes);
    CHECK(r::derive_execution_facts(single, 0) == facts);
    const auto trial = balance::batch_trial_draws(*epoch, 30);
    REQUIRE(trial->attempts == 4);
    CHECK(trial->schedule->draw_keys.front() == epoch->schedule->draw_keys.front());
    CHECK(trial->schedule->draw_keys.back() == epoch->schedule->draw_keys.back());
  }
}

TEST_CASE("Training caps water fill equally, reject missing capacity and preserve zero counts",
          "[rfdetr][training][batch]") {
  auto request = paired();
  const r::TrainingBatchPartition balanced(request);
  CHECK(std::ranges::equal(balanced.counts(), std::array{8, 8, 7, 7}));
  CHECK(balanced.distribution() == r::TrainingBatchDistribution{4, 7, 8});
  request.rank_caps = {0, 5, 12, 20};
  const r::TrainingBatchPartition capped(request);
  CHECK(std::ranges::equal(capped.counts(), std::array{0, 5, 12, 13}));
  CHECK(std::ranges::equal(capped.card_totals(), std::array{5, 25}));
  CHECK(capped.distribution() == r::TrainingBatchDistribution{4, 0, 13});
  request.rank_batches = {1, 4, 12, 13};
  CHECK_THROWS(r::TrainingBatchPartition{request});
  request.rank_batches.clear();
  for (const auto& caps :
       {std::vector{0, 4, 12, 12}, std::vector{10, 10, 10}, std::vector{10, 10, 10, -1}}) {
    request.rank_caps = caps;
    CHECK_THROWS(r::TrainingBatchPartition{request});
  }
  request.rank_caps.clear();
  for (const auto& bad : {std::vector{10, 10, 5}, std::vector{10, 10, 5, 4},
                          std::vector{31, 0, 0, -1}, std::vector{15, 15, 1, -1}}) {
    request.rank_batches = bad;
    CHECK_THROWS(r::TrainingBatchPartition{request});
  }
  request.rank_batches.clear();
  request.batch_size = 2;
  const r::TrainingBatchPartition empty(request);
  CHECK(std::ranges::equal(empty.counts(), std::array{1, 1, 0, 0}));
  CHECK(empty.slice(3).begin == 2);
  CHECK_THROWS(empty.slice(4));
  request.batch_size = 0;
  CHECK_THROWS(r::TrainingBatchPartition{request});
  constexpr int limit = std::numeric_limits<int>::max();
  request.batch_size = static_cast<std::size_t>(limit) + 1;
  CHECK_THROWS(r::TrainingBatchPartition{request});
  request.batch_size = limit;
  request.rank_batches = {limit, limit, 0, 0};
  CHECK_THROWS(r::TrainingBatchPartition{request});
  request.rank_batches = {limit, 0, 0, 0};
  const r::TrainingBatchPartition full(request);
  CHECK(full.slice(3).begin == static_cast<std::uint64_t>(limit));
  CHECK(std::ranges::equal(full.card_totals(), std::array{limit, 0}));
  CHECK(std::ranges::equal(balanced.counts(), std::array{8, 8, 7, 7}));
}

TEST_CASE("Automatic counts require repeatable improvement in three slowest completion windows",
          "[rfdetr][training][batch]") {
  auto request = paired();
  request.rank_batches = {10, 10, 5, 5};
  const auto initial = request.rank_batches;
  const r::TrainingBatchPartition partition(request);
  std::set<std::vector<int>> measured;
  bool deadline = false;
  double tail = .95;
  const auto run = [&](const r::TrainRequest& candidate, const r::TrainingBatchPartition& batches) {
    REQUIRE(std::ranges::equal(batches.counts(), candidate.rank_batches));
    const auto& n = candidate.rank_batches;
    REQUIRE(std::ranges::equal(batches.card_totals(), std::array{n[0] + n[1], n[2] + n[3]}));
    REQUIRE(measured.insert(candidate.rank_batches).second);
    balance::TrainingBatchMeasurement sample;
    sample.elapsed.resize(4, {.2, .2, .2});
    sample.elapsed[1] = candidate.rank_batches == initial
                            ? balance::TrainingBatchWindows{1., 1., 1.}
                            : balance::TrainingBatchWindows{.8, .8, tail};
    sample.input_and_compute = sample.elapsed;
    sample.grant.card_peak_bytes = {1000, 2000};
    sample.grant.card_baseline_bytes = {500, 1000};
    sample.grant.rank_workers = {4, 4, 4, 4};
    sample.deadline = deadline;
    return sample;
  };
  const auto manual = balance::search_training_batches(request, partition, run);
  CHECK(manual.counts == initial);
  CHECK(manual.candidates == 1);
  request.automatic_batches = true;
  measured.clear();
  const auto stable = balance::search_training_batches(request, partition, run);
  CHECK(stable.counts == initial);
  CHECK(stable.candidates <= 16);
  measured.clear();
  tail = .94;
  const auto improved = balance::search_training_batches(request, partition, run);
  CHECK(improved.counts == std::vector<int>{8, 8, 7, 7});
  CHECK(improved.candidates <= 16);
  measured.clear();
  const auto constrained = balance::search_training_batches(
      request, partition, [&](const auto& candidate, const auto& batches) {
        auto sample = run(candidate, batches);
        sample.feasible = candidate.rank_batches == initial;
        return sample;
      });
  CHECK(constrained.counts == initial);
  // A candidate fitting just the earlier training peak would win on time.
  // Only the simultaneous demand with retained owners may enter ranking.
  measured.clear();
  const auto charged = [&](const auto& candidate, const auto& batches) {
    auto sample = run(candidate, batches);
    const auto baseline = sample.grant.card_baseline_bytes[0];
    const auto before = sample.grant.card_peak_bytes[0];
    constexpr std::uint64_t total = 1300, reserve = 100;
    REQUIRE(balance::training_memory_fits(baseline, total, reserve, before - baseline));
    auto& peak = sample.grant.card_peak_bytes[0];
    peak = candidate.rank_batches == initial ? 1200 : 1201;
    sample.feasible = balance::training_memory_fits(baseline, total, reserve, peak - baseline);
    return sample;
  };
  const auto resident = balance::search_training_batches(request, partition, charged);
  CHECK(resident.counts == initial);
  CHECK(resident.grant.card_peak_bytes.front() == 1200);
  measured.clear();
  auto fixed = request;
  fixed.automatic_batches = false;
  fixed.rank_batches = {8, 8, 7, 7};
  CHECK_THROWS(balance::search_training_batches(fixed, r::TrainingBatchPartition(fixed), charged));
  CHECK(measured.size() == 1);
  measured.clear();
  deadline = true;
  CHECK(balance::search_training_batches(request, partition, run).candidates == 1);
  CHECK_THROWS(balance::search_training_batches(request, partition, [](const auto&, const auto&) {
    return balance::TrainingBatchMeasurement{};
  }));
  int attempts = 0;
  CHECK_THROWS(balance::search_training_batches(
      request, partition, [&](const auto&, const auto&) -> balance::TrainingBatchMeasurement {
        ++attempts;
        throw std::bad_alloc();
      }));
  CHECK(attempts == 1);
}

TEST_CASE("A grant reserves remaining demand after simultaneous resident allocations",
          "[rfdetr][training][dma_balance]") {
  r::TrainRequest request;
  CHECK_FALSE(r::requires_training_grant(request));
  request.desktop_reserve_mib++;
  CHECK(r::requires_training_grant(request));
  request = {};
  request.rank_caps = {10};
  CHECK(r::requires_training_grant(request));
  request.rank_caps.clear();
  request.rank_batches = {1};
  CHECK(r::requires_training_grant(request));
  CHECK(balance::training_memory_fits(2, 11, 2, 7));
  CHECK(balance::training_memory_fits(9, 11, 2, 7, 9));
  CHECK_FALSE(balance::training_memory_fits(10, 11, 2, 7, 9));
  CHECK_FALSE(balance::training_memory_fits(8, 11, 2, 7));
  CHECK(balance::training_memory_fits(8, 11, 2, 7, 6));
  CHECK_FALSE(balance::training_memory_fits(8, 11, 2, 7, 5));
  CHECK_FALSE(balance::training_memory_fits(10, 11, 2, 7, 7));
  CHECK_FALSE(balance::training_memory_fits(10, 11, 1, std::numeric_limits<std::uint64_t>::max()));
}
}  // namespace
