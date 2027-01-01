#include "backend/ml/torch/tests/catch_support.h"
#include "test_support/gpu/cuda_test_utils.hpp"
#include "distributed_launch.h"
#include "training_partition.h"
#include "training_gradient_fixture.h"
#include "session_fixture.h"
#include "checkpoint/training_continuation_fixture.h"
#include "checkpoint/detail/training_artifact.h"
#include "checkpoint/detail/training_document.h"
#include "distributed/detail/training_batch_balance.h"
#include "frameworks/reflection/reflected_field_policy.h"
#include "pch_std.h"
#include "checkpoint/detail/training_session_checkpoint.h"
#include "backend/models/rfdetr/contract/training_metrics.h"
#include "backend/data/loading/data_loading_options.h"
#include "backend/data/loading/compiled_source_reader.h"
#include "backend/data/tests/test_fixture.h"
#include "entrypoints/cli/tests/support/cli_path.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include "common/system/pcie_path.h"
#include "common/io/file_digest.h"
#include "frameworks/gpu/memory/dma_capability.h"
#include "frameworks/gpu/image/device_context.h"
#include "frameworks/gpu/image/image_geometry.h"
#include "frameworks/gpu/image/image_types.h"
#include "frameworks/gpu/image/image_source_binding.h"
#include "frameworks/gpu/image/image_workspace.h"
#include "frameworks/gpu/image/image_pixel_history.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/memory/device_dma_session.h"
#include "test_support/filesystem_test_utils.hpp"
#include "test_support/process/environment_test_utils.hpp"
#include <catch2/generators/catch_generators.hpp>
#include "pch_json.h"
#include <torch/types.h>
#include <torch/csrc/distributed/c10d/FileStore.hpp>
#include "pch_linux.h"

namespace {
namespace r = mmltk::backend::models::rfdetr;
namespace gpu = mmltk::frameworks::gpu;
namespace tc = mmltk::backend::ml::cuda;
namespace support = mmltk::testsupport;
using nlohmann::json;
using r::TrainingTransport;
using Clock = std::chrono::steady_clock;
using Lease = gpu::DeviceDmaPool::Lease;
constexpr gpu::DmaCompletion visible{.original = true, .visible = true, .valid_payload = true};

std::array<int, 2> devices() {
  auto selected = r::testsupport::selected_devices();
  for (auto ordinal : selected) {
    auto* pool = gpu::DeviceDmaSession::Application().Find(ordinal);
    REQUIRE(pool);
    const auto verified = pool->Recheck();
    INFO(verified.reason);
    REQUIRE(verified.state == gpu::DmaState::CheckPending);
    REQUIRE(verified.slot_count == 10);
    REQUIRE(verified.slot_bytes == 11059200);
  }
  return selected;
}

void four_workers(r::TrainRequest& request, const std::array<int, 2>& selected) {
  request.device_ids.assign_range(selected);
  request.worker_devices = {selected[0], selected[0], selected[1], selected[1]};
}

auto inspect_zero_bn_run(const std::filesystem::path& output) {
  auto telemetry = r::decode_training_run_json(support::read_text_file(output / "run.json"));
  CHECK(telemetry.execution.active_batch_norm == 0);
  return telemetry;
}

gpu::DmaRequest frame(unsigned width, unsigned height, std::uint64_t generation = 1) {
  const auto bytes = width * height * 3;
  return {.key = {.generation = generation, .useful_bytes = bytes},
          .view = {{gpu::SourceLayout::Packed, gpu::SourceChannels::Rgb, gpu::SourceElement::U8,
                    width, height, 3 * width},
                   0,
                   bytes},
          .padded_bytes = gpu::kDmaSlotBytes,
          .producer = gpu::DmaProducer::Cuda};
}

std::shared_ptr<gpu::DmaImageRead> initialized(gpu::DeviceDmaPool& pool,
                                               const gpu::DmaRequest& request,
                                               unsigned char value) {
  pool.context().Bind();
  auto write = pool.Reserve(request);
  REQUIRE(write);
  const auto access = write.TrySubmitDeferred();
  REQUIRE(access);
  REQUIRE(cuMemsetD8(access->address, value, request.key.useful_bytes) == CUDA_SUCCESS);
  REQUIRE(cuCtxSynchronize() == CUDA_SUCCESS);
  return gpu::DmaImageRead::Retain<gpu::DmaImageRead>(&pool, write.PublishAndRead(visible),
                                                      access->address);
}

void rank_case(bool paired, TrainingTransport transport, std::string scenario,
               bool success = true) {
  const auto selected = devices();
  const support::ScopedTempDir root("distributed-dma");
  auto workers = r::testsupport::start_distributed_workers(root / "session", selected, scenario,
                                                           paired, transport);
  REQUIRE(workers.size() == (paired ? 4 : 2));
  for (auto& worker : workers) {
    const auto result = worker.get();
    INFO(result.output);
    CHECK_FALSE(result.setup_failure);
    REQUIRE(WIFEXITED(result.status));
    CHECK(WEXITSTATUS(result.status) == (success ? 0 : 1));
    if (!success)
      CHECK(result.output.contains("failed: " + scenario));
  }
}

TEST_CASE("Guarded interprocess publications retain all ranks, scalar flags and exact odd bytes",
          "[dma_distributed][nccl]") {
  const bool paired = GENERATE(false, true);
  const auto route = GENERATE(TrainingTransport::CudaStore, TrainingTransport::VulkanTransfer);
  CAPTURE(route, paired);
  rank_case(paired, route, "publication");
}

TEST_CASE(
    "Hierarchical SyncBatchNorm matches each concatenated oracle across drained scope changes",
    "[training][dma_distributed][normalization][dma_bn]") {
  const auto selected = devices();
  const support::ScopedTempDir root("distributed-normalization");
  const auto policy =
      GENERATE(r::TrainingNormalization::Global, r::TrainingNormalization::AlternateCardGlobal);
  const auto transport = GENERATE(TrainingTransport::CudaStore, TrainingTransport::VulkanTransfer);
  r::TrainRequest request;
  four_workers(request, selected);
  request.train_compiled_path = request.val_compiled_path = request.weights_path = root / "fixture";
  request.output_dir = root.path();
  request.normalization = policy;
  request.transport = transport;
  request.batch_size = 30;
  int test = 0;
  for (const auto& counts :
       {std::vector{10, 10, 5, 5}, std::vector{5, 5, 10, 10}, std::vector{0, 0, 30, 0}}) {
    CAPTURE(counts, policy, transport);
    request.rank_batches = counts;
    auto workers = r::testsupport::start_distributed_workers(root / std::to_string(test++), request,
                                                             r::testsupport::kNormalizationRun,
                                                             std::array{3, 1, 2, 0});
    r::testsupport::require_successful_workers(workers, request.worker_devices);
  }
}

TEST_CASE("Hierarchical gradient SUM and clocks follow the same global objective at B30",
          "[training][dma_distributed][unequal_batch][dma_parity]") {
  const auto selected = devices();
  const support::ScopedTempDir root("distributed-fixed-work");
  r::TrainRequest request;
  request.device_ids.assign_range(selected);
  request.train_compiled_path = request.val_compiled_path = request.weights_path = root / "fixture";
  request.output_dir = root.path();
  request.transport = TrainingTransport::CudaStore;
  request.batch_size = 30;
  int case_id = 0;
  const std::vector<std::vector<int>> placements{
    {20, 10}, {10, 10, 5, 5}, {8, 8, 7, 7}, {5, 5, 10, 10}, {0, 18, 12, 0}};
  for (const auto& counts : placements) {
    if (counts.size() == 4)
      request.worker_devices = {selected[0], selected[0], selected[1], selected[1]};
    request.rank_batches = counts;
    for (const auto& [lanes, accumulation] : {std::pair{1, 1}, std::pair{2, 1}, std::pair{1, 2}}) {
      CAPTURE(counts, lanes, accumulation);
      request.lanes = lanes;
      request.grad_accum_steps = accumulation;
      auto workers = r::testsupport::start_distributed_workers(
          root / std::to_string(case_id++), request, r::testsupport::kBalanceRun, {});
      r::testsupport::require_successful_workers(workers, r::training_devices(request));
    }
  }
}

void require_same_training_progress(const r::TrainingSessionAdmission& control,
                                    const r::TrainingSessionAdmission& candidate) {
  const auto& left = control.continuation(0).values;
  const auto& right = candidate.continuation(0).values;
  REQUIRE(control.manifest().initialization == candidate.manifest().initialization);
  REQUIRE(control.manifest().configuration == candidate.manifest().configuration);
  REQUIRE(control.manifest().validation == candidate.manifest().validation);
  REQUIRE(control.plan() == candidate.plan());
  REQUIRE(left.schedule == right.schedule);
  REQUIRE(left.data == right.data);
  REQUIRE(left.epoch_policy == right.epoch_policy);
  REQUIRE(left.ema_completed_updates == right.ema_completed_updates);
  REQUIRE(left.grad_scaler_scale == right.grad_scaler_scale);
  REQUIRE(left.grad_scaler_growth_tracker == right.grad_scaler_growth_tracker);
  REQUIRE(left.epoch_metrics.microbatches == right.epoch_metrics.microbatches);
  // These are independently executed trajectories, including a replay from
  // restored initial state. Adaptive sampling can amplify ordinary GPU roundoff.
  // Keep chronology, archive structure and integral state exact; the paired
  // quality campaign owns acceptance of the resulting floating-point models.
  json differences{{"event", "test.training_trajectory_difference"}, {"quality_qualified", false}};
  const auto scalar = [&](const auto& metric, double expected, double actual) {
    CAPTURE(metric, expected, actual);
    REQUIRE(std::isfinite(expected));
    REQUIRE(std::isfinite(actual));
    differences["metrics"][metric] = {{"control", expected}, {"candidate", actual}};
  };
  scalar("loss_sum", left.epoch_metrics.loss_sum, right.epoch_metrics.loss_sum);
  scalar("class_loss_sum", left.epoch_metrics.class_loss_sum, right.epoch_metrics.class_loss_sum);
  scalar("box_loss_sum", left.epoch_metrics.box_loss_sum, right.epoch_metrics.box_loss_sum);
  mmltk::frameworks::reflection::visit_materialized_members<r::TrainingScalars>(
      [&]<class Field>(const auto& field) {
        const auto& a = left.epoch_metrics.scalar_sums.*Field::pointer;
        const auto& b = right.epoch_metrics.scalar_sums.*Field::pointer;
        CAPTURE(field.member_name);
        REQUIRE(a.has_value() == b.has_value());
        if (a)
          scalar(field.member_name, *a, *b);
      });
  for (const auto* key : {"state", "optimizer", "ema_state"}) {
    CAPTURE(key);
    torch::serialize::InputArchive expected, actual;
    control.model(0).admitted_archive()->read(key, expected);
    candidate.model(0).admitted_archive()->read(key, actual);
    double maximum_difference{};
    std::size_t floating_tensors{}, outside_previous_bound{};
    r::testsupport::compare_checkpoint_archive(
        expected, actual, [&](const auto& name, const torch::Tensor& a, const torch::Tensor& b) {
          CAPTURE(name);
          REQUIRE(a.sizes() == b.sizes());
          REQUIRE(a.scalar_type() == b.scalar_type());
          if (!a.is_floating_point())
            REQUIRE(torch::equal(a, b));
          else if (a.numel()) {
            REQUIRE(std::isfinite(a.abs().max().item<double>()));
            REQUIRE(std::isfinite(b.abs().max().item<double>()));
            ++floating_tensors;
            outside_previous_bound += !torch::allclose(b, a, 2.e-5, 2.e-6);
            maximum_difference = std::max(
                maximum_difference,
                (b.to(torch::kFloat64) - a.to(torch::kFloat64)).abs().max().item<double>());
          }
        });
    differences["archives"][key] = {
      {"floating_tensors", floating_tensors},
      {"outside_previous_repeatability_bound", outside_previous_bound},
      {"maximum_difference", maximum_difference}};
  }
  std::cout << differences.dump() << '\n';
}

TEST_CASE(
    "Real file DMA training keeps the same draws, suffix and grant across four-worker placement "
    "and Resume",
    "[training][dma_distributed][dma_parity]") {
  namespace data = mmltk::backend::data;
  namespace fixture = r::testsupport;
  const auto selected = devices();
  const support::ScopedTempDir root("four-worker-draws");
  data::testsupport::PhysicalTargets targets(false, root.path());
  auto base = fixture::prepare_training_family(root / "source", "rf-detr-seg-nano", 131, 39).second;
  four_workers(base, selected);
  {
    // Fixed numerical partitions require every source and donor to be reachable
    // on each card. The storage-affinity cases separately exercise restricted
    // shards and impossible shares; discover this fixture's common real routes.
    const auto probe = data::CompiledDataset::open(
        targets.publish(base.train_compiled_path, root / "route-probe"));
    auto common = (std::uint64_t{1} << targets.layout.destinations.size()) - 1;
    for (const auto device : selected) {
      auto* pool = gpu::DeviceDmaSession::Application().Find(device);
      REQUIRE(pool);
      pool->context().Bind();
      data::CompiledSourceReader reader(
          probe, *pool, data::data_loading_options(data::SourceTransfer::DmaRequired),
          {.compatible_shards = true});
      const auto mask = reader.admitted_shards();
      common &= mask;
      std::cout << json{{"event", "test.training_storage_fixture"},
                        {"device", device},
                        {"admitted_shards", mask},
                        {"common_shards", common}}
                       .dump()
                << '\n';
    }
    REQUIRE(common != 0);
    auto destinations = std::move(targets.layout.destinations);
    targets.layout.destinations.clear();
    for (std::size_t i = 0; i < destinations.size(); ++i)
      if (common & (std::uint64_t{1} << i))
        targets.layout.destinations.push_back(std::move(destinations[i]));
    targets.layout.shards = static_cast<std::uint32_t>(targets.layout.destinations.size());
  }
  base.train_compiled_path = targets.publish(base.train_compiled_path, root / "compiled");
  base.val_compiled_path = base.train_compiled_path;
  base.test_compiled_path = base.train_compiled_path;
  base.transport = TrainingTransport::CudaStore;
  base.source_transfer = data::SourceTransfer::DmaRequired;
  base.batch_size = 30;
  base.workers = 8;
  base.lanes = 2;
  base.epochs = 1;
  base.gpu_augmentation.enabled = true;
  base.gpu_augmentation.copy_paste_probability = .5F;
  std::optional<r::TrainingDataContinuation> reference;
  std::optional<r::TrainingSessionAdmission> solo;
  json reference_draws;
  int number = 0;
  const auto launch = [&](const r::TrainRequest& request) {
    std::filesystem::create_directories(request.output_dir);
    return fixture::start_distributed_workers(request.output_dir / "rendezvous", request,
                                              fixture::kScratchRun, {});
  };
  const auto run = [&](const r::TrainRequest& request) {
    CAPTURE(request.output_dir, request.device_ids, request.worker_devices, request.rank_batches);
    auto workers = launch(request);
    const auto placement = r::training_devices(request);
    fixture::require_successful_workers(workers, placement);
    for (std::size_t rank = 0; rank < placement.size(); ++rank) {
      if (std::getenv("MMLTK_TEST_TRAINING_TRAJECTORY_TRACE")) {
        const auto observation = json::parse(support::read_text_file(
            request.output_dir / ("trajectory-" + std::to_string(rank) + ".json")));
        std::cout << json{{"event", "test.training_trajectory"},
                          {"output", request.output_dir.string()},
                          {"rank", rank},
                          {"devices", placement},
                          {"observation", observation}}
                         .dump()
                  << std::endl;
      }
      const auto draws = json::parse(support::read_text_file(
          request.output_dir / ("draws-" + std::to_string(rank) + ".json")));
      REQUIRE(draws.size() == 1);
      REQUIRE(draws.front().at("images") == 120);
      REQUIRE(draws.front().at("unused") == 11);
      if (request.epochs == 1) {
        if (reference_draws.is_null())
          reference_draws = draws;
        REQUIRE(draws == reference_draws);
      }
    }
    const r::TrainingSessionAdmission session(request.output_dir / "session.json");
    const auto& stored = session.continuation(0);
    const auto& saved = stored.values;
    const auto telemetry = inspect_zero_bn_run(request.output_dir);
    CHECK(telemetry.execution.rank_batches == stored.configuration.rank_batches);
    CHECK(static_cast<const r::TrainingBatchGrant&>(telemetry.execution) == saved.batch_grant);
    CHECK(saved.batch_grant.rank_workers.size() == placement.size());
    CHECK(saved.batch_grant.test_identity ==
          (request.test_compiled_path.empty() ? std::string{} : session.manifest().validation));
    REQUIRE(saved.batch_grant.card_peak_bytes.size() == request.device_ids.size());
    REQUIRE(saved.batch_grant.card_baseline_bytes.size() == request.device_ids.size());
    REQUIRE(telemetry.execution.training.admitted_capacity ==
            static_cast<std::uint64_t>(r::training_execution_lanes(request)));
    if (request.rank_batches == std::vector<int>{10, 10, 5, 5} && !request.automatic_batches)
      REQUIRE(telemetry.execution.card_batches == std::vector<int>{20, 10});
    CHECK(saved.schedule.consumed_attempts == 2U * request.epochs);
    CHECK(saved.schedule.consumed_microbatches == 4U * request.epochs);
    CHECK(saved.schedule.successful_updates == saved.schedule.consumed_attempts);
    CHECK(saved.ema_completed_updates ==
          static_cast<std::int64_t>(saved.schedule.consumed_attempts));
    CHECK(session.plan().shards.front().images.size() == 131);
    if (request.epochs == 1) {
      if (!reference)
        reference = saved.data;
      CHECK(saved.data == *reference);
      if (solo)
        require_same_training_progress(*solo, session);
    }
    if (request.normalization == r::TrainingNormalization::AlternateCardGlobal) {
      CHECK(saved.normalization.layers.empty());
      CHECK(saved.normalization.members == request.worker_devices);
      CHECK(saved.normalization.card_scope == (request.epochs % 2 == 1));
    }
    return std::pair{stored.configuration.rank_batches, saved.batch_grant};
  };
  // Single-device and two-worker controls admit two actual physical lanes.
  // Paired placements keep L=2, A=1, K=2 with one execution lane each.
  for (const auto& counts : {std::vector{30}, std::vector{20, 10}, std::vector{15, 15}}) {
    auto request = base;
    request.worker_devices.clear();
    request.execution_lanes = 2;
    request.rank_batches = counts;
    if (counts.size() == 1) {
      request.device_ids.resize(1);
      request.device_id = selected.front();
      request.transport = TrainingTransport::Ordinary;
    }
    request.output_dir = root / std::to_string(number++);
    REQUIRE(run(request).first == counts);
    if (counts.size() == 1) {
      solo.emplace(request.output_dir / "session.json");
      // A profiled cohort without a final test cannot spend the same grant
      // on another validation runtime after Resume.
      request.output_dir = root / "no-test";
      request.test_compiled_path.clear();
      const auto covered = run(request);
      REQUIRE(covered.second.test_identity.empty());
      r::normalize_train_resume_request(request, request.output_dir / "session.json");
      request.output_dir = root / "uncovered-test";
      request.test_compiled_path = request.val_compiled_path;
      request.epochs = 2;
      auto workers = launch(request);
      std::size_t returned{};
      fixture::visit_distributed_results(
          workers, r::training_devices(request),
          [&](std::size_t rank, const fixture::WorkerResult& result) {
            CAPTURE(rank, result.status, result.output, result.cause);
            ++returned;
            CHECK_FALSE(result.setup_failure);
            CHECK(result.retired);
            CHECK(WIFEXITED(result.status));
            if (WIFEXITED(result.status))
              CHECK(WEXITSTATUS(result.status) != 0);
            CHECK((result.cause + result.output)
                      .contains("training memory grant does not cover the active final test"));
          });
      REQUIRE(returned == 1);
      for (const auto* name : {"draws-0.json", "run.json", "session.json"})
        CHECK_FALSE(std::filesystem::exists(request.output_dir / name));
    }
  }
  base.execution_lanes = 1;
  for (const auto& counts : {std::vector{10, 10, 5, 5}, std::vector{8, 8, 7, 7},
                             std::vector{5, 5, 10, 10}, std::vector{0, 15, 15, 0}}) {
    CAPTURE(counts);
    auto request = base;
    request.output_dir = root / std::to_string(number++);
    request.rank_batches = counts;
    if (!counts.front())
      request.transport = TrainingTransport::VulkanTransfer;
    if (counts.front() == 5)
      request.rank_caps = {5, 5, 10, 10};
    CHECK(run(request).first == counts);
  }
  {
    // Exercise two real zero-BN trajectories, each with an EMA backup,
    // periodic averaging, post-validation training and selected final test.
    auto periodic = base;
    periodic.worker_devices.clear();
    periodic.rank_batches = {20, 10};
    periodic.epochs = 2;
    periodic.val_batch_size = 6;
    periodic.validation_lanes = 2;
    periodic.lane_configuration.mode = r::TrainLaneMode::PeriodicAveraging;
    periodic.lane_configuration.final_policy = r::TrainFinalPolicy::Uniform;
    r::resize_training_models(periodic.lane_configuration, 2, periodic.recipe, periodic.seed);
    periodic.output_dir = root / "periodic";
    auto workers = launch(periodic);
    fixture::require_successful_workers(workers, r::training_devices(periodic));
    const r::TrainingSessionAdmission session(periodic.output_dir / "session.json");
    REQUIRE(session.model_count() == 2);
    REQUIRE(session.manifest().merge == 2);
    const auto& grant = session.continuation(0).values.batch_grant;
    REQUIRE(grant.rank_workers.size() == 2);
    CHECK(grant.test_identity == session.manifest().validation);
    const auto telemetry = inspect_zero_bn_run(periodic.output_dir);
    CHECK(telemetry.execution.validation.admitted_capacity > 0);
    CHECK(telemetry.execution.rank_batches == periodic.rank_batches);
    CHECK(static_cast<const r::TrainingBatchGrant&>(telemetry.execution) == grant);
    for (std::size_t i = 0; i < session.model_count(); ++i) {
      const auto& saved = session.continuation(i).values;
      CHECK(saved.batch_grant == grant);
      REQUIRE(session.manifest().models[i].best);
      CHECK(session.manifest().models[i].best->weights == r::EvaluatedWeights::Ema);
      CHECK(saved.schedule.consumed_attempts > 0);
      CHECK(saved.schedule.successful_updates == saved.schedule.consumed_attempts);
      CHECK(saved.ema_completed_updates ==
            static_cast<std::int64_t>(saved.schedule.consumed_attempts));
    }
    CHECK(r::native_state_fingerprint(session.model(0).entries()) ==
          r::native_state_fingerprint(session.model(1).entries()));
    // Bound the joint allocation from actual model/EMA tensor inventories.
    // Credit neither the common initializer nor optimizer/activation storage.
    std::uint64_t model_bytes{}, ema_bytes{};
    for (const auto& entry : session.model(0).entries())
      model_bytes += entry.tensor.nbytes();
    torch::serialize::InputArchive first, second;
    session.model(0).admitted_archive()->read("ema_state", first);
    session.model(1).admitted_archive()->read("ema_state", second);
    fixture::compare_checkpoint_archive(first, second,
                                        [&](const auto&, const auto& a, const auto& b) {
                                          REQUIRE(a.sizes() == b.sizes());
                                          ema_bytes += a.nbytes();
                                        });
    REQUIRE(ema_bytes > 0);
    const auto baseline = grant.card_baseline_bytes.at(0);
    const auto peak = grant.card_peak_bytes.at(0);
    REQUIRE(peak > baseline);
    // Two models, persistent average, validation clone, deployment and
    // test clone, plus a shadow and backup per trajectory.
    const auto demand = peak - baseline;
    REQUIRE(demand >= 6 * model_bytes + 4 * ema_bytes);
    const auto reserve = static_cast<std::uint64_t>(periodic.desktop_reserve_mib) << 20;
    const auto limited = peak + reserve - 1;
    CHECK(r::detail::training_memory_fits(baseline, limited, reserve, demand - 2 * ema_bytes));
    CHECK_FALSE(r::detail::training_memory_fits(baseline, limited, reserve, demand));
  }
  base.rank_batches = {10, 10, 5, 5};
  base.automatic_batches = true;
  base.normalization = r::TrainingNormalization::AlternateCardGlobal;
  base.output_dir = root / "auto";
  const auto grant = run(base);
  const auto checkpoint = base.output_dir / "session.json";
  // Publication retains the immediately preceding generation. Admit the
  // original pre-draw grants from beside the live descriptor without replacing it.
  const auto head = r::read_training_manifest(checkpoint);
  REQUIRE_FALSE(head.previous_generation.empty());
  const auto pre_draw = base.output_dir / "before-first-draw.json";
  std::filesystem::copy_file(
      base.output_dir / "generations" / head.previous_generation / "manifest.json", pre_draw);
  const r::TrainingSessionAdmission before(pre_draw);
  REQUIRE(before.manifest().epoch == 0);
  REQUIRE(before.continuation(0).values.schedule.consumed_attempts == 0);
  REQUIRE(before.continuation(0).values.batch_grant == grant.second);
  auto replay = base;
  replay.output_dir = root / "restored-initial-grant";
  r::normalize_train_resume_request(replay, pre_draw);
  REQUIRE((run(replay) == grant));
  require_same_training_progress(r::TrainingSessionAdmission(checkpoint),
                                 r::TrainingSessionAdmission(replay.output_dir / "session.json"));
  r::normalize_train_resume_request(base, checkpoint);
  base.epochs = 2;
  CHECK((run(base) == grant));
}

TEST_CASE("Native four-rank communication remains an explicit comparison",
          "[dma_distributed][nccl][native_multi_rank]") {
  rank_case(true, TrainingTransport::NativeMultiRank, "publication");
}

TEST_CASE("Lost, stale and withheld card turns preserve custody through real worker failure",
          "[dma_distributed][dma_fault]") {
  using Mode = r::testsupport::FailureMode;
  using Phase = r::detail::CardPhase;

  struct Edge {
    Mode mode;
    Phase phase;
  };

  const auto edge =
      GENERATE(Edge{Mode::Stale, Phase::Contribution}, Edge{Mode::Stale, Phase::Consumed},
               Edge{Mode::Stale, Phase::Result}, Edge{Mode::Stale, Phase::Released},
               Edge{Mode::Stale, Phase::Drained}, Edge{Mode::Withhold, Phase::Released},
               Edge{Mode::Death, Phase::Consumed}, Edge{Mode::Stall, Phase::Released},
               Edge{Mode::Blocked, Phase::Released}, Edge{Mode::Setup, Phase::Contribution});
  CAPTURE(edge.mode, edge.phase);
  namespace process = mmltk::frameworks::process;
  const auto selected = r::testsupport::selected_devices();
  const support::ScopedTempDir root("dma-worker-death");
  // A standalone application owns the deliberately poisoned session. Other
  // cases never observe a reopened or reset copy of its physical control.
  process::ArgvBuffer argv(
      {MMLTK_DISTRIBUTED_TRAINING_WORKER, "fault-owner", (root / "session").string(),
       std::to_string(selected[0]), std::to_string(selected[1]),
       std::to_string(static_cast<int>(edge.mode)), std::to_string(static_cast<int>(edge.phase))});
  const auto result = process::run_captured_child_process(
      "training-death", "standalone training owner",
      [&](int output, int errors) {
        process::prepare_captured_output_child(output, errors);
        ::execv(argv.program(), argv.data());
        process::fail_child_setup(errors, process::ChildSetupStage::Exec);
      },
      {}, std::chrono::seconds(180), -1, true);
  INFO(result.output);
  REQUIRE(WIFEXITED(result.status));
  CHECK(WEXITSTATUS(result.status) == 0);
}

TEST_CASE("Production standalone and application-owned launchers supervise nested training ranks",
          "[training][dma_distributed][dma_launcher]") {
  namespace process = mmltk::frameworks::process;
  const auto selection = r::testsupport::selected_devices();
  const std::string scenario = GENERATE("standalone", "nested", "startup", "cancel",
                                        "stop-rank-death", "rank-death", "parent-loss");
  CAPTURE(scenario);
  const support::ScopedTempDir directory("nested-physical-training");
  auto request = r::testsupport::prepare_training_family(directory.path(), "rf-detr-femto").second;
  request.output_dir = directory / "run";
  request.device_ids.assign(selection.begin(), selection.end());
  request.worker_devices = {selection[0], selection[0], selection[1], selection[1]};
  request.batch_size = request.val_batch_size = 4;
  request.epochs = scenario == "standalone" || scenario == "nested" ? 1 : 4;
  request.lanes = 1;
  if (scenario == "startup")
    request.train_compiled_path = directory / "missing-training.bin";
  process::ArgvBuffer command({MMLTK_DISTRIBUTED_TRAINING_WORKER, "launcher-owner",
                               support::mmltk_cli_path(), scenario,
                               r::encode_train_request_json(request)});
  const auto result = process::run_captured_child_process(
      "training-launcher", "isolated application owner",
      [&](int output, int errors) {
        process::prepare_captured_output_child(output, errors);
        ::execv(command.program(), command.data());
        process::fail_child_setup(errors, process::ChildSetupStage::Exec);
      },
      {}, std::chrono::minutes(10), -1, true);
  INFO(result.output);
  REQUIRE_FALSE(result.setup_failure);
  REQUIRE(WIFEXITED(result.status));
  CHECK(WEXITSTATUS(result.status) == 0);
}
namespace system_api = mmltk::common::system;

void verify_latency(const json& sample, std::uint64_t turns) {
  REQUIRE(sample.at("count") == turns);
  std::uint64_t previous = 1;
  for (auto key : {"p50", "p95", "p99", "max"}) {
    REQUIRE(sample.at(key).is_number_unsigned());
    const auto value = sample.at(key).get<std::uint64_t>();
    REQUIRE(value >= previous);
    previous = value;
  }
}

void verify_observation(const json& record, TrainingTransport route, bool sending, bool receiving,
                        std::uint64_t bytes, std::uint64_t turns) {
  REQUIRE(record.at("warmup") == 20);
  REQUIRE(record.at("message_bytes") == bytes);
  REQUIRE(record.at("guards") == true);
  REQUIRE(record.at("epochs") == true);
  verify_latency(record.at("latency_ns"), turns);
  const auto& actual = record.at("observed");
  REQUIRE(actual.is_object());
  REQUIRE(actual.size() == static_cast<unsigned>(sending) + static_cast<unsigned>(receiving));
  for (const auto& [direction, enabled] :
       {std::pair{"send", sending}, std::pair{"receive", receiving}}) {
    if (!enabled)
      continue;
    const auto& fact = actual.at(direction);
    const auto mask = fact.at("channel_mask").get<std::uint64_t>();
    REQUIRE(mask >= 1);
    static_assert(r::kTrainingPublicationChannels < 64);
    REQUIRE(mask < (std::uint64_t{1} << r::kTrainingPublicationChannels));
    CHECK(fact.at("channels") == std::popcount(mask));
    CHECK(fact.at("mechanism") == mmltk::frameworks::reflection::enum_name(route));
    CHECK(fact.at("protocol") == "Simple");
    CHECK(fact.at("turns") == turns);
    CHECK(fact.at("bytes") == turns * bytes);
  }
}

void verify_bracket(const json& bracket) {
  const auto first = bracket.at("first").get<unsigned>();
  const auto last = bracket.at("last").get<unsigned>();
  const auto turns = bracket.at("turns").get<unsigned>();
  REQUIRE(turns >= 12);
  REQUIRE(last <= turns - 8);
  REQUIRE(last >= first);
  REQUIRE(last - first >= 4);
  const auto samples = bracket.at("samples").get<unsigned>();
  REQUIRE(samples >= 3);
  REQUIRE(samples <= last - first + 1);
}

system_api::PciePath verified_path(const json& record, const std::string& from,
                                   const std::string& to) {
  const auto& before = record.at("before");
  const auto& after = record.at("after");
  verify_bracket(before);
  verify_bracket(after);
  const auto& hops = before.at("hops");
  REQUIRE(hops == after.at("hops"));
  const auto route = system_api::pcie_route(from, to);
  REQUIRE(hops.is_array());
  REQUIRE(hops.size() == route.size());
  system_api::PciePath path;
  for (const auto& node : route) {
    const auto& reported = hops.at(path.hops.size());
    const auto pci = node.filename().string();
    REQUIRE(reported.at("pci") == pci);
    auto hop = system_api::negotiated_pcie_hop(pci, reported.at("width").get<unsigned>(),
                                               reported.at("gt_s").get<double>());
    REQUIRE(reported.at("generation") == hop.generation);
    REQUIRE(reported.at("one_way_B_s") == hop.bytes_per_second);
    path.bottleneck = std::min(path.bottleneck, hop.bytes_per_second);
    path.hops.push_back(std::move(hop));
  }
  return path;
}

TEST_CASE("Each loaded one-way path reports publication throughput and preserves exact transfers",
          "[dma_distributed][dma_p2p][.benchmark]") {
  const auto selected = devices();
  const auto route = GENERATE(TrainingTransport::CudaStore, TrainingTransport::VulkanTransfer);
  const std::string traffic = GENERATE("peer-forward", "peer-reverse", "peer-simultaneous");
  CAPTURE(route, traffic);
  const bool simultaneous = traffic == "peer-simultaneous";
  const support::ScopedTempDir root("dma-peer-window");
  const auto store = root / "session";
  const auto application = mmltk::common::io::sha256_hex(
      mmltk::common::io::sha256_file(MMLTK_DISTRIBUTED_TRAINING_WORKER));
  const auto now = [] {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
        .count();
  };
  const auto started = now();
  auto workers = r::testsupport::start_distributed_workers(store, selected, traffic, false, route);
  REQUIRE(workers.size() == 2);
  std::set<int> released;
  std::array<std::vector<json>, 2> receipts;
  std::string runtime;
  for (unsigned rank = 0; rank < workers.size(); ++rank) {
    const auto result = workers[rank].get();
    INFO(result.output);
    std::cout << result.output << std::flush;
    REQUIRE_FALSE(result.setup_failure);
    REQUIRE_FALSE(result.output_limit_exceeded);
    REQUIRE(WIFEXITED(result.status));
    REQUIRE(WEXITSTATUS(result.status) == 0);
    REQUIRE(result.pid > 0);
    REQUIRE(result.retired);
    // CLEANUP-IGNORE: The parent independently derives expected direction; sharing the worker calculation would couple the oracle to its subject.
    const bool sending = simultaneous || (rank == 0) == (traffic == "peer-forward");
    const bool receiving = simultaneous || !sending;
    auto& session = gpu::DeviceDmaSession::Application();
    auto* local = session.Find(selected[rank]);
    auto* peer = session.Find(selected[1 - rank]);
    REQUIRE(local);
    REQUIRE(peer);
    const auto here = local->Recheck(), there = peer->Recheck();
    REQUIRE(here.state == gpu::DmaState::CheckPending);
    REQUIRE(there.state == gpu::DmaState::CheckPending);
    const auto& from = receiving ? there.identity : here.identity;
    const auto& to = receiving ? here.identity : there.identity;
    auto& events = receipts[rank];
    std::istringstream lines(result.output);
    for (std::string line; std::getline(lines, line);) {
      auto record = json::parse(line, nullptr, false);
      if (!record.is_object() || !record.value("event", "").starts_with("dma.peer."))
        continue;
      REQUIRE(record.at("rank") == rank);
      REQUIRE(record.at("pid") == result.pid);
      REQUIRE(record.at("session") == store.string());
      REQUIRE(record.at("package") == here.identity.package);
      REQUIRE(record.at("application") == application);
      REQUIRE(record.at("boot") == here.identity.boot);
      REQUIRE(record.at("trial") == here.identity.trial);
      REQUIRE(record.at("local_uuid") == here.identity.gpu_uuid);
      REQUIRE(record.at("backing_epoch") == local->backing().epoch);
      REQUIRE(record.at("peer_epoch") == peer->backing().epoch);
      if (runtime.empty()) {
        runtime = record.at("runtime").get<std::string>();
        REQUIRE(runtime ==
                mmltk::common::io::sha256_hex(mmltk::common::io::parse_sha256_hex(runtime)));
      }
      REQUIRE(record.at("runtime") == runtime);
      REQUIRE(record.at("sender_uuid") == from.gpu_uuid);
      REQUIRE(record.at("receiver_uuid") == to.gpu_uuid);
      REQUIRE(record.at("from") == from.pci);
      REQUIRE(record.at("to") == to.pci);
      REQUIRE(record.at("traffic") == traffic);
      REQUIRE(record.at("simultaneous") == simultaneous);
      events.push_back(std::move(record));
    }
    REQUIRE(events.size() == 5);
    REQUIRE(events.front().at("event") == "dma.peer.control");
    verify_observation(events.front(), route, sending, receiving, 4, 128);
    std::uint64_t prior{};
    auto previous = started;
    for (unsigned run = 0; run < 3; ++run) {
      const auto& record = events[run + 1];
      REQUIRE(record.at("event") == "dma.peer.window");
      REQUIRE(record.at("window") == run);
      REQUIRE(record.at("acknowledged") == true);
      const auto path = verified_path(record, from.pci, to.pci);
      const auto start = record.at("start_ns").get<std::int64_t>();
      const auto end = record.at("end_ns").get<std::int64_t>();
      REQUIRE(start > previous);
      REQUIRE(end <= now());
      REQUIRE(end - start >= std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 r::testsupport::peer_bandwidth_window)
                                 .count());
      REQUIRE(record.at("elapsed_ns") == end - start);
      previous = end;
      prior += 20 + record.at("before").at("turns").get<std::uint64_t>();
      REQUIRE(record.at("first_turn") == prior + 1);
      const auto last = record.at("last_turn").get<std::uint64_t>();
      REQUIRE(last > prior);
      const auto turns = last - prior;
      constexpr std::uint64_t bytes = 32ULL << 20;
      REQUIRE(turns <= std::numeric_limits<std::uint64_t>::max() / bytes);
      verify_observation(record, route, sending, receiving, bytes, turns);
      prior = last + record.at("after").at("turns").get<std::uint64_t>();
      if (!receiving) {
        REQUIRE_FALSE(record.contains("useful_completed_bytes"));
        REQUIRE_FALSE(record.contains("verified_B_s"));
        continue;
      }
      const auto useful = turns * bytes;
      const double rate = static_cast<double>(useful) * 1e9 / static_cast<double>(end - start);
      REQUIRE(record.at("useful_completed_bytes") == useful);
      REQUIRE(record.at("one_way_B_s") == path.bottleneck);
      REQUIRE(record.at("target_B_s") == path.target());
      REQUIRE(record.at("verified_B_s") == rate);
      // Throughput is informational; the independently derived measurement must remain exact.
      CHECK(record.at("pass") == (rate >= path.target()));
      CHECK(record.at("performance_blocks_acceptance") == false);
    }
    REQUIRE(events.back().at("event") == "dma.peer.release");
    REQUIRE(events.back().at("windows") == 3);
    REQUIRE(events.back().at("final_turn") == prior);
    REQUIRE(events.back().at("released") == true);
    REQUIRE(released.insert(result.pid).second);
  }
  REQUIRE(released.size() == 2);
  for (unsigned index = 0; index < 4; ++index) {
    const auto& a = receipts[0][index];
    const auto& b = receipts[1][index];
    for (const auto* sending : {&a, &b}) {
      if (!sending->at("observed").contains("send"))
        continue;
      const auto& receiving = sending == &a ? b : a;
      REQUIRE(sending->at("observed").at("send") == receiving.at("observed").at("receive"));
    }
    if (!index)
      continue;
    REQUIRE(a.at("first_turn") == b.at("first_turn"));
    REQUIRE(a.at("last_turn") == b.at("last_turn"));
    const auto common_start =
        std::max(a.at("start_ns").get<std::int64_t>(), b.at("start_ns").get<std::int64_t>());
    const auto common_end =
        std::min(a.at("end_ns").get<std::int64_t>(), b.at("end_ns").get<std::int64_t>());
    REQUIRE(common_end - common_start >= std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             r::testsupport::peer_bandwidth_window)
                                             .count());
    auto hops = b.at("before").at("hops");
    if (simultaneous)
      std::reverse(hops.begin(), hops.end());
    REQUIRE(a.at("before").at("hops") == hops);
  }
}

TEST_CASE("Paired jobs preserve capture windows, held display readers and shared admission",
          "[dma_distributed][dma_slots]") {
  const auto selected = devices();
  auto& pool = *gpu::DeviceDmaSession::Application().Find(selected[0]);
  // The held display frame and each independently acquired latest frame need
  // two reader places, with two remaining slots for producer replacement.
  auto reservation = pool.ReserveCapture(4, 2, 1);
  auto request = frame(432, 432);
  request.producer = gpu::DmaProducer::Desktop;
  request.producer_epoch = pool.BeginProducer();
  auto live = initialized(pool, request, 7);
  auto held = pool.AcquireDisplay(live->lease.grant().ticket);
  REQUIRE(held);
  const support::ScopedTempDir root("distributed-live");
  auto ready = c10::make_intrusive<c10d::FileStore>((root / "draws").string(), 5);
  auto workers =
      r::testsupport::start_distributed_workers(root / "session", selected, "active-capture", true);
  ready->wait({"draw/0", "draw/1", "draw/2", "draw/3"}, std::chrono::seconds(120));
  for (unsigned i = 0; i < 20; ++i) {
    request.key.generation++;
    live = initialized(pool, request, static_cast<unsigned char>(i));
    REQUIRE(live);
    auto check = pool.Latest();
    REQUIRE(check);
    CHECK(check.grant().ticket == live->lease.grant().ticket);
  }
  ready->set("frames", std::vector<std::uint8_t>{1});
  for (auto& worker : workers) {
    const auto result = worker.get();
    INFO(result.output);
    REQUIRE(WIFEXITED(result.status));
    CHECK(WEXITSTATUS(result.status) == 0);
  }
  CHECK(held.ready());
  held = {};
  live.reset();
  CHECK(pool.WithdrawProducer(request.producer_epoch));
}

TEST_CASE("Peer RGB publication preserves known damage over nonadjacent physical generations",
          "[.][dma_peer_image]") {
  const auto selected = devices();
  const int direction = GENERATE(0, 1);
  const unsigned workload = GENERATE(0U, 1U, 2U, 3U);
  auto& source = *gpu::DeviceDmaSession::Application().Find(selected[direction]);
  auto& target = *gpu::DeviceDmaSession::Application().Find(selected[1 - direction]);
  target.context().Bind();
  gpu::DeviceDmaPool::PeerWriter peer(source, target);
  constexpr unsigned width = 1920, height = 1080, pitch = width * 3, bytes = pitch * height;
  const auto request = frame(width, height);
  auto image = initialized(source, request, 0);
  gpu::ImagePixelHistory history(source.context(), (bytes + 4095U) & ~4095U);
  const auto writer =
      tc::getStreamFromPool(true, tc::checked_device_index(source.context().device()));
  const auto receiver =
      tc::getStreamFromPool(true, tc::checked_device_index(target.context().device()));
  target.context().Bind();
  mmltk::testsupport::ScopedTestEvent observation;
  const auto ns = [](auto start) {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
  };
  for (bool known : {false, true}) {
    struct Prior {
      std::shared_ptr<gpu::DmaImageRead> image;
      gpu::ImageWorkspaceContent content;
      gpu::DmaTicket ticket;
    };

    std::array<Prior, gpu::kDmaSlots> slots{};
    std::set<unsigned> indices;
    for (auto& prior : slots) {
      prior.image = initialized(target, request, 255);
      indices.insert(prior.image->lease.grant().ticket.slot);
    }
    REQUIRE(indices.size() == gpu::kDmaSlots);
    gpu::ImageWorkspaceDamage damage;
    gpu::ImageWorkspaceContent before{};
    gpu::ImageWorkspaceRegion previous{};
    constexpr gpu::ImageWorkspaceRegion entire{0, 0, width, height};
    std::uint64_t metadata{}, dispatch{}, synchronization{}, moved{}, latency{}, retained{};
    constexpr unsigned frames = 40;
    for (unsigned i = 0; i < frames; ++i) {
      source.context().Bind();
      const unsigned x = workload == 2 ? (i * 47) % (width - 200) : 128;
      const gpu::ImageRegion patch = workload == 3
                                         ? gpu::ImageRegion{0, 0, width, height}
                                         : gpu::ImageRegion{x, 23, workload == 2 ? 200U : 8U,
                                                            workload == 2 ? height - 23 : 8U};
      const unsigned value = workload ? i + 1 : 0;
      if (workload) {
        REQUIRE(history.Begin(*image, patch));
        const auto write = [&](gpu::ImagePlaneView plane, std::uintptr_t stream) {
          REQUIRE(cuMemsetD2D8Async(plane.data, plane.descriptor.pitch_bytes,
                                    static_cast<unsigned char>(value), patch.width * 3,
                                    patch.height,
                                    reinterpret_cast<CUstream>(stream)) == CUDA_SUCCESS);
        };
        REQUIRE(history.Finish(*image, write));
        REQUIRE(history.Original());
        retained = std::max<std::uint64_t>(retained, history.resident_bytes());
      }
      const gpu::ImageSourceBinding binding{
        .read = image,
        .view = request.view,
        .convert = [](gpu::ImagePlaneView, gpu::ImagePlaneView, std::uintptr_t) {
          throw std::logic_error("unexpected peer conversion");
        }};
      gpu::ImagePlaneView clean;
      REQUIRE(binding.valid(&clean));
      REQUIRE(binding.sampleable());
      REQUIRE(clean.data == image->address);
      auto source_read = source.Acquire(image->lease.grant().ticket);
      if (!source_read)
        source_read = source.AcquireDisplay(image->lease.grant().ticket);
      REQUIRE(source_read);
      const auto read = source_read.TrySubmitDeferred();
      REQUIRE(read);
      const auto start = Clock::now();
      const gpu::ImageWorkspaceContent current{1 + i / 30, i + 1};
      const gpu::ImageWorkspaceRegion changed{static_cast<int>(patch.x), static_cast<int>(patch.y),
                                              static_cast<int>(patch.x + patch.width),
                                              static_cast<int>(patch.y + patch.height)};
      const std::array regions{previous, changed};
      damage.Record(current,
                    {.regions = workload ? std::span<const gpu::ImageWorkspaceRegion>(regions)
                                         : std::span<const gpu::ImageWorkspaceRegion>{},
                     .full_image = workload == 3 || i == 23,
                     .baseline = before});
      previous = changed;
      before = current;
      auto& slot = slots[(i * 7) % slots.size()];
      auto& destination = *slot.image;
      const auto raw = destination.lease.grant().ticket;
      if (i == 21)
        slot.ticket = {};
      auto coverage = known && slot.ticket == raw
                          ? damage.Since(slot.content, current, raw.slot + 1)
                          : gpu::ImageWorkspaceCoverage{};
      if (i >= 30 && i < 40)
        CHECK(coverage.full_image);
      const auto updates = coverage.full_image
                               ? std::span<const gpu::ImageWorkspaceRegion>(&entire, 1)
                               : coverage.regions;
      metadata += ns(start);
      const auto submit = Clock::now();
      target.context().Bind();
      if (i == 20) {
        auto delayed = target.AcquireDisplay(raw);
        REQUIRE(delayed);
        CHECK_FALSE(destination.lease.TryEdit());
      }
      REQUIRE(destination.lease.TryEdit());
      const auto write = destination.lease.TrySubmitDeferred();
      REQUIRE(write);
      REQUIRE(peer.Begin(destination.lease, write->address, bytes, receiver.stream()));
      receiver.synchronize();
      source.context().Bind();
      for (const auto& region : updates) {
        if (region.x2 <= region.x1 || region.y2 <= region.y1)
          continue;
        const unsigned row = (region.x2 - region.x1) * 3, rows = region.y2 - region.y1;
        peer.WriteRows(source_read, region.y1 * pitch + region.x1 * 3, pitch, row, rows,
                       writer.stream());
        moved += std::uint64_t{row} * rows;
      }
      peer.Publish(writer.stream());
      dispatch += ns(submit);
      const auto wait = Clock::now();
      target.context().Bind();
      peer.Observe(receiver.stream(), observation.get());
      receiver.synchronize();
      source_read.Complete(visible);
      peer.Acknowledge();
      destination.lease = destination.lease.PublishAndRead(visible);
      REQUIRE(destination.lease);
      slot.content = current;
      slot.ticket = destination.lease.grant().ticket;
      CHECK(slot.ticket.generation != raw.generation);
      CHECK_FALSE(target.Acquire(raw));
      synchronization += ns(wait);
      latency += ns(start);
      const auto options = torch::TensorOptions()
                               .device(tc::cuda_device(target.context().device()))
                               .dtype(at::kByte);
      auto pixels =
          torch::from_blob(reinterpret_cast<void*>(destination.address), {height, pitch}, options);
      // Verify every byte on the receiver. No host image is a transfer source.
      REQUIRE(pixels.narrow(0, patch.y, patch.height)
                  .narrow(1, patch.x * 3, patch.width * 3)
                  .eq(value)
                  .all()
                  .item<bool>());
      REQUIRE(pixels.count_nonzero().item<std::int64_t>() ==
              (workload ? patch.width * patch.height * 3 : 0));
      source.context().Bind();
      if (workload)
        REQUIRE(history.Undo(*image));
    }
    std::cout << json{{"event", "dma.peer.image"},
                      {"known_damage", known},
                      {"workload", workload},
                      {"from", source.context().device()},
                      {"to", target.context().device()},
                      {"frames", frames},
                      {"logical_bytes", std::uint64_t{frames} * bytes},
                      {"transferred_bytes", moved},
                      {"logical_B_s",
                       frames * static_cast<double>(bytes) * 1e9 / static_cast<double>(latency)},
                      {"metadata_ns", metadata},
                      {"dispatch_ns", dispatch},
                      {"synchronization_ns", synchronization},
                      {"comparison_ns", 0},
                      {"history_bytes", retained},
                      {"latency_ns", latency}}
                     .dump()
              << std::endl;
  }
  target.context().Bind();
  REQUIRE(peer.Close());
  MMLTK_REQUIRE_CUDA(observation.close());
}
}  // namespace
