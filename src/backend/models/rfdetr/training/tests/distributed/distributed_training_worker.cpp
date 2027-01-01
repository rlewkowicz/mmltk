#include "training_gradient_fixture.h"
#include "backend/models/rfdetr/training/tests/checkpoint/training_continuation_fixture.h"
#include "backend/models/rfdetr/training/detail/training_step.h"
#include "backend/models/rfdetr/training/optimization/training_ops_private.h"
#include "backend/models/rfdetr/training/optimization/model_ema.h"
#include "backend/ml/torch/archive_cbor.h"
#include "backend/models/rfdetr/core/layers/detail/synchronized_batch_norm.h"
#include "backend/models/rfdetr/training/distributed/detail/training_normalization.h"
#include "backend/models/rfdetr/training/distributed/detail/training_normalization_state.h"
#include "backend/models/rfdetr/training/distributed/detail/training_batch_balance.h"
#include "backend/models/rfdetr/training/distributed/detail/training_distributed.h"
#include "backend/models/rfdetr/training/distributed/detail/training_gradient_reducer.h"
#include <vector>
#include <memory>
#include <algorithm>
#include "distributed_launch.h"
#include "controller/services/training/train_process_client.h"
#include "frameworks/process/subprocess_utils.h"
#include "common/system/cpu_affinity.h"
#include "backend/models/rfdetr/contract/training_artifacts.h"
#include "backend/models/rfdetr/contract/execution_plan.h"
#include "backend/models/rfdetr/contract/workflow_requests.h"
#include "frameworks/gpu/memory/device_dma_pool.h"
#include "frameworks/gpu/cuda/cuda_error.h"
#include <torch/csrc/distributed/c10d/Store.hpp>
#include <torch/csrc/distributed/c10d/FileStore.hpp>
#include "common/io/scoped_fd.h"
#include <sys/wait.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <cerrno>
#include <cstdint>
#include <unistd.h>
#include "frameworks/gpu/memory/device_dma_session.h"
#include "backend/ml/cuda/torch_cuda_utils.h"
#include <chrono>
#include <limits>
#include <ATen/Context.h>
#include <cmath>
#include <numeric>
#include <optional>
#include <ranges>
#include <type_traits>
#include "frameworks/reflection/reflected_field_policy.h"
#include "frameworks/reflection/reflection_metadata.h"
#include <nlohmann/json.hpp>
#include <filesystem>
#include <format>
#include <semaphore>
#include <source_location>
#include <csignal>
#include <array>
#include <string>
#include <string_view>
#include <cstdio>
#include <cstdlib>
#include <stdexcept>
#include <fstream>
#include <iterator>
#include "backend/models/rfdetr/training/train.h"
#include "backend/models/rfdetr/training/training_observation.h"

namespace {
namespace gpu = mmltk::frameworks::gpu;
namespace services = mmltk::controller::services;
namespace r = mmltk::backend::models::rfdetr;

void verify_supervision(const r::TrainRequest& request, const r::TrainRunResult& result) {
  const int rank = request.distributed_rank;
  if (request.distributed_world_size != 2 || request.workers != 2 || request.batch_size != 1 ||
      r::TrainingBatchPartition(request).slice(rank).count != (rank == 0 ? 1U : 0U))
    throw std::runtime_error("supervision requires one global image and an empty second rank");
  if (result.last_epoch != 0)
    throw std::runtime_error("supervision did not finish epoch zero");
  if (rank != 0) {
    if (!result.history.empty())
      throw std::runtime_error("nonroot supervision rank returned history");
    return;
  }
  const auto mode = request.lane_configuration.mode;
  if (result.history.size() != (mode == r::TrainLaneMode::Independent ? 3U : 1U) ||
      !std::isfinite(result.history.front().train_loss))
    throw std::runtime_error("rank zero returned incorrect supervision history or nonfinite loss");
  if (mode != r::TrainLaneMode::SharedGradients &&
      result.checkpoint_path != std::filesystem::absolute(request.output_dir) / "session.json")
    throw std::runtime_error("rank zero returned the wrong supervision session: " +
                             result.checkpoint_path.string());
}

// Bind only the receipt keys that differ from their native declarations.
using RunObservation = r::TrainingRunObservation;
template <auto Member>
constexpr std::string_view receipt_key =
    mmltk::frameworks::reflection::materialized_member_name<Member>();
template <>
constexpr std::string_view receipt_key<&RunObservation::epochs> = "training_intervals";
template <>
constexpr std::string_view receipt_key<&RunObservation::chronology> = "attempt_history";
template <>
constexpr std::string_view receipt_key<&RunObservation::schedules> = "draws";
template <>
constexpr std::string_view receipt_key<&RunObservation::sampled_card_used_bytes> =
    "observed_card_used_bytes";
template <>
constexpr std::string_view receipt_key<&RunObservation::allocator_reserved_peak_bytes> =
    "observed_allocator_reserved_peak_bytes";
template <>
constexpr std::string_view receipt_key<&RunObservation::first_attempt_seconds> =
    "first_attempt_including_specialization_seconds";
template <>
constexpr std::string_view receipt_key<&RunObservation::Interval::updates> = "successful_updates";
template <>
constexpr std::string_view receipt_key<&RunObservation::Attempt::consumed> = "attempt";
template <>
constexpr std::string_view receipt_key<&RunObservation::Attempt::rates> = "lr";

template <class Value>
nlohmann::json observation_receipt(const Value& value) {
  using nlohmann::json;
  if constexpr (std::is_arithmetic_v<Value> || std::is_same_v<Value, std::string>) {
    return value;
  } else if constexpr (std::ranges::sized_range<Value>) {
    auto rows = json::array();
    rows.get_ref<json::array_t&>().reserve(value.size());
    for (const auto& item : value)
      rows.push_back(observation_receipt(item));
    return rows;
  } else {
    auto record = json::object();
    mmltk::frameworks::reflection::visit_materialized_members<Value>([&]<class Field>(const auto&) {
      if constexpr (std::is_same_v<typename Field::member_type,
                                   std::vector<r::EvaluationMetricDetail>>) {
        // Rank zero combines these rows with the admitted class layout and task summaries.
        static_assert(Field::pointer == &RunObservation::held_out);
      } else {
        record[std::string(receipt_key<Field::pointer>)] =
            observation_receipt(value.*Field::pointer);
      }
    });
    return record;
  }
}

void measure_training(const r::TrainRequest& request) {
  using namespace std::chrono;
  using nlohmann::json;
  const auto begin = steady_clock::now();
  r::TrainingRunObservation evidence;
  const auto result = r::run_training(request, {}, &evidence);
  const auto finished = steady_clock::now();
  const auto seconds = duration<double>(finished - begin).count();
  auto record = observation_receipt(evidence);
  record["finished_ns"] = duration_cast<nanoseconds>(finished.time_since_epoch()).count();
  record["rank"] = request.distributed_rank;
  record["gpu"] = request.device_id;
  record["seconds"] = seconds;
  record["launch_request"] = json::parse(r::encode_train_request_json(request));
  if (!request.distributed_rank) {
    if (result.completed_epochs != static_cast<std::uint64_t>(request.epochs) ||
        result.history.empty() || !result.history.back().val)
      throw std::runtime_error("incomplete scheduled quality evaluation");
    const auto& summary = *result.history.back().val;
    const auto metric = [&](r::EvaluationMetricKind kind, const r::MetricSummary& value) {
      if (!value.available || !std::isfinite(value.ap))
        throw std::runtime_error("unavailable required task AP");
      auto& task = record["held_out"][std::string(mmltk::frameworks::reflection::enum_name(kind))];
      task["ap"] = value.ap * 100.;
      auto& classes = task["classes"];
      classes = json::array();
      for (const auto& row : evidence.held_out) {
        if (row.kind != kind || row.area != r::EvaluationArea::All || !row.category)
          continue;
        const auto ap =
            100. * std::accumulate(row.average_precision.begin(), row.average_precision.end(), 0.) /
            static_cast<double>(row.average_precision.size());
        const auto& label = result.artifacts.class_layout.foreground.names.at(*row.category).value;
        if (row.category_name && row.category_name->value != label)
          throw std::runtime_error("validation class identity differs");
        classes.push_back({{"category", *row.category},
                           {"label", label},
                           {"ground_truth", row.ground_truth_count},
                           {"ap", row.available ? json(ap) : json(nullptr)}});
      }
      if (classes.empty())
        throw std::runtime_error("missing per-class AP evidence");
    };
    metric(r::EvaluationMetricKind::Box, summary.bbox);
    if (summary.mask)
      metric(r::EvaluationMetricKind::Mask, *summary.mask);
    if (summary.keypoint)
      metric(r::EvaluationMetricKind::Keypoint, *summary.keypoint);
  }
  std::ofstream output(request.output_dir /
                       ("measurement-" + std::to_string(request.distributed_rank) + ".json"));
  output.exceptions(std::ios::failbit | std::ios::badbit);
  output << record.dump() << '\n';
  output.close();
}

void exercise_batch_grant(const r::TrainRequest& request, const r::DistributedContext& group) {
  using Clock = std::chrono::steady_clock;
  r::agree_training_request(group, request);
  r::detail::TrainingBatchTrial trial(request, group);
  const auto options =
      torch::TensorOptions().device(mmltk::backend::ml::cuda::cuda_device(request.device_id));
  auto storage = torch::zeros({1 << 22}, options.dtype(torch::kFloat));
  trial.measure(
      [&] {
        storage.fill_(group.rank + 1);
        trial.local_ready();
      },
      [] {});
  trial.finish(group.rank + 2);
  // A deadline reached by just the last worker must reach every peer.
  // Reading the same completed trial again must preserve both window arrays.
  const auto measured = trial.result(Clock::time_point::max());
  const auto expired = trial.result(group.rank == group.world_size - 1 ? Clock::time_point::min()
                                                                       : Clock::time_point::max());
  if (measured.deadline || !expired.deadline || measured.grant != expired.grant ||
      measured.elapsed != expired.elapsed ||
      measured.input_and_compute != expired.input_and_compute || measured.elapsed.size() != 2 ||
      measured.input_and_compute.size() != 2 ||
      measured.grant.rank_workers != std::vector<int>{2, 3})
    throw std::runtime_error("batch calibration changed a worker contribution");
  for (const auto& rows : {&measured.elapsed, &measured.input_and_compute})
    for (const auto& row : *rows)
      for (const auto value : row)
        if (!(value > 0) || !std::isfinite(value))
          throw std::runtime_error("missing training measurement window");
  auto grant = measured.grant;
  grant.test_identity = std::string(64, 'a');
  r::agree_training_grant(group, grant);
  // A mismatch outside the local capacity must also fail on every rank.
  const auto reject = [&](auto change) {
    auto candidate = grant;
    if (group.rank)
      change(candidate);
    try {
      r::agree_training_grant(group, candidate);
    } catch (const std::runtime_error& error) {
      if (std::string_view(error.what()) ==
          "distributed training admission differs at training-batch-grant")
        return;
      throw;
    }
    throw std::runtime_error("distributed training accepted an inconsistent batch grant");
  };
  reject([](auto& value) { ++value.card_peak_bytes.front(); });
  reject([](auto& value) { ++value.card_baseline_bytes.front(); });
  reject([](auto& value) { ++value.rank_workers.front(); });
  reject([](auto& value) { std::swap(value.rank_workers.front(), value.rank_workers.back()); });
  auto impossible = grant;
  for (auto& peak : impossible.card_peak_bytes)
    peak = std::numeric_limits<std::uint64_t>::max();
  try {
    r::detail::require_training_memory_grant(request, group, impossible, 0);
    throw std::logic_error("unfulfillable concurrent training grant was accepted");
  } catch (const std::runtime_error& error) {
    if (std::string_view(error.what()) !=
        "training batch cannot retain GPU desktop and source reserves")
      throw;
  }
  r::distributed_barrier(group);
  reject([](auto& value) { value.test_identity.front() = 'b'; });
}

void exercise_normalization(const r::TrainRequest& request, const r::DistributedContext& group) {
  namespace tc = mmltk::backend::ml::cuda;
  const auto device = tc::cuda_device(request.device_id);
  const auto options = torch::TensorOptions().device(device).dtype(torch::kFloat);
  const r::TrainingBatchPartition partition(request);
  const auto slice = partition.slice(group.rank);
  const auto role = partition.role();
  const auto& counts = request.rank_batches;
  if (!std::ranges::equal(counts, partition.counts()))
    throw std::runtime_error("normalization changed the requested worker counts");
  const auto check = [&](const torch::Tensor& actual, const torch::Tensor& expected,
                         std::source_location source = std::source_location::current()) {
    const auto compared = actual.to(expected.scalar_type());
    if (!torch::allclose(compared, expected, 2e-5, 2e-6)) {
      const auto difference = (compared - expected).abs();
      throw std::runtime_error(
          std::format("synchronized BatchNorm differs from concatenated oracle at line {}, rank "
                      "{}: max_abs={:.9g}, tolerance_excess={:.9g}",
                      source.line(), group.rank, difference.max().item<double>(),
                      (difference - expected.abs() * 2e-5 - 2e-6).max().item<double>()));
    }
  };

  struct Fixture final : torch::nn::Module {
    r::detail::SynchronizedBatchNorm active{
      register_module("active", r::detail::SynchronizedBatchNorm(3))};
    r::detail::SynchronizedBatchNorm frozen{
      register_module("frozen", r::detail::SynchronizedBatchNorm(3))};
  } fixture;

  auto& layer = fixture.active;
  fixture.frozen->eval();
  for (auto& parameter : fixture.frozen->parameters())
    parameter.set_requires_grad(false);
  fixture.to(device);
  std::vector<torch::nn::BatchNorm2d> references;
  for (int i = 0; i <= role.card_count(); ++i) {
    references.emplace_back(3);
    // Compare each float32 partition against the same high-precision
    // concatenation. Independent float32 reductions can round oppositely
    // while both remain within the unchanged error bound of that reference.
    references.back()->to(device, torch::kDouble);
  }
  r::detail::NormalizationContinuation saved;
  const bool alternate = request.normalization == r::TrainingNormalization::AlternateCardGlobal;
  for (std::uint64_t epoch = 0; epoch < 4; ++epoch) {
    // Recreate the owner across both absolute parity transitions and restore
    // the saved in-scope bank again before the second microbatch.
    for (int window = 0; window < 2; ++window) {
      r::detail::TrainingNormalizationOwner owner(r::detail::batch_norm_inventory(fixture), request,
                                                  partition, group, 1);
      if (owner.size() != 1)
        throw std::runtime_error("frozen BatchNorm was admitted");
      owner.start(epoch || window ? &saved : nullptr);
      owner.begin_epoch(epoch);
      const bool local = alternate && epoch % 2 == 0;
      const auto first = local ? role.first_rank() : 0;
      const auto last = local ? role.first_rank() + r::kWorkersPerCard : group.world_size;
      int begin = 0, width = 0;
      for (int i = 0; i < last; ++i)
        (i < first ? begin : width) += counts[i];
      auto& oracle = *references[local ? 1 + role.card() : 0];
      auto input = torch::arange(request.batch_size * 12, options).reshape({-1, 3, 2, 2});
      input = (input * .013).sin() + static_cast<double>(epoch) + window * .125;
      auto gradient = (input * 2.75).cos();
      auto all = input.narrow(0, begin, width).detach().to(torch::kDouble).set_requires_grad(true);
      oracle.zero_grad();
      layer->zero_grad();
      auto correct = oracle.forward(all);
      correct.backward(gradient.narrow(0, begin, width).to(torch::kDouble));
      owner.begin_window();
      torch::Tensor x, y;
      if (slice.count) {
        x = input.narrow(0, slice.begin, slice.count).detach().clone().set_requires_grad(true);
        y = layer->forward(x);
        y.backward(gradient.narrow(0, slice.begin, slice.count));
      } else
        owner.empty_window();
      owner.finish_window();
      tc::getCurrentCUDAStream(tc::checked_device_index(request.device_id)).synchronize();
      owner.finalize_attempt();
      if (slice.count) {
        check(y, correct.narrow(0, slice.begin - begin, slice.count));
        check(x.grad(), all.grad().narrow(0, slice.begin - begin, slice.count));
      }
      check(layer->running_mean, oracle.running_mean);
      check(layer->running_var, oracle.running_var);
      if (!torch::equal(layer->num_batches_tracked, oracle.num_batches_tracked))
        throw std::runtime_error("running BatchNorm clock changed");
      // The oracle on each card contains that card's affine SUM. Publish
      // exactly one copy of each oracle contribution and compare global SUM.
      for (const auto& [actual, expected] :
           {std::pair{layer->weight, oracle.weight}, std::pair{layer->bias, oracle.bias}}) {
        auto result = actual.grad().defined() ? actual.grad().clone() : torch::zeros_like(actual);
        auto reference = (group.rank == first && expected.grad().defined())
                             ? expected.grad().clone()
                             : torch::zeros_like(expected);
        r::distributed_all_reduce_tensor(group, result);
        r::distributed_all_reduce_tensor(group, reference);
        check(result, reference);
      }
      owner.capture(saved);
      if (saved.epoch != epoch || saved.card_scope != local ||
          saved.batches.size() != (alternate ? 6U : 2U))
        throw std::runtime_error("wrong ordered normalization scope");
      if (local && window) {
        const auto before = saved;
        owner.begin_recalibration();
        owner.begin_window();
        torch::NoGradGuard guard;
        if (slice.count)
          (void)layer->forward(x);
        else
          owner.empty_window();
        owner.finish_window();
        owner.finish_recalibration();
        torch::nn::BatchNorm2d canonical(torch::nn::BatchNorm2dOptions(3).momentum(std::nullopt));
        canonical->to(device, torch::kDouble);
        (void)canonical->forward(input.to(torch::kDouble));
        check(layer->running_mean, canonical->running_mean);
        check(layer->running_var, canonical->running_var);
        layer->eval();
        canonical->eval();
        check(layer->forward(input), canonical->forward(input.to(torch::kDouble)));
        layer->train();
        if (saved != before)
          throw std::runtime_error("recalibration changed a training bank");
      }
    }
  }
  // Two ordered active layers and two simultaneous logical windows per
  // attempt. Use the real count, autograd hooks, SUM and serialization.
  {
    namespace archive = mmltk::backend::ml::serialization;
    constexpr archive::CborArchiveBudget budget{4096, 32};
    const auto stream = tc::getCurrentCUDAStream(tc::checked_device_index(request.device_id));
    constexpr int k = 2;

    struct Pair final : torch::nn::Module {
      r::detail::SynchronizedBatchNorm first{
        register_module("first", r::detail::SynchronizedBatchNorm(3))};
      r::detail::SynchronizedBatchNorm second{
        register_module("second", r::detail::SynchronizedBatchNorm(3))};

      torch::Tensor run(const torch::Tensor& x) { return second->forward(first->forward(x).sin()); }
    };

    struct Reference final : torch::nn::Module {
      torch::nn::BatchNorm2d first{register_module("first", torch::nn::BatchNorm2d(3))};
      torch::nn::BatchNorm2d second{register_module("second", torch::nn::BatchNorm2d(3))};
    };

    std::array<Reference, 3> oracles;
    for (auto& oracle : oracles)
      oracle.to(device, torch::kDouble);
    r::detail::NormalizationContinuation restored;
    for (int epoch = 0; epoch < 3; ++epoch)
      for (int turn = 0; turn < 2; ++turn) {
        Pair pair;
        pair.to(device);
        auto inventory = r::detail::batch_norm_inventory(pair);
        r::detail::TrainingNormalizationOwner owner(inventory, request, partition, group, k);
        owner.start(epoch || turn ? &restored : nullptr);
        owner.begin_epoch(epoch);
        const bool local = alternate && epoch % 2 == 0;
        auto& expected = oracles[local ? 1 + role.card() : 0];
        const auto first = local ? role.first_rank() : 0;
        const auto last = local ? first + r::kWorkersPerCard : group.world_size;
        const auto begin = std::accumulate(counts.begin(), counts.begin() + first, 0);
        const auto width = std::accumulate(counts.begin() + first, counts.begin() + last, 0);
        expected.zero_grad();
        auto params = pair.parameters();
        r::TrainingGradientReducer reducer(group, request.device_id, stream,
                                           pair.named_parameters().keys(), params, {params});
        r::TrainingTargetCounts targets(1, k, request.device_id, group);
        r::TrainingStep step(k, 1., false, at::kFloat);
        targets.begin_attempt();
        reducer.begin_attempt(k);
        for (int i = 0; i < k; ++i) {
          targets.begin_wave(1);
          targets.publish(0, slice.count);
          targets.resolve();
          auto total = targets.consume(0, stream.stream()).target_count;
          auto input =
              (torch::arange(request.batch_size * 12, options) * .25).cos().view({-1, 3, 2, 2}) +
              epoch * .2 + i * .125 + turn * .5;
          auto gradient = (input * 1.5).cos();
          auto all =
              input.narrow(0, begin, width).detach().to(torch::kDouble).set_requires_grad(true);
          auto y = expected.second->forward(expected.first->forward(all).sin());
          step.backward((y * gradient.narrow(0, begin, width)).sum() / request.batch_size);
          owner.begin_window();
          if (slice.count) {
            auto x =
                input.narrow(0, slice.begin, slice.count).detach().clone().set_requires_grad(true);
            auto output = pair.run(x);
            auto leaves = params;
            leaves.push_back(x);
            reducer.arm(0);
            const auto derivatives = step.gradients(
                (output * gradient.narrow(0, slice.begin, slice.count)).sum() / total, leaves);
            reducer.collect(0);
            check(output, y.narrow(0, slice.begin - begin, slice.count));
            check(derivatives.back(), all.grad().narrow(0, slice.begin - begin, slice.count));
          } else {
            reducer.contribute_empty();
            owner.empty_window();
          }
          owner.finish_window();
          targets.end_wave();
        }
        reducer.enable_gradient_launch_after_counts();
        targets.finish_attempt();
        (void)reducer.finish_attempt();
        stream.synchronize();
        targets.finalize_attempt();
        owner.finalize_attempt();
        reducer.finalize_attempt();
        auto oracle_params = expected.parameters();
        for (std::size_t i = 0; i < params.size(); ++i) {
          auto sum = group.rank == first && oracle_params[i].grad().defined()
                         ? oracle_params[i].grad().clone()
                         : torch::zeros_like(oracle_params[i]);
          r::distributed_all_reduce_tensor(group, sum);
          check(params[i].grad(), sum);
        }
        const auto buffers = expected.named_buffers();
        for (const auto& item : pair.named_buffers())
          check(item.value(), buffers[item.key()]);
        r::detail::NormalizationContinuation snapshot;
        owner.capture(snapshot);
        torch::serialize::OutputArchive output;
        archive::write_cbor_record(output, "normalization", snapshot, budget,
                                   "normalization save failed");
        auto input = r::testsupport::checkpoint_input(output);
        torch::Tensor bytes;
        input.read("normalization", bytes);
        restored = archive::read_cbor_record<r::detail::NormalizationContinuation>(
            bytes, budget, "normalization payload", "normalization load");
        if (restored != snapshot)
          throw std::runtime_error("normalization banks changed during serialization");
        torch::NoGradGuard guard;
        auto upstream = torch::full({}, 2., options);
        r::ModelEma ema({upstream}, .5, 0.);
        ema.update();
        upstream.fill_(6.);
        ema.update();
        auto calibrate = [&](const torch::Tensor& weight) {
          auto features =
              torch::arange(request.batch_size * 12, options).view({-1, 3, 2, 2}) * .01 * weight;
          owner.recalibrate([&] {
            owner.begin_window();
            if (slice.count)
              (void)pair.run(features.narrow(0, slice.begin, slice.count));
            else
              owner.empty_window();
            owner.finish_window();
          });
          check(pair.first->running_mean, features.mean({0, 2, 3}));
          return pair.first->running_mean.clone();
        };
        const auto ordinary = calibrate(upstream);
        const auto selected = calibrate(ema.shadow_params().front());
        if (torch::equal(ordinary, selected) || ema.completed_updates() != 2)
          throw std::runtime_error("ordinary and EMA calibration shared an upstream weight");
        try {
          owner.recalibrate([] { throw std::runtime_error("stop calibration"); });
          throw std::logic_error("failed recalibration was admitted");
        } catch (const std::runtime_error& failure) {
          if (std::string_view(failure.what()) != "stop calibration")
            throw;
        }
        for (const auto& item : pair.named_buffers())
          check(item.value(), buffers[item.key()]);
      }
  }
  // Reject a damaged last bank before binding or installing even the first
  // layer. The same owner can then start from the intact continuation.
  {
    Fixture changed;
    changed.to(device);
    for (auto& parameter : changed.frozen->parameters())
      parameter.set_requires_grad(false);
    r::detail::TrainingNormalizationOwner owner(r::detail::batch_norm_inventory(changed), request,
                                                partition, group, 1);
    const auto before = changed.active->running_mean.clone();
    auto invalid = saved;
    invalid.moments.pop_back();
    try {
      owner.start(&invalid);
      throw std::logic_error("accepted truncated BatchNorm banks");
    } catch (const std::runtime_error& error) {
      if (std::string_view(error.what()) != "invalid normalization running banks")
        throw;
    }
    if (!torch::equal(before, changed.active->running_mean) ||
        changed.active->num_batches_tracked.item<int64_t>() != 0)
      throw std::runtime_error("invalid normalization state partially installed");
    owner.start(&saved);
    owner.begin_epoch(4);
    // Keep the active count fixed while changing the ordered module identity.
    for (auto& parameter : changed.active->parameters())
      parameter.set_requires_grad(false);
    for (auto& parameter : changed.frozen->parameters())
      parameter.set_requires_grad(true);
    changed.train();
    owner.begin_epoch(5);
    if (owner.size() != 1)
      throw std::runtime_error("normalization activation did not follow the epoch");
    const auto prior = changed.active->num_batches_tracked.clone();
    owner.begin_window();
    if (slice.count) {
      auto features = torch::ones({static_cast<int64_t>(slice.count), 3, 2, 2}, options)
                          .set_requires_grad(true);
      changed.frozen->forward(features).sum().backward();
    } else
      owner.empty_window();
    owner.finish_window();
    tc::getCurrentCUDAStream(tc::checked_device_index(request.device_id)).synchronize();
    owner.finalize_attempt();
    if (!torch::equal(prior, changed.active->num_batches_tracked) ||
        changed.frozen->num_batches_tracked.item<int64_t>() != 1)
      throw std::runtime_error("normalization window updated the wrong layer");
  }
  // Every peer must reach the same singleton outcome without entering
  // backward on an empty replica.
  {
    auto singleton = request;
    singleton.batch_size = 1;
    singleton.rank_batches = {0, 0, 0, 1};
    singleton.normalization = r::TrainingNormalization::Global;
    const r::TrainingBatchPartition singleton_partition(singleton);
    r::detail::TrainingNormalizationOwner owner(r::detail::batch_norm_inventory(fixture), singleton,
                                                singleton_partition, group, 1);
    owner.start(nullptr);
    owner.begin_epoch(0);
    owner.begin_window();
    bool rejected = false;
    try {
      if (singleton_partition.slice(group.rank).count)
        (void)layer->forward(torch::ones({1, 3, 1, 1}, options));
      else
        owner.empty_window();
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    if (!rejected)
      throw std::runtime_error("BatchNorm singleton was admitted");
  }
  auto invalid = saved;
  invalid.layers.front().key = "other";
  r::detail::TrainingNormalizationOwner rejected(r::detail::batch_norm_inventory(fixture), request,
                                                 partition, group, 1);
  try {
    rejected.start(&invalid);
  } catch (const std::invalid_argument&) {
    return;
  }
  throw std::runtime_error("accepted incompatible normalization continuation");
}

void exercise_launcher(const char* cli, std::string_view scenario, const r::TrainRequest& request) {
  using Outcome = services::TrainProcessExitOutcome;
  auto* owner = scenario == "standalone" ? nullptr : &gpu::DeviceDmaSession::Application();
  std::array<gpu::DmaBacking, 2> backing{};
  if (owner)
    for (unsigned i = 0; i < 2; ++i) {
      auto* selected = owner->Find(request.device_ids.at(i));
      if (!selected || selected->capability().slot_count != 10 ||
          selected->capability().slot_bytes != 11059200)
        throw std::runtime_error("missing physical source capacity");
      backing[i] = selected->backing();
    }
  auto process = services::TrainProcessClient::launch(request, cli, {}, {.source_memory = owner});
  auto [source, token] = services::TrainProcessStopSource::Mint();

  struct Observation {
    std::string_view scenario;
    services::TrainProcessClient* process;
    bool observed{}, acted{};
    std::chrono::steady_clock::time_point action{};
  } observation{scenario, &process};

  const auto result = process.Run(
      std::move(token),
      {&observation, [](void* raw, const services::TrainProcessProgress& progress) noexcept {
         auto& state = *static_cast<Observation*>(raw);
         if (state.observed || !progress.sources.execution ||
             progress.sources.execution->worker_plan.size() != 4)
           return;
         state.observed = true;
         state.action = std::chrono::steady_clock::now();
         const int launcher = state.process->process_group_id();
         if (launcher <= 0)
           return;
         if (state.scenario == "cancel")
           state.acted = state.process->request_stop(false);
         if (state.scenario == "parent-loss")
           state.acted = ::kill(launcher, SIGKILL) == 0;
         if (state.scenario.ends_with("rank-death"))
           try {
             const auto pid = std::to_string(launcher);
             std::ifstream children("/proc/" + pid + "/task/" + pid + "/children");
             std::array<int, 4> ranks{};
             for (int& child : ranks)
               if (!(children >> child) || child <= 0 || ::getpgid(child) != launcher)
                 return;
             if (state.scenario == "stop-rank-death") {
               // A suspended peer cannot finish the cooperative drain. Rank loss
               // after dispatch must replace the long Stop grace with failure reaping.
               if (::kill(ranks[0], SIGSTOP) || !state.process->request_stop(false) ||
                   !state.process->consume_stop_request())
                 return;
             }
             state.acted = ::kill(ranks[1], SIGKILL) == 0;
           } catch (...) {
           }
       }});
  const auto& exit = result.terminal;
  if (scenario == "startup") {
    if (exit.outcome != Outcome::Failed || !exit.error.contains("missing-training.bin"))
      throw std::runtime_error("lost startup failure: " + exit.error);
    return;
  }
  if (!observation.observed)
    throw std::runtime_error("missing four-rank attempt: " + exit.error);
  if (scenario == "standalone" || scenario == "nested") {
    if (exit.outcome != Outcome::Succeeded)
      throw std::runtime_error("nested launcher failed: " + exit.error);
  } else {
    if (!observation.acted ||
        std::chrono::steady_clock::now() - observation.action > std::chrono::seconds(30))
      throw std::runtime_error("missing bounded training cancellation");
    if (exit.outcome != (scenario == "cancel" ? Outcome::Cancelled : Outcome::Failed))
      throw std::runtime_error("incorrect launcher terminal: " + exit.error);
    if (scenario != "cancel")
      for (int device : request.device_ids)
        if (owner->Find(device)->available())
          throw std::runtime_error("unacknowledged application backing reopened");
    if (scenario == "stop-rank-death" &&
        (std::chrono::steady_clock::now() - observation.action > std::chrono::seconds(12) ||
         !exit.error.contains("rank 0 signal 9 unreleased")))
      throw std::runtime_error("stalled peer outlived failure grace or lost release evidence: " +
                               exit.error);
    if (scenario.ends_with("rank-death") && !exit.error.contains("rank 1 signal 9 unreleased"))
      throw std::runtime_error("missing worker death cause: " + exit.error);
  }
  if (owner && (scenario == "nested" || scenario == "cancel"))
    for (unsigned i = 0; i < backing.size(); ++i) {
      auto* selected = owner->Find(request.device_ids.at(i));
      if (!selected || !selected->available() || selected->backing() != backing[i])
        throw std::runtime_error("changed nested source backing");
    }
}

void block_claim(const r::DistributedContext& group, const std::filesystem::path& store) {
  // A separate open file description prevents the real FileStore compareSet
  // from taking the rendezvous lock even in this same process.
  mmltk::common::io::ScopedFd lock(::open(store.c_str(), O_RDWR | O_CLOEXEC));
  mmltk::frameworks::process::acquire_file_lock(lock.get(), LOCK_EX, -1,
                                                "hold training rendezvous");
  const int relay = gpu::DeviceDmaSession::Application().result_descriptor();
  const std::int64_t started = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now().time_since_epoch())
                                   .count();
  for (;;) {
    const auto sent = ::send(relay, &started, sizeof(started), MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == sizeof(started) || (sent < 0 && errno == EINTR))
      continue;
    if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
      break;
    throw std::runtime_error("cannot saturate the rank report channel");
  }
  std::fputs("rendezvous locked and report channel full\n", stderr);
  std::fflush(stderr);
  (void)r::claim_training_failure(group, {"", 1, 1, "model failure during blocked rendezvous"});
  throw std::runtime_error("blocked rendezvous unexpectedly admitted a claim");
}

void concurrent_draws(int device, int rank, const std::filesystem::path& rendezvous) {
  using Pool = gpu::DeviceDmaPool;
  auto& pool = *gpu::DeviceDmaSession::Application().Find(device);
  constexpr unsigned bytes = 432 * 432 * 3;
  std::array<gpu::DmaRequest, 3> requests;
  std::array<Pool::Lease, 3> draws;
  for (std::size_t i = 0; i < requests.size(); ++i)
    requests[i] = {.key = {.generation = static_cast<std::uint64_t>(rank + 1),
                           .sample = i + 1,
                           .useful_bytes = bytes},
                   .view = {{gpu::SourceLayout::Packed, gpu::SourceChannels::Rgb,
                             gpu::SourceElement::U8, 432, 432, 432 * 3},
                            0,
                            bytes},
                   .padded_bytes = (bytes + 4095U) & ~4095U,
                   .producer = gpu::DmaProducer::Cuda};
  for (;;) {
    const auto observed = pool.progress();
    const auto admission = pool.AcquireGroup(requests, draws);
    if (admission == Pool::Admission::Write)
      break;
    if (admission != Pool::Admission::Pressure || !pool.WaitProgress(observed))
      throw std::runtime_error("distributed draw admission failed");
  }
  for (auto& draw : draws) {
    const auto access = draw.TrySubmitDeferred();
    if (!access)
      throw std::runtime_error("distributed callback unavailable");
    gpu::ensure_cuda_driver_ok(
        cuMemsetD8(access->address, static_cast<unsigned char>(rank + 1), bytes),
        "populate distributed draw");
  }
  if (!rendezvous.empty()) {
    auto ready = c10::make_intrusive<c10d::FileStore>(rendezvous.string(), 5);
    ready->set("draw/" + std::to_string(rank), std::vector<std::uint8_t>{1});
    ready->wait({"frames"}, std::chrono::seconds(45));
  }
  gpu::ensure_cuda_driver_ok(cuCtxSynchronize(), "settle distributed draws");
  for (auto& draw : draws)
    draw.Complete({.original = true, .visible = true, .valid_payload = true});
}
}  // namespace

int main(int argc, char** argv) {
  using namespace mmltk::backend::models::rfdetr;
  DistributedContext group;
  int rank = -1, device = -1;
  try {
    using Session = mmltk::frameworks::gpu::DeviceDmaSession;
    if (argc == 5 && std::string_view(argv[1]) == "launcher-owner") {
      exercise_launcher(argv[2], argv[3], decode_train_request_json(argv[4]));
      return 0;
    }
    if (argc == 7 && std::string_view(argv[1]) == "fault-owner") {
      const std::array<int, 2> devices{std::stoi(argv[3]), std::stoi(argv[4])};
      using Mode = testsupport::FailureMode;
      testsupport::Fault fault{
        static_cast<Mode>(std::stoi(argv[5])),
        static_cast<mmltk::backend::models::rfdetr::detail::CardPhase>(std::stoi(argv[6]))};
      if (fault.mode == Mode::Setup) {
        try {
          (void)testsupport::start_distributed_workers(argv[2], devices, "turn-failure", true,
                                                       TrainingTransport::CudaStore, &fault);
        } catch (const std::exception& error) {
          const std::string_view detail = error.what();
          if (fault.injected &&
              detail.starts_with("injected partial launch after first attachment") &&
              detail.contains("rank=0 device=") && detail.contains(" pid=") &&
              detail.contains(" retired=") && detail.contains("not launched"))
            return 0;
          throw;
        }
        throw std::runtime_error("partial worker launch admitted artifacts");
      }
      const auto scenario = fault.mode == Mode::Blocked ? "blocked-claim"
                            : fault.mode == Mode::Stall ? "stall"
                                                        : "turn-failure";
      auto workers = testsupport::start_distributed_workers(argv[2], devices, scenario, true,
                                                            TrainingTransport::CudaStore, &fault);
      bool observed = false;
      std::string retained;
      int child = 0;
      for (auto& worker : workers) {
        const auto result = worker.get();
        const auto status = result.status;
        if (child < 2 && WIFEXITED(status) && !WEXITSTATUS(status))
          throw std::runtime_error("affected participant succeeded after failed turn");
        const bool expired = WIFEXITED(status) && WEXITSTATUS(status) == 124;
        // A forced exit has no rendezvous dependency. All ordinary first-writer
        // claims must still converge while the rendezvous is healthy.
        if (!expired && !result.cause.empty()) {
          if (!retained.empty() && retained != result.cause)
            throw std::runtime_error("ranks disagreed on the first cause");
          retained = result.cause;
        }
        if (fault.mode == Mode::Blocked) {
          if (child == 1)
            observed = expired && !result.retired &&
                       result.output.contains("rendezvous locked and report channel full") &&
                       result.blocked_for >= std::chrono::seconds(45) &&
                       result.blocked_for < std::chrono::seconds(60);
        } else if (fault.mode == Mode::Death)
          observed |=
              child == 1 && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL && !result.retired;
        else if (fault.mode == Mode::Stale)
          observed |= result.cause.contains(
              fault.phase == mmltk::backend::models::rfdetr::detail::CardPhase::Drained
                  ? "inconsistent training IPC drain"
                  : "stale or mismatched training publication epoch");
        else
          observed |=
              result.cause.contains("timed out") || result.cause.contains("acknowledgment lost");
        ++child;
      }
      if (!observed ||
          (fault.mode != Mode::Stall && fault.mode != Mode::Blocked && !fault.injected))
        throw std::runtime_error("missing real publication failure evidence");
      if (fault.mode == Mode::Death || fault.mode == Mode::Stall || fault.mode == Mode::Blocked)
        for (int ordinal : devices)
          if (Session::Application().Find(ordinal)->available())
            throw std::runtime_error("DMA backing was reused after unacknowledged child death");
      return 0;
    }
    if (argc != 7 || !std::string_view(argv[1]).starts_with(Session::kInheritance))
      throw std::invalid_argument(
          "distributed helper requires a parent invitation and worker request");
    (void)Session::Application(std::string_view(argv[1]).substr(Session::kInheritance.size()));
    ++argv;
    const auto request = decode_train_request_json(argv[5]);
    rank = std::stoi(argv[2]);
    device = std::stoi(argv[3]);
    if (request.device_id != device || request.distributed_rank != rank ||
        (request.distributed_worker && request.distributed_store_path != argv[1]))
      throw std::runtime_error("wrong worker launch projection");
    mmltk::backend::ml::cuda::TorchCudaDeviceGuard guard(
        mmltk::backend::ml::cuda::checked_device_index(device));
    const std::string_view scenario = argv[4];
    if (scenario == testsupport::kQualityRun) {
      measure_training(request);
      return 0;
    }
    if (scenario == testsupport::kScratchRun || scenario == testsupport::kSupervisionRun) {
      std::optional<TrainingRunObservation> observed;
      if (scenario == testsupport::kScratchRun && !request.rank_batches.empty()) {
        if (std::getenv("MMLTK_TEST_TRAINING_DETERMINISM")) {
          at::globalContext().setDeterministicCuDNN(true);
          at::globalContext().setBenchmarkCuDNN(false);
          at::globalContext().setDeterministicAlgorithms(true, false);
        }
        observed.emplace();
        if (const auto* trace = std::getenv("MMLTK_TEST_TRAINING_TENSOR_TRACE")) {
          observed->update_trace_directory =
              (std::filesystem::path(trace) / request.output_dir.filename()).string();
          observed->update_trace_limit = 1;
        }
      }
      const auto result = run_training(request, {}, observed ? &*observed : nullptr);
      if (observed) {
        if (observed->admitted_lanes != static_cast<std::size_t>(training_execution_lanes(request)))
          throw std::runtime_error("worker did not admit the requested physical lanes");
        std::ofstream output(request.output_dir / ("draws-" + std::to_string(rank) + ".json"));
        output.exceptions(std::ios::failbit | std::ios::badbit);
        output << observation_receipt(observed->schedules).dump() << '\n';
        output.close();
        if (std::getenv("MMLTK_TEST_TRAINING_TRAJECTORY_TRACE")) {
          std::ofstream trace(request.output_dir /
                              ("trajectory-" + std::to_string(rank) + ".json"));
          trace.exceptions(std::ios::failbit | std::ios::badbit);
          trace << observation_receipt(*observed).dump() << '\n';
          trace.close();
        }
      }
      if (scenario == testsupport::kSupervisionRun)
        verify_supervision(request, result);
      if (!rank && !request.test_compiled_path.empty() &&
          (!result.test_summary || !result.selected))
        throw std::runtime_error("missing selected final test");
      return 0;
    }
    namespace system = mmltk::common::system;
    system::set_thread_affinity(system::resolve_cpu_affinity(request.cpu_affinity));
    group = make_distributed_context(request, std::chrono::seconds(45));
    agree_training_topology(group, device);
    if (scenario == "batch-grant") {
      exercise_batch_grant(request, group);
      distributed_shutdown(group);
      return 0;
    }
    if (scenario == testsupport::kNormalizationRun || scenario == testsupport::kBalanceRun) {
      agree_training_request(group, request);
      if (scenario == testsupport::kNormalizationRun)
        exercise_normalization(request, group);
      else
        testsupport::exercise_gradient_trajectory(group, device, &request);
      distributed_shutdown(group);
      return 0;
    }
    if (scenario.starts_with("peer-")) {
      testsupport::exercise_peer_bandwidth(group, request, scenario);
      distributed_shutdown(group);
      return 0;
    }
    if (scenario == "blocked-claim" && rank == 1)
      block_claim(group, request.distributed_store_path);
    if (scenario == "turn-failure" || scenario == "stall" || scenario == "blocked-claim") {
      if (scenario == "stall" && rank == 1) {
        static std::binary_semaphore blocked(0);
        const auto current = mmltk::backend::ml::cuda::getCurrentCUDAStream();
        gpu::ensure_cuda_ok(cudaLaunchHostFunc(
                                current.stream(), [](void*) { blocked.acquire(); }, nullptr),
                            "delay live rank GPU event");
      }
      distributed_barrier(group);
      distributed_shutdown(group);
      return 0;
    }
    if (scenario == "publication" || scenario == "active-capture") {
      agree_training_request(group, request);
      concurrent_draws(device, rank,
                       scenario == "active-capture"
                           ? request.distributed_store_path.parent_path() / "draws"
                           : std::filesystem::path{});
      testsupport::exercise_early_bucket_overlap(group, device);
      const auto options =
          torch::TensorOptions().device(mmltk::backend::ml::cuda::cuda_device(device));
      for (const auto type :
           {at::kHalf, at::kBFloat16, at::kFloat, at::kDouble, at::kInt, at::kLong}) {
        auto gradient = torch::full({(4LL << 20) + 1}, rank + 1, options.dtype(type));
        auto flag = torch::full({}, rank == group.world_size - 1 ? 1 : 0, options.dtype(at::kInt));
        auto average = torch::full({257}, 2 * (rank + 1), options.dtype(at::kFloat));
        TrainingCollectiveWork work(device, 3);
        auto one = work.all_reduce(group, gradient);
        auto two = work.all_reduce(group, flag);
        auto three = work.all_reduce(group, average);
        work.join(one);
        work.join(two);
        work.join(three);
        average.div_(group.world_size);
        work.settle();
        if (!gradient.eq(group.world_size * (group.world_size + 1) / 2).all().item<bool>() ||
            flag.item<int>() != 1 || !average.eq(group.world_size + 1).all().item<bool>())
          throw std::runtime_error("distributed aggregate or periodic average differs");
        gradient.fill_(rank + 3);
        broadcast_training_tensors(group, {gradient, flag, average});
        if (!gradient.eq(3).all().item<bool>())
          throw std::runtime_error("distributed gradient broadcast differs");
      }
      auto bytes = torch::zeros({7}, options.dtype(at::kByte));
      try {
        distributed_all_reduce_tensor(group, bytes);
        throw std::runtime_error("unqualified INT8 reduction admitted");
      } catch (const std::invalid_argument&) {
      }
      distributed_barrier(group);
      distributed_shutdown(group);
      return 0;
    }
    const auto precision = agree_training_precision(
        group, device, mmltk::backend::models::rfdetr::ComputePrecision::Float16, true);
    const std::array<std::uint8_t, 2> precision_signature{
      static_cast<std::uint8_t>(precision.autocast_dtype),
      static_cast<std::uint8_t>(precision.fused_optimizer)};
    distributed_agree(group, "precision", precision_signature);
    const std::array<std::uint8_t, 3> signature{3, 2, 1};
    distributed_agree(group, "fixture", signature);
    if (std::string_view(argv[4]) == "cancel") {
      auto ready = torch::ones({1}, torch::TensorOptions()
                                        .device(mmltk::backend::ml::cuda::cuda_device(device))
                                        .dtype(torch::kInt32));
      distributed_all_reduce_tensor(group, ready);
      mmltk::backend::ml::cuda::getCurrentCUDAStream(
          mmltk::backend::ml::cuda::checked_device_index(device))
          .synchronize();
      if (group.rank == 0)
        throw std::runtime_error("injected training cancellation");
      // The peer's first failure aborts the communicator while this rank is
      // waiting on the next real collective. It must leave with a fatal result.
      distributed_all_reduce_tensor(group, ready);
      mmltk::backend::ml::cuda::getCurrentCUDAStream(
          mmltk::backend::ml::cuda::checked_device_index(device))
          .synchronize();
      throw std::runtime_error("cancelled peer unexpectedly completed its collective");
    }
    if (std::string_view(argv[4]).starts_with("cancel-"))
      testsupport::exercise_collective_cancellation(group, device,
                                                    std::string_view(argv[4]).substr(7));
    if (std::string_view(argv[4]) == "early-failure")
      testsupport::exercise_early_bucket_overlap(group, device, true);
    if (std::string_view(argv[4]).starts_with("family-")) {
      testsupport::exercise_prepared_training(group, device, std::string_view(argv[4]).substr(7),
                                              false, &request);
      distributed_shutdown(group);
      return 0;
    }
    testsupport::exercise_training_initialization(group, device);
    testsupport::exercise_early_bucket_overlap(group, device);
    testsupport::exercise_gradient_trajectory(group, device);
    testsupport::exercise_target_count_handoff(group, device);
    testsupport::exercise_prepared_training(group, device, {}, false, &request);
    testsupport::exercise_prepared_training(group, device, {}, true, &request);
    distributed_shutdown(group);
    return 0;
  } catch (const std::exception& error) {
    std::fprintf(stderr, "distributed training rank %d, CUDA device %d failed: %s\n", rank, device,
                 error.what());
    distributed_abort(group);
    return 1;
  }
}
